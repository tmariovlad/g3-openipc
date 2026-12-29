/*
 * transport_sparrow2.c — I12-safe onboard Sparrow2 15.36 MS/s OFDM transport for falcon_rx.
 *
 * Pipeline (shared on Android & host offline FIQ1 mode):
 *   USB async URB reaper (or host FIQ1 feeder)
 *       -> Inline Stage A NEON SDOT squelch (zero-copy on active antenna)
 *       -> BURST_Q (48 slots, drop-if-full on HW, retry guard depth 14)
 *       -> 3x ARMv8.2 NEON OFDM workers (leaves 1 Cortex-A55 core for USB+squelch+VC8000D/OS)
 *       -> Tight reorder window (48-slot ring AND <= 45 ms max hold timeout)
 *       -> OUT_Q (64 SBI packet slots, drop-oldest, CLOCK_MONOTONIC condvar wakeup)
 *
 * Android safety guarantees (100% I12-compliant):
 *   - Uses unmodified mods/analog/assets/radio_hook.bin + all 10 01.00.1600 word guards
 *   - Zero TX writes; refuses to start if FILES_FLYING exists or analog service.lock is held
 *   - Dedicated guardian child process ignores SIGINT/SIGTERM/SIGHUP, blocks on a pipe, and
 *     unconditionally restores stock O4 (gfsk_back + radio_stock(1)) even if falcon_rx crashes
 *   - Watchdog thread stops SDR & restores O4 on FILES_FLYING or SoC temp >= 82 C (2x)
 *   - Host-paced gapless AGC (-20..+31 dB, IQP_F_FAST_GAIN OFF, IQP_F_CP_OFFLOAD OFF)
 *   - USB ingest locks best antenna and extracts FIQ1_FMT_IQ8 (4x lower memory bandwidth)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE

#include "falcon_rx_transport.h"
#include "fiq1.h"
#include "iq_cap_safety.h"
#include "ofdm_types.h"
#include "sparrow2_ctrl.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <dirent.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#endif

#define SP2_BURST_SLOTS       48u
#define SP2_OUT_SLOTS         64u
#define SP2_OUT_MAX_BYTES     2048u
#define SP2_REORDER_SLOTS     48u
 /* 45 ms max hold: three ARMv8.2 workers complete bursts out of order with a p95 latency
  * of ~13 ms and tails to ~25 ms. A shorter (12 ms) hold released bursts out of order and
  * destroyed video sync; this window absorbs worker jitter and only skips on real stalls. */
#define SP2_REORDER_HOLD_NS   45000000ULL
#define SP2_WORKERS           3
/* Tiered CPU guard (keeps coherent MRC active under moderate queue depth):
 *   Tier 0 (< 16):   full quality (coherent MRC + H_dd + secondary fallback)
 *   Tier 1 (16..31): shed H_dd & redundant 3rd fallback while keeping coherent MRC active
 *   Tier 2 (>= 32):  primary-only to guarantee ring_drop == 0 with 16 slots headroom */
#define SP2_GUARD_TIER1_DEPTH 16u
#define SP2_GUARD_TIER2_DEPTH 32u
#define SP2_LAT_RING          256u
#define SP2_DEFAULT_GAIN_DB   (-5)
#define SP2_ANT_HEALTHY_RATE  50.0
#define SP2_ANT_HEALTHY_RATIO 0.50
#define SP2_ANT_LOSS_RATE     20.0
#define SP2_ANT_LOSS_US       2000000ULL
#define SP2_ANT_SCAN_DWELL_US 150000ULL
#define SP2_ANT_HEALTH_INT_US 500000ULL

static uint64_t sp2_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t sp2_cpu_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t sp2_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void sp2_cond_init_mono(pthread_cond_t *cv)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(cv, &a);
    pthread_condattr_destroy(&a);
}

static void sp2_deadline_ms(struct timespec *out, int timeout_ms)
{
    clock_gettime(CLOCK_MONOTONIC, out);
    if (timeout_ms < 0) timeout_ms = 0;
    out->tv_sec += timeout_ms / 1000;
    out->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
}

typedef struct {
    int8_t   i_raw[OFDM_MAX_BURST_RAW + 32u];
    int8_t   q_raw[OFDM_MAX_BURST_RAW + 32u];
    int8_t   i_raw2[OFDM_MAX_BURST_RAW + 32u];
    int8_t   q_raw2[OFDM_MAX_BURST_RAW + 32u];
    int8_t   raw_iq8x4[OFDM_MAX_BURST_RAW * 8u + 32u];
    uint8_t  has_raw4;
    size_t   n_raw;
    uint8_t  ant_used;
    uint8_t  ant_used2;   /* 0xFF = single-antenna burst */
    uint64_t seq;
    uint64_t enq_ns;
    int      busy;        /* owned by a worker until it finishes decoding this slot */
} sp2_burst_slot_t;

typedef struct {
    uint8_t  data[SP2_OUT_MAX_BYTES];
    size_t   len;
    uint32_t ts_ms;
} sp2_out_slot_t;

typedef struct {
    int      ready;
    int      have_meta;
    size_t   len;
    uint32_t ts_ms;
    uint64_t seq;
    ofdm_pkt_meta_t meta;
    uint8_t  data[SP2_OUT_MAX_BYTES];
} sp2_reorder_slot_t;

typedef struct {
    int channel;
    int bw_mhz;
    uint32_t freq_mhz;
    uint8_t bw_code;
    int gain_db;
    int live_gain_db;
    int agc_en;
    int forced_ant; /* -1 = auto, 0..3 = manual lock */
    oipc_onboard_frame_cb onboard_frame_cb;
    void *onboard_frame_user;

    volatile int stop;
    volatile sig_atomic_t stop_sig;
    volatile int feeder_done;
    volatile int squelch_done;
    volatile int workers_done;
    volatile int fatal_errno;
    uint64_t t0_us;

    pthread_mutex_t status_mu;
    char status[192];
    ofdm_ant_shared_t *ant_shared;

    /* Burst queue (inline Stage A squelch -> 3x OFDM workers) */
    sp2_burst_slot_t *burst_q;
    size_t b_head, b_tail, b_count;
    uint32_t q_max_win;
    uint64_t b_next_seq;
    uint64_t b_drops;
    pthread_mutex_t b_mu;
    pthread_cond_t b_cv;
    pthread_cond_t b_space_cv;

    /* Output SBI queue + reorder window (<= 16 bursts AND <= 45 ms on HW) */
    sp2_out_slot_t *out_q;
    sp2_reorder_slot_t reorder[SP2_REORDER_SLOTS];
    uint64_t o_next_seq;
    uint64_t reorder_wait_since_ns;
    uint64_t reorder_hold_ns;
    uint64_t reorder_to;        /* reorder window timeouts / forced skips */
    uint64_t reorder_drop;      /* late bursts dropped rather than emitted out of order */
    uint32_t last_out_ts_ms;    /* last emitted capture time (monotonic clamp) */
    int have_out_ts;
    size_t o_head, o_tail, o_count;
    uint64_t o_drops;
    uint32_t lat_ring[SP2_LAT_RING];
    uint32_t lat_idx;
    uint32_t lat_cnt;
    pthread_mutex_t o_mu;
    pthread_cond_t o_cv;

    /* Merged live telemetry/stats (updated atomically for 5s stats: line) */
    uint64_t rx_pkts;
    uint64_t rx_fcs_ok;
    uint64_t bursts;
    uint64_t fcs_ok;
    uint64_t fcs_bad;
    uint64_t htsig_ok;
    uint64_t hdd_retries;
    uint64_t hdd_skipped;
    uint64_t clip_events;
    uint64_t last_clip_us;
    uint64_t mrc_retries;
    uint64_t mrc_recovered;
    uint64_t mrc_skipped;
    uint64_t ant_retries;
    uint64_t ant_recovered;
    uint64_t dec_attempts;
    uint64_t usb_lost;
    uint64_t usb_restarts;
    uint64_t last_rx_ok_us;
    uint64_t last_cpu_ns;
    uint64_t last_wall_ns;
    int active_ant;
    int thermal_c;

    /* Burst-active + unconditional raw-ADC AGC accumulator (feeder/squelch thread only). */
    double   agc_rms_sum;
    uint32_t agc_rms_cnt;
    uint32_t agc_peak;
    uint32_t agc_bursts_win;
    uint32_t agc_raw_peak;
    uint64_t agc_raw_sat;
    uint64_t agc_raw_cnt;
    uint32_t raw_frame_ctr;

    pthread_t th_feeder;
    pthread_t th_workers[SP2_WORKERS];
    int th_feeder_started;
    int th_workers_started;

#ifdef __ANDROID__
    char analog_dir[256];
    char hook_path[512];
    char flying_path[512];
    int lock_fd;
    int guardian_fd;
    pid_t guardian_pid;
    int radio_loaded;
    pthread_t th_watchdog;
    int th_watchdog_started;
#else
    FILE *fiq_fp;
    uint8_t fiq_fmt;
    uint64_t fiq_remaining;
#endif
} sp2_ctx_t;

static void sp2_set_status(sp2_ctx_t *s, const char *msg)
{
    pthread_mutex_lock(&s->status_mu);
    snprintf(s->status, sizeof(s->status), "%s", msg ? msg : "");
    pthread_mutex_unlock(&s->status_mu);
}

static void sp2_signal_all(sp2_ctx_t *s)
{
    pthread_mutex_lock(&s->b_mu);
    pthread_cond_broadcast(&s->b_cv);
    pthread_cond_broadcast(&s->b_space_cv);
    pthread_mutex_unlock(&s->b_mu);
    pthread_mutex_lock(&s->o_mu);
    pthread_cond_broadcast(&s->o_cv);
    pthread_mutex_unlock(&s->o_mu);
}

static void sp2_fatal(sp2_ctx_t *s, int err, const char *msg)
{
    if (msg) sp2_set_status(s, msg);
    int expected = 0;
    __atomic_compare_exchange_n(&s->fatal_errno, &expected, err ? err : EIO,
                                0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s->stop, 1, __ATOMIC_RELEASE);
    s->stop_sig = 1;
    sp2_signal_all(s);
}

static void sp2_out_push_locked(sp2_ctx_t *s, const uint8_t *data, size_t len, uint32_t ts_ms,
                                const ofdm_pkt_meta_t *meta, int have_meta)
{
    if (len > 0u && s->onboard_frame_cb) {
        s->onboard_frame_cb(data, len, (have_meta && meta) ? meta : NULL, s->onboard_frame_user);
    }
    if (s->o_count == SP2_OUT_SLOTS) {
        s->o_head = (s->o_head + 1u) % SP2_OUT_SLOTS;
        s->o_count--;
        s->o_drops++;
    }
    sp2_out_slot_t *slot = &s->out_q[s->o_tail];
    memcpy(slot->data, data, len);
    slot->len = len;
    /* Capture/enqueue timestamps are monotonic in sequence order; clamp defensively so a
     * reordered timeout emission can never hand falcon_core a backwards timestamp. */
    if (s->have_out_ts && (int32_t)(ts_ms - s->last_out_ts_ms) < 0) ts_ms = s->last_out_ts_ms;
    s->last_out_ts_ms = ts_ms;
    s->have_out_ts = 1;
    slot->ts_ms = ts_ms;
    s->o_tail = (s->o_tail + 1u) % SP2_OUT_SLOTS;
    s->o_count++;
    s->rx_pkts++;
    pthread_cond_signal(&s->o_cv);
}

static void sp2_reorder_flush_locked(sp2_ctx_t *s, uint64_t now_ns)
{
    for (;;) {
        for (;;) {
            sp2_reorder_slot_t *rs = &s->reorder[s->o_next_seq % SP2_REORDER_SLOTS];
            if (!rs->ready || rs->seq != s->o_next_seq) break;
            if (rs->len > 0) {
                sp2_out_push_locked(s, rs->data, rs->len, rs->ts_ms,
                                    rs->have_meta ? &rs->meta : NULL, rs->have_meta);
            }
            rs->ready = 0;
            s->o_next_seq++;
        }

        int have_wait = 0;
        uint64_t min_seq = 0;
        for (size_t i = 0; i < SP2_REORDER_SLOTS; i++) {
            sp2_reorder_slot_t *rs = &s->reorder[i];
            if (rs->ready && rs->seq > s->o_next_seq) {
                if (!have_wait || rs->seq < min_seq) {
                    min_seq = rs->seq;
                    have_wait = 1;
                }
            }
        }
        if (!have_wait) {
            s->reorder_wait_since_ns = 0;
            break;
        }
        if (s->reorder_hold_ns == 0) {
            break;
        }
        if (s->reorder_wait_since_ns == 0) {
            s->reorder_wait_since_ns = now_ns;
            break;
        }
        if (now_ns >= s->reorder_wait_since_ns &&
            (now_ns - s->reorder_wait_since_ns) >= s->reorder_hold_ns) {
            /* Max hold elapsed: the missing head is lost/stalled. Emit ready entries in
             * sequence order; a very late copy of a skipped seq is dropped on arrival
             * instead of being emitted out of order. */
            s->reorder_to++;
            uint64_t max_seq = min_seq;
            for (size_t i = 0; i < SP2_REORDER_SLOTS; i++) {
                sp2_reorder_slot_t *r2 = &s->reorder[i];
                if (r2->ready && r2->seq > max_seq && r2->seq >= s->o_next_seq)
                    max_seq = r2->seq;
            }
            if (max_seq < s->o_next_seq + SP2_REORDER_SLOTS) {
                for (uint64_t seq = s->o_next_seq; seq <= max_seq; seq++) {
                    sp2_reorder_slot_t *rs = &s->reorder[seq % SP2_REORDER_SLOTS];
                    if (rs->ready && rs->seq == seq) {
                        if (rs->len > 0) {
                            sp2_out_push_locked(s, rs->data, rs->len, rs->ts_ms,
                                                rs->have_meta ? &rs->meta : NULL, rs->have_meta);
                        }
                        rs->ready = 0;
                    }
                }
                s->o_next_seq = max_seq + 1u;
            } else {
                s->o_next_seq = min_seq;
            }
            s->reorder_wait_since_ns = 0;
            continue;
        }
        break;
    }
}

static void sp2_seq_complete(sp2_ctx_t *s, uint64_t seq, uint64_t enq_ns,
                             const uint8_t *data, size_t len, uint32_t ts_ms,
                             const ofdm_pkt_meta_t *meta, int have_meta)
{
    uint64_t now_ns = sp2_now_ns();
    uint32_t lat_us = (uint32_t)((now_ns > enq_ns ? (now_ns - enq_ns) : 0u) / 1000ULL);

    pthread_mutex_lock(&s->o_mu);
    s->lat_ring[s->lat_idx] = lat_us;
    s->lat_idx = (s->lat_idx + 1u) % SP2_LAT_RING;
    if (s->lat_cnt < SP2_LAT_RING) s->lat_cnt++;

    /* If a slow worker lags far behind, advance window so pipeline never stalls. */
    while (seq >= s->o_next_seq + SP2_REORDER_SLOTS) {
        sp2_reorder_slot_t *old = &s->reorder[s->o_next_seq % SP2_REORDER_SLOTS];
        if (old->ready && old->seq == s->o_next_seq && old->len > 0) {
            s->reorder_to++;
            sp2_out_push_locked(s, old->data, old->len, old->ts_ms,
                                old->have_meta ? &old->meta : NULL, old->have_meta);
        }
        old->ready = 0;
        s->o_next_seq++;
        sp2_reorder_flush_locked(s, now_ns);
    }
    if (seq < s->o_next_seq) {
        /* Late burst after a timeout: never emit it out of order (that scrambles SBI
         * blocks and wipes video sync). Drop it; the block-id gap is handled downstream. */
        if (len > 0) s->reorder_drop++;
        pthread_mutex_unlock(&s->o_mu);
        return;
    }
    sp2_reorder_slot_t *rs = &s->reorder[seq % SP2_REORDER_SLOTS];
    if (rs->ready && rs->seq != seq && rs->len > 0) {
        sp2_out_push_locked(s, rs->data, rs->len, rs->ts_ms,
                            rs->have_meta ? &rs->meta : NULL, rs->have_meta);
    }
    rs->ready = 1;
    rs->seq = seq;
    rs->len = len;
    rs->ts_ms = ts_ms;
    rs->have_meta = (have_meta && meta) ? 1 : 0;
    if (rs->have_meta && meta) rs->meta = *meta;
    if (len > 0) memcpy(rs->data, data, len);
    sp2_reorder_flush_locked(s, now_ns);
    pthread_mutex_unlock(&s->o_mu);
}

typedef struct {
    sp2_ctx_t *s;
    int got_mpdu;
    int have_meta;
    size_t pay_len;
    uint32_t ts_ms;
    ofdm_pkt_meta_t meta;
    uint8_t pay[SP2_OUT_MAX_BYTES];
} sp2_worker_cb_t;

static void sp2_on_burst_common(sp2_ctx_t *s,
                                const int8_t *i1, const int8_t *q1,
                                const int8_t *i2, const int8_t *q2,
                                const int8_t *raw_iq8x4,
                                size_t n_raw, uint8_t ant1, uint8_t ant2)
{
    if (n_raw < 640u) return;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    __atomic_fetch_add(&s->bursts, 1u, __ATOMIC_RELAXED);
    /* Sample ONLY burst-active IQ for AGC (skip leading preroll if present). */
    {
        size_t start = (n_raw > 256u) ? 64u : 0u;
        int64_t si = 0, sq = 0;
        uint64_t sum_sq = 0, cnt = 0;
        uint32_t peak = 0;
        for (size_t k = start; k < n_raw; k += 4u) {
            int32_t iv = i1[k];
            int32_t qv = q1[k];
            si += iv;
            sq += qv;
            sum_sq += (uint64_t)(iv * iv + qv * qv);
            uint32_t ai = (uint32_t)(iv < 0 ? -iv : iv);
            uint32_t aq = (uint32_t)(qv < 0 ? -qv : qv);
            uint32_t ap = ai > aq ? ai : aq;
            if (ap > peak) peak = ap;
            cnt++;
        }
        if (cnt > 0u) {
            uint64_t dc_e = (uint64_t)(si * si + sq * sq) / cnt;
            uint64_t ac_e = (sum_sq > dc_e) ? (sum_sq - dc_e) : 0u;
            double rms = sqrt((double)ac_e / (double)cnt);
            s->agc_rms_sum += rms;
            s->agc_rms_cnt++;
            if (peak > s->agc_peak) s->agc_peak = peak;
            s->agc_bursts_win++;
        }
    }
    __atomic_store_n(&s->active_ant, (int)ant1, __ATOMIC_RELAXED);

    pthread_mutex_lock(&s->b_mu);
#ifdef __ANDROID__
    if (s->b_count == SP2_BURST_SLOTS || s->burst_q[s->b_tail].busy) {
        /* Non-blocking drop-if-full so squelch stays real-time on hardware. */
        __atomic_fetch_add(&s->b_drops, 1u, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&s->b_mu);
        return;
    }
#else
    /* Offline host replay waits for a worker slot so ASan runs stay lossless. */
    while ((s->b_count == SP2_BURST_SLOTS || s->burst_q[s->b_tail].busy) &&
           !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        pthread_cond_wait(&s->b_space_cv, &s->b_mu);
    }
    if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s->b_mu);
        return;
    }
#endif
    sp2_burst_slot_t *slot = &s->burst_q[s->b_tail];
    memcpy(slot->i_raw, i1, n_raw);
    memcpy(slot->q_raw, q1, n_raw);
    memset(slot->i_raw + n_raw, 0, 32u);
    memset(slot->q_raw + n_raw, 0, 32u);
    if (raw_iq8x4) {
        memcpy(slot->raw_iq8x4, raw_iq8x4, n_raw * 8u);
        slot->has_raw4 = 1u;
        slot->ant_used2 = ant2;
    } else if (ant2 != 0xFFu && i2 && q2) {
        memcpy(slot->i_raw2, i2, n_raw);
        memcpy(slot->q_raw2, q2, n_raw);
        memset(slot->i_raw2 + n_raw, 0, 32u);
        memset(slot->q_raw2 + n_raw, 0, 32u);
        slot->has_raw4 = 0u;
        slot->ant_used2 = ant2;
    } else {
        slot->has_raw4 = 0u;
        slot->ant_used2 = 0xFFu;
    }
    slot->n_raw = n_raw;
    slot->ant_used = ant1;
    slot->seq = s->b_next_seq++;
    slot->enq_ns = sp2_now_ns();
    slot->busy = 1;
    s->b_tail = (s->b_tail + 1u) % SP2_BURST_SLOTS;
    s->b_count++;
    if ((uint32_t)s->b_count > s->q_max_win) s->q_max_win = (uint32_t)s->b_count;
    pthread_cond_signal(&s->b_cv);
    pthread_mutex_unlock(&s->b_mu);
}

static void sp2_on_burst(const int8_t *i_raw, const int8_t *q_raw,
                         size_t n_raw, uint8_t ant_used, void *user)
{
    sp2_on_burst_common((sp2_ctx_t *)user, i_raw, q_raw, NULL, NULL, NULL,
                        n_raw, ant_used, 0xFFu);
}

static void sp2_on_burst2(const int8_t *i1, const int8_t *q1,
                          const int8_t *i2, const int8_t *q2,
                          size_t n_raw, uint8_t ant1, uint8_t ant2, void *user)
{
    sp2_on_burst_common((sp2_ctx_t *)user, i1, q1, i2, q2, NULL, n_raw, ant1, ant2);
}

static void sp2_on_burst4(const int8_t *i1, const int8_t *q1,
                          const int8_t *raw_iq8x4, size_t n_raw,
                          uint8_t ant1, uint8_t ant2, void *user)
{
    sp2_on_burst_common((sp2_ctx_t *)user, i1, q1, NULL, NULL, raw_iq8x4, n_raw, ant1, ant2);
}

static void sp2_on_mpdu(const uint8_t *psdu, size_t len,
                        const ofdm_pkt_meta_t *meta, void *user)
{
    sp2_worker_cb_t *cb = (sp2_worker_cb_t *)user;
    if (!psdu || len == 0u || len > SP2_OUT_MAX_BYTES) return;
    if (meta) {
        cb->meta = *meta;
        cb->have_meta = 1;
    } else {
        cb->have_meta = 0;
    }
    memcpy(cb->pay, psdu, len);
    cb->pay_len = len;
    cb->got_mpdu = 1;
}

static void *sp2_worker_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
#ifdef __ANDROID__
    /* Yield CPU headroom to the tiny I/O-bound AU-submit thread and main RX loop. */
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 4);
#endif
    sp2_worker_cb_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.s = s;
    ofdm_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.phy_mode = OFDM_PHY_AUTO;
    cfg.ant_sel = (s->forced_ant >= 0) ? s->forced_ant : OFDM_ANT_BEST;
    cfg.mac_filter = 0;
    cfg.on_mpdu = sp2_on_mpdu;
    cfg.user = &cb;
    cfg.ant_shared = s->ant_shared;
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    if (!rx) {
        sp2_fatal(s, ENOMEM, "sparrow2_sdr: out of memory in OFDM worker");
        return NULL;
    }

    uint64_t prev_fcs_ok = 0, prev_fcs_bad = 0, prev_htsig_ok = 0;
    uint64_t prev_hdd = 0, prev_hdd_skip = 0, prev_attempts = 0, prev_mrc_retry = 0, prev_mrc_ok = 0, prev_mrc_skip = 0;
    uint64_t prev_ant_r = 0, prev_ant_ok = 0;
    for (;;) {
        pthread_mutex_lock(&s->b_mu);
        while (s->b_count == 0 && !__atomic_load_n(&s->squelch_done, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&s->b_cv, &s->b_mu);
        }
        if (s->b_count == 0 && (__atomic_load_n(&s->squelch_done, __ATOMIC_ACQUIRE) ||
                                __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE))) {
            pthread_mutex_unlock(&s->b_mu);
            break;
        }
        sp2_burst_slot_t *slot = &s->burst_q[s->b_head];
        const size_t local_n = slot->n_raw;
        const uint8_t local_a1 = slot->ant_used;
        const uint8_t local_a2 = slot->ant_used2;
        const uint64_t local_seq = slot->seq;
        const uint64_t local_enq_ns = slot->enq_ns;
        s->b_head = (s->b_head + 1u) % SP2_BURST_SLOTS;
        s->b_count--;
        size_t q_depth = s->b_count;
        pthread_mutex_unlock(&s->b_mu);

#ifdef __ANDROID__
        /* Tiered CPU-load guard: shed H_dd & redundant 3rd fallback at depth 16, keep coherent
         * MRC active until depth 32 to eliminate mrc_skip spirals with ring_drop == 0. */
        int tier = (q_depth >= SP2_GUARD_TIER2_DEPTH) ? 2 :
                   (q_depth >= SP2_GUARD_TIER1_DEPTH) ? 1 : 0;
        ofdm_rx_set_retry_tier(rx, tier);
#else
        /* Offline host replay has no real-time deadline: keep all retries for full quality. */
        (void)q_depth;
        ofdm_rx_set_retry_tier(rx, 0);
#endif

        cb.got_mpdu = 0;
        cb.pay_len = 0;
        /* Capture/enqueue time, NOT worker completion time: concurrent workers finish out
         * of order, and completion timestamps went backwards on the wire-ordered queue,
         * making falcon_core restart streams several times per second. */
        {
            uint64_t enq_us = local_enq_ns / 1000ULL;
            cb.ts_ms = (uint32_t)((enq_us >= s->t0_us) ? ((enq_us - s->t0_us) / 1000ULL) : 0ULL);
        }
        /* Decode directly from the owned queue slot (zero worker-side copy of up to 213 KB). */
        if (slot->has_raw4) {
            (void)ofdm_rx_decode_burst_div4(rx, slot->i_raw, slot->q_raw,
                                            slot->raw_iq8x4, local_n, local_a1, local_a2);
        } else if (local_a2 != 0xFFu && local_a2 != local_a1) {
            (void)ofdm_rx_decode_burst_div(rx, slot->i_raw, slot->q_raw,
                                           slot->i_raw2, slot->q_raw2,
                                           local_n, local_a1, local_a2);
        } else {
            (void)ofdm_rx_decode_burst(rx, slot->i_raw, slot->q_raw, local_n, local_a1);
        }
        /* Release the slot for future producers only after decoding has finished. */
        pthread_mutex_lock(&s->b_mu);
        slot->busy = 0;
        pthread_cond_broadcast(&s->b_space_cv);
        pthread_mutex_unlock(&s->b_mu);

        const ofdm_stage_stats_t *cur = ofdm_rx_stats(rx);
        if (cur->fcs_ok > prev_fcs_ok) {
            __atomic_fetch_add(&s->fcs_ok, cur->fcs_ok - prev_fcs_ok, __ATOMIC_RELAXED);
            prev_fcs_ok = cur->fcs_ok;
            __atomic_store_n(&s->last_rx_ok_us, sp2_now_us(), __ATOMIC_RELEASE);
        }
        if (cur->fcs_bad > prev_fcs_bad) {
            __atomic_fetch_add(&s->fcs_bad, cur->fcs_bad - prev_fcs_bad, __ATOMIC_RELAXED);
            prev_fcs_bad = cur->fcs_bad;
        }
        if (cur->htsig_ok > prev_htsig_ok) {
            __atomic_fetch_add(&s->htsig_ok, cur->htsig_ok - prev_htsig_ok, __ATOMIC_RELAXED);
            prev_htsig_ok = cur->htsig_ok;
        }
        if (cur->hdd_retries > prev_hdd) {
            __atomic_fetch_add(&s->hdd_retries, cur->hdd_retries - prev_hdd, __ATOMIC_RELAXED);
            prev_hdd = cur->hdd_retries;
        }
        if (cur->hdd_skipped > prev_hdd_skip) {
            __atomic_fetch_add(&s->hdd_skipped, cur->hdd_skipped - prev_hdd_skip, __ATOMIC_RELAXED);
            prev_hdd_skip = cur->hdd_skipped;
        }
        if (cur->mrc_retries > prev_mrc_retry) {
            __atomic_fetch_add(&s->mrc_retries, cur->mrc_retries - prev_mrc_retry, __ATOMIC_RELAXED);
            prev_mrc_retry = cur->mrc_retries;
        }
        if (cur->mrc_recovered > prev_mrc_ok) {
            __atomic_fetch_add(&s->mrc_recovered, cur->mrc_recovered - prev_mrc_ok, __ATOMIC_RELAXED);
            prev_mrc_ok = cur->mrc_recovered;
        }
        if (cur->mrc_skipped > prev_mrc_skip) {
            __atomic_fetch_add(&s->mrc_skipped, cur->mrc_skipped - prev_mrc_skip, __ATOMIC_RELAXED);
            prev_mrc_skip = cur->mrc_skipped;
        }
        if (cur->ant_retries > prev_ant_r) {
            __atomic_fetch_add(&s->ant_retries, cur->ant_retries - prev_ant_r, __ATOMIC_RELAXED);
            prev_ant_r = cur->ant_retries;
        }
        if (cur->ant_recovered > prev_ant_ok) {
            __atomic_fetch_add(&s->ant_recovered, cur->ant_recovered - prev_ant_ok, __ATOMIC_RELAXED);
            prev_ant_ok = cur->ant_recovered;
        }
        uint64_t cur_att = cur->pkts_decoded + cur->service_bad + cur->pkts_mac_drop;
        if (cur_att > prev_attempts) {
            __atomic_fetch_add(&s->dec_attempts, cur_att - prev_attempts, __ATOMIC_RELAXED);
            prev_attempts = cur_att;
        }
        sp2_seq_complete(s, local_seq, local_enq_ns,
                         cb.pay, cb.got_mpdu ? cb.pay_len : 0u, cb.ts_ms,
                         cb.have_meta ? &cb.meta : NULL, cb.have_meta);
    }

    const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
    pthread_mutex_lock(&s->o_mu);
    s->rx_fcs_ok += st->fcs_ok;
    s->workers_done++;
    if (s->workers_done >= SP2_WORKERS) {
        /* Drain any remaining reorder entries on clean shutdown. */
        for (size_t i = 0; i < SP2_REORDER_SLOTS; i++) {
            sp2_reorder_slot_t *rs = &s->reorder[(s->o_next_seq + i) % SP2_REORDER_SLOTS];
            if (rs->ready && rs->len > 0) {
                sp2_out_push_locked(s, rs->data, rs->len, rs->ts_ms,
                                    rs->have_meta ? &rs->meta : NULL, rs->have_meta);
            }
            rs->ready = 0;
        }
    }
    pthread_cond_broadcast(&s->o_cv);
    pthread_mutex_unlock(&s->o_mu);

    ofdm_rx_destroy(rx);
    return NULL;
}

static void sp2_note_clip(sp2_ctx_t *s, ofdm_rx_t *sq_rx)
{
    if (!sq_rx) return;
    uint64_t ce = ofdm_rx_stats(sq_rx)->clip_events;
    uint64_t prev = __atomic_load_n(&s->clip_events, __ATOMIC_RELAXED);
    while (ce > prev && !__atomic_compare_exchange_n(&s->clip_events, &prev, ce, 0,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    if (ce > prev) __atomic_store_n(&s->last_clip_us, sp2_now_us(), __ATOMIC_RELEASE);
}

static void sp2_squelch_feed(sp2_ctx_t *s, ofdm_rx_t *sq_rx, const int8_t *iq,
                             size_t n_samps, uint8_t fmt)
{
    if (s->forced_ant < 0 && fmt == FIQ1_FMT_IQ8X4) {
        ofdm_squelch_feed_div4_cb(sq_rx, iq, n_samps, fmt, sp2_on_burst4, s);
    } else if (ofdm_rx_dual_enabled(sq_rx, fmt)) {
        ofdm_squelch_feed_div_cb(sq_rx, iq, n_samps, fmt, sp2_on_burst2, s);
    } else {
        ofdm_squelch_feed_cb(sq_rx, iq, n_samps, fmt, sp2_on_burst, s);
    }
    sp2_note_clip(s, sq_rx);
}

static void sp2_squelch_flush(sp2_ctx_t *s, ofdm_rx_t *sq_rx, uint8_t fmt)
{
    if (s->forced_ant < 0 && fmt == FIQ1_FMT_IQ8X4) {
        ofdm_squelch_flush_div4_cb(sq_rx, sp2_on_burst4, s);
    } else if (ofdm_rx_dual_enabled(sq_rx, fmt)) {
        ofdm_squelch_flush_div_cb(sq_rx, sp2_on_burst2, s);
    } else {
        ofdm_squelch_flush_cb(sq_rx, sp2_on_burst, s);
    }
}

#ifdef __ANDROID__

#define SP2_URBS            128
#define SP2_CHUNK_FRAMES    64u
#define SP2_RADIO_FRAME_MAX 32768u
#define SP2_HOOK_MAGIC      0x494a444fu
#define SP2_IQP_MAGIC       0x31505149u
#define SP2_IQP_STATS_MAGIC 0x53505149u
#define SP2_IQP_FMT_IQ8X4   4u
#define SP2_IQP_FMT_MASK    0x0fu
#define SP2_IQP_F_CONTINUE  0x0002u
#define SP2_IQP_F_KEEP      0x0004u
#define SP2_IQP_F_CACHED    0x0008u
#define SP2_IQP_F_HOLD      0x0020u
#define SP2_IQP_F_FOUR      0x0080u
#define SP2_IQP_F_BW(c)     (((uint32_t)(c) & 15u) << 8)
#define SP2_IQP_F_STRIDE(w) (((uint32_t)(w) & 15u) << 12)
#define SP2_STATUS_N(st)    ((st) & 0xffffu)
#define SP2_STATUS_FMT(st)  (((st) >> 16) & 0xffu)
#define SP2_CMD_STREAM      15u

typedef struct { uint32_t magic, cmd, a[4]; } sp2_req_t;
typedef struct { uint32_t magic, cmd, status, len; } sp2_rsp_t;

struct sp2_iqp_hdr {
    uint32_t magic;
    uint16_t seq;
    uint8_t  fmt;
    uint8_t  shift;
    uint16_t n;
    uint16_t peak;
    uint32_t lost;
};

struct sp2_iqp_stats {
    uint32_t magic, frames, samples, lost, ticks;
    uint32_t pack_cycles_lo, pack_cycles_hi, cycles_per_tick, ccr, max_backlog;
    uint32_t usb_cycles_lo, usb_cycles_hi, paused, pauses;
};

/* File-scope URB arrays avoid clang -Wgnu-variable-sized-type-not-at-end. */
static struct usbdevfs_urb g_sp2_in_urbs[SP2_URBS];
static struct usbdevfs_urb g_sp2_out_urb;

typedef struct {
    int fd;
    int ep_in;
    int ep_out;
    sp2_req_t out_req;
    uint8_t *buf;
    unsigned head;
    unsigned pos;
    unsigned len;
    int have;
    int queued;
    int out_busy;
} sp2_usb_t;

static int sp2_urb_submit(int fd, struct usbdevfs_urb *u, int ep, void *data, int len)
{
    memset(u, 0, sizeof(*u));
    u->type = USBDEVFS_URB_TYPE_BULK;
    u->endpoint = (unsigned char)ep;
    u->buffer = data;
    u->buffer_length = len;
    return ioctl(fd, USBDEVFS_SUBMITURB, u);
}

static int sp2_submit_in(sp2_usb_t *u, unsigned i)
{
    if (sp2_urb_submit(u->fd, &g_sp2_in_urbs[i], u->ep_in,
                       u->buf + (size_t)i * SP2_RADIO_FRAME_MAX,
                       (int)SP2_RADIO_FRAME_MAX) < 0) {
        return -1;
    }
    u->queued++;
    return 0;
}

static struct usbdevfs_urb *sp2_reap(sp2_usb_t *u, int ms, const volatile int *stop)
{
    for (;;) {
        struct usbdevfs_urb *urb = NULL;
        if (ioctl(u->fd, USBDEVFS_REAPURBNDELAY, &urb) == 0) {
            if (urb == &g_sp2_out_urb) u->out_busy = 0;
            else u->queued--;
            return urb;
        }
        if (errno != EAGAIN) return NULL;
        if (stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE)) return NULL;
        struct pollfd p = { .fd = u->fd, .events = POLLOUT };
        int pr = poll(&p, 1, ms);
        if (pr <= 0 || (p.revents & ~POLLOUT)) return NULL;
    }
}

static void sp2_queue_stop(sp2_usb_t *u)
{
    for (int i = 0; i < SP2_URBS; i++) (void)ioctl(u->fd, USBDEVFS_DISCARDURB, &g_sp2_in_urbs[i]);
    if (u->out_busy) (void)ioctl(u->fd, USBDEVFS_DISCARDURB, &g_sp2_out_urb);
    while ((u->queued > 0 || u->out_busy) && sp2_reap(u, 500, NULL)) { }
}

static int sp2_ask(sp2_usb_t *u, const sp2_req_t *q)
{
    if (u->out_busy) return -1;
    u->out_req = *q;
    if (sp2_urb_submit(u->fd, &g_sp2_out_urb, u->ep_out, &u->out_req, (int)sizeof(u->out_req)) < 0) {
        return -1;
    }
    u->out_busy = 1;
    return 0;
}

static int sp2_read_exact(sp2_usb_t *u, void *dst, unsigned n, const volatile int *stop)
{
    uint8_t *o = (uint8_t *)dst;
    while (n > 0) {
        if (u->have && u->pos < u->len) {
            unsigned c = u->len - u->pos < n ? u->len - u->pos : n;
            memcpy(o, u->buf + (size_t)((u->head + SP2_URBS - 1u) % SP2_URBS) * SP2_RADIO_FRAME_MAX + u->pos, c);
            o += c;
            n -= c;
            u->pos += c;
            continue;
        }
        if (u->have) {
            u->have = 0;
            if (sp2_submit_in(u, (u->head + SP2_URBS - 1u) % SP2_URBS) < 0) return -1;
        }
        struct usbdevfs_urb *urb = sp2_reap(u, 1000, stop);
        if (!urb || urb->status != 0) return -1;
        if (urb == &g_sp2_out_urb) continue;
        if (urb != &g_sp2_in_urbs[u->head]) return -1;
        u->len = (unsigned)urb->actual_length;
        u->pos = 0;
        u->have = 1;
        u->head = (u->head + 1u) % SP2_URBS;
    }
    return 0;
}

/* Unconditional raw-ADC peak/saturation sensing across raw USB IQ frames.
 * Runs regardless of squelch burst detection so heavy saturation can never blind AGC. */
static void sp2_sample_raw_adc(sp2_ctx_t *s, const uint8_t *iq8x4, uint32_t n_samps)
{
    const int8_t *samples = (const int8_t *)iq8x4;
    const uint32_t sn = (n_samps > 256u) ? 256u : n_samps;
    if (sn == 0u) return;

    int start_a = 0, end_a = 4;
    if (s->forced_ant >= 0) {
        start_a = s->forced_ant & 3;
        end_a = start_a + 1;
    }

    int have_clean = 0;
    uint64_t best_clean_ac = 0u;
    uint32_t best_clean_peak = 0u, best_clean_sat = 0u;

    int have_clip = 0;
    uint32_t best_clip_sat = 0xFFFFFFFFu, best_clip_peak = 0xFFFFFFFFu;
    uint64_t best_clip_ac = 0u;

    for (int a = start_a; a < end_a; a++) {
        const size_t off = (size_t)(a * 2);
        int64_t si = 0, sq = 0;
        uint64_t sum_sq = 0, sat_cnt = 0;
        uint32_t peak = 0;
        for (uint32_t i = 0; i < sn; i++) {
            int32_t iv = samples[(size_t)i * 8u + off];
            int32_t qv = samples[(size_t)i * 8u + off + 1u];
            si += iv;
            sq += qv;
            sum_sq += (uint64_t)(iv * iv + qv * qv);
            uint32_t ai = (uint32_t)(iv < 0 ? -iv : iv);
            uint32_t aq = (uint32_t)(qv < 0 ? -qv : qv);
            uint32_t ap = ai > aq ? ai : aq;
            if (ap > peak) peak = ap;
            if (ai >= 122u || aq >= 122u) sat_cnt++;
        }
        uint64_t dc_e = (uint64_t)(si * si + sq * sq) / (uint64_t)sn;
        uint64_t ac_e = (sum_sq > dc_e) ? (sum_sq - dc_e) : 0u;
        if (peak < 112u) {
            if (!have_clean || ac_e > best_clean_ac ||
                (ac_e == best_clean_ac && peak < best_clean_peak)) {
                have_clean = 1;
                best_clean_ac = ac_e;
                best_clean_peak = peak;
                best_clean_sat = (uint32_t)sat_cnt;
            }
        } else {
            if (!have_clip || sat_cnt < best_clip_sat ||
                (sat_cnt == best_clip_sat && peak < best_clip_peak) ||
                (sat_cnt == best_clip_sat && peak == best_clip_peak && ac_e > best_clip_ac)) {
                have_clip = 1;
                best_clip_sat = (uint32_t)sat_cnt;
                best_clip_peak = peak;
                best_clip_ac = ac_e;
            }
        }
    }

    uint32_t f_peak = have_clean ? best_clean_peak : best_clip_peak;
    uint32_t f_sat = have_clean ? best_clean_sat : best_clip_sat;
    if (f_peak > s->agc_raw_peak) s->agc_raw_peak = f_peak;
    s->agc_raw_sat += (uint64_t)f_sat;
    s->agc_raw_cnt += (uint64_t)sn;
    if (f_peak >= 120u) {
        __atomic_store_n(&s->last_clip_us, sp2_now_us(), __ATOMIC_RELEASE);
    }
}

static void sp2_resolve_hook_path(char *out, size_t cap)
{
    const char *e1 = getenv("FALCON_RADIO_HOOK_PATH");
    if (e1 && *e1) { snprintf(out, cap, "%s", e1); return; }
    const char *e2 = getenv("FALCON_HOOK_PATH");
    if (e2 && *e2) { snprintf(out, cap, "%s", e2); return; }
    char exe[512];
    exe[0] = '\0';
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (n > 0) exe[n] = '\0';
    if (iqcap_resolve_hook_path(n > 0 ? exe : NULL, out, cap) != 0) {
        /* Leave the preferred (exe-relative) or default path in out for the ENOENT message. */
        if (out[0] == '\0') snprintf(out, cap, "%s", IQCAP_HOOK_DEFAULT_PATH);
    }
}

static int sp2_read_thermal_c(int *out_c)
{
    /* Try sysfs thermal_zone first, then Goggles 3 DUSS7F/DUSS5A logcat lines. */
    DIR *d = opendir("/sys/class/thermal");
    if (d) {
        int best = -1;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;
            char p[300], b[32];
            snprintf(p, sizeof(p), "/sys/class/thermal/%s/temp", e->d_name);
            int fd = open(p, O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            ssize_t n = read(fd, b, sizeof(b) - 1);
            close(fd);
            if (n <= 0) continue;
            b[n] = '\0';
            int v = (int)strtol(b, NULL, 10);
            if (v > 1000) v /= 1000;
            if (v > best && v < 150) best = v;
        }
        closedir(d);
        if (best >= 0) { *out_c = best; return 0; }
    }

    FILE *fp = popen("logcat -d -t 60 2>/dev/null", "r");
    if (!fp) return -1;
    int got = -1, best = -1;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        int tc = 0;
        if ((iqcap_parse_thermal_logcat_line(line, &tc, NULL) & 1) && tc > 0 && tc < 150) {
            if (tc > best) best = tc;
            got = 0;
        }
    }
    pclose(fp);
    if (got == 0 && out_c) *out_c = best;
    return got;
}

static void *sp2_watchdog_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
    unsigned ticks = 0;
    int hot_streak = 0;
    while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        struct timespec req = { .tv_sec = 0, .tv_nsec = 500000000L };
        nanosleep(&req, NULL);
        if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) break;

        if (access(s->flying_path, F_OK) == 0) {
            sp2_fatal(s, ECANCELED, "O4 aircraft armed -- stopped SDR & restoring O4");
            break;
        }
        if ((++ticks % 10u) == 0u) {
            int tc = 0;
            if (sp2_read_thermal_c(&tc) == 0) {
                __atomic_store_n(&s->thermal_c, tc, __ATOMIC_RELEASE);
                if (tc >= IQCAP_THERMAL_CUTOFF_C) {
                    if (++hot_streak >= 2) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "Thermal protection: SoC %d C >= %d C -- stopped SDR & restoring O4",
                                 tc, IQCAP_THERMAL_CUTOFF_C);
                        sp2_fatal(s, ECANCELED, msg);
                        break;
                    }
                } else {
                    hot_streak = 0;
                    if (tc >= IQCAP_THERMAL_WARN_C) {
                        char msg[128];
                        snprintf(msg, sizeof(msg),
                                 "ch %d %d MHz | %d dB | WARN SoC %d C",
                                 s->channel, s->bw_mhz, s->gain_db, tc);
                        sp2_set_status(s, msg);
                    }
                }
            }
        }
    }
    return NULL;
}

static int sp2_stream_chunk(sp2_ctx_t *s, sp2_usb_t *u, const sp2_req_t *q, const sp2_req_t *next,
                            uint8_t *fbuf, ofdm_rx_t *sq_rx, uint32_t *frames_good)
{
    sp2_rsp_t r;
    if (sp2_read_exact(u, &r, (unsigned)sizeof(r), &s->stop) < 0 ||
        r.magic != SP2_HOOK_MAGIC || r.cmd != SP2_CMD_STREAM) {
        return -1;
    }
    uint32_t nf = SP2_STATUS_N(r.status);
    uint32_t fmt = SP2_STATUS_FMT(r.status);
    uint32_t fbytes = nf * 8u + (uint32_t)sizeof(struct sp2_iqp_hdr);
    if (fmt != SP2_IQP_FMT_IQ8X4 || fbytes > SP2_RADIO_FRAME_MAX) return -1;
    if (next && sp2_ask(u, next) < 0) return -1;

    for (uint32_t i = 0; i < q->a[0]; i++) {
        if (sp2_read_exact(u, fbuf, fbytes, &s->stop) < 0) return -1;
        struct sp2_iqp_hdr fh;
        memcpy(&fh, fbuf, sizeof(fh));
        if (fh.magic != SP2_IQP_MAGIC || (fh.fmt & SP2_IQP_FMT_MASK) != SP2_IQP_FMT_IQ8X4 ||
            (uint32_t)fh.n * 8u + (uint32_t)sizeof(fh) > fbytes) {
            return -1;
        }
        const uint8_t *iq = fbuf + sizeof(fh);
        /* Unconditional raw-ADC peak/saturation sensing every 4th USB frame (never burst-gated). */
        if (((s->raw_frame_ctr++) & 3u) == 0u && fh.n >= 64u) {
            sp2_sample_raw_adc(s, iq, fh.n);
        }
        /* Zero-copy inline NEON SDOT squelch with per-burst 4-ant non-clipping selection. */
        sp2_squelch_feed(s, sq_rx, (const int8_t *)iq, fh.n, FIQ1_FMT_IQ8X4);
        (*frames_good)++;
    }

    struct sp2_iqp_stats st;
    if (sp2_read_exact(u, &st, (unsigned)sizeof(st), &s->stop) < 0 ||
        st.magic != SP2_IQP_STATS_MAGIC) {
        return -1;
    }
    __atomic_fetch_add(&s->usb_lost, st.lost, __ATOMIC_RELAXED);
    return 0;
}

static int sp2_send_gapless_gain(sp2_ctx_t *s, sp2_usb_t *u, int db)
{
    static uint8_t gmsg[256];
    size_t glen = iqcap_radio_build_gapless_gain_msg(gmsg, sizeof(gmsg), db);
    if (glen == 0 || u->out_busy) return -1;
    if (sp2_urb_submit(u->fd, &g_sp2_out_urb, u->ep_out, gmsg, (int)glen) < 0) return -1;
    u->out_busy = 1;
    sp2_rsp_t grsp;
    if (sp2_read_exact(u, &grsp, (unsigned)sizeof(grsp), &s->stop) < 0 ||
        grsp.magic != SP2_HOOK_MAGIC || grsp.cmd != 8u || grsp.status != 19u || grsp.len != 0u) {
        return -1;
    }
    return 0;
}

static void *sp2_usb_feeder_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
    struct sched_param sp = { .sched_priority = 10 };
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    sp2_usb_t *u = (sp2_usb_t *)calloc(1, sizeof(*u));
    uint8_t *fbuf = (uint8_t *)malloc(SP2_RADIO_FRAME_MAX);
    ofdm_cfg_t sq_cfg;
    memset(&sq_cfg, 0, sizeof(sq_cfg));
    sq_cfg.phy_mode = OFDM_PHY_AUTO;
    /* Per-burst 4-ant non-clipping diversity in auto mode; explicit single-ant lock otherwise. */
    sq_cfg.ant_sel = (s->forced_ant >= 0) ? s->forced_ant : OFDM_ANT_AUTO;
    sq_cfg.mac_filter = 0;
    sq_cfg.ant_shared = s->ant_shared;
    ofdm_rx_t *sq_rx = ofdm_rx_create(&sq_cfg);
    if (!u || !fbuf || !sq_rx) {
        ofdm_rx_destroy(sq_rx);
        free(fbuf);
        free(u);
        sp2_fatal(s, ENOMEM, "sparrow2_sdr: out of memory in USB reader");
        goto out;
    }
    u->buf = (uint8_t *)malloc((size_t)SP2_URBS * SP2_RADIO_FRAME_MAX);
    if (!u->buf) {
        ofdm_rx_destroy(sq_rx);
        free(fbuf);
        free(u);
        sp2_fatal(s, ENOMEM, "sparrow2_sdr: cannot allocate 4 MiB USB ring");
        goto out;
    }

    int ep_in = 0, ep_out = 0;
    u->fd = iqcap_radio_open_hooked(&ep_in, &ep_out, &s->stop_sig);
    if (u->fd < 0) {
        free(u->buf);
        ofdm_rx_destroy(sq_rx);
        free(fbuf);
        free(u);
        sp2_fatal(s, EIO, "sparrow2_sdr: cannot open hooked Sparrow2 USB interface 10");
        goto out;
    }
    u->ep_in = ep_in;
    u->ep_out = ep_out;

    if (iqcap_radio_park_and_tune(u->fd, u->ep_in, u->ep_out, s->freq_mhz, s->gain_db, &s->stop_sig) < 0) {
        (void)iqcap_radio_restore_and_park(u->fd, u->ep_in, u->ep_out);
        close(u->fd);
        free(u->buf);
        ofdm_rx_destroy(sq_rx);
        free(fbuf);
        free(u);
        sp2_fatal(s, EIO, "sparrow2_sdr: failed parking/tuning Sparrow2");
        goto out;
    }

    /* Fixed manual gain ONLY: IQP_F_FAST_GAIN OFF and IQP_F_CP_OFFLOAD OFF. */
    uint32_t flags = SP2_IQP_F_CACHED | SP2_IQP_F_HOLD | SP2_IQP_F_FOUR |
                     SP2_IQP_F_BW(s->bw_code) | SP2_IQP_F_KEEP;
    if (s->bw_code == 5u) flags |= SP2_IQP_F_STRIDE(4u);
    uint32_t samps_per_frame = (SP2_RADIO_FRAME_MAX - 1024u - (unsigned)sizeof(struct sp2_iqp_hdr)) / 8u;

    int tries = 0;
    sp2_agc_t agc;
    sp2_agc_init(&agc, s->agc_en, s->gain_db);
    int cur_gain = agc.gain_db;
    __atomic_store_n(&s->live_gain_db, cur_gain, __ATOMIC_RELAXED);
    s->agc_rms_sum = 0.0;
    s->agc_rms_cnt = 0u;
    s->agc_peak = 0u;
    s->agc_bursts_win = 0u;
    s->agc_raw_peak = 0u;
    s->agc_raw_sat = 0u;
    s->agc_raw_cnt = 0u;
    s->raw_frame_ctr = 0u;
    if (s->forced_ant >= 0) {
        ofdm_rx_set_ant(sq_rx, s->forced_ant);
        __atomic_store_n(&s->active_ant, s->forced_ant, __ATOMIC_RELAXED);
    } else {
        ofdm_rx_set_ant(sq_rx, OFDM_ANT_AUTO);
    }

    while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        u->head = u->pos = u->len = 0;
        u->have = u->queued = u->out_busy = 0;
        uint32_t frames_good = 0;
        int ok = 1;

        for (unsigned i = 0; i < SP2_URBS; i++) {
            if (sp2_submit_in(u, i) < 0) { ok = 0; break; }
        }
        sp2_req_t first = { SP2_HOOK_MAGIC, SP2_CMD_STREAM, { SP2_CHUNK_FRAMES, 0x0fu, samps_per_frame, flags } };
        sp2_req_t more = first;
        more.a[3] |= SP2_IQP_F_CONTINUE;
        sp2_req_t last = first;
        last.a[0] = 1u;
        last.a[3] = (last.a[3] | SP2_IQP_F_CONTINUE) & ~SP2_IQP_F_KEEP;
        sp2_req_t q = first;

        if (ok && sp2_ask(u, &q) < 0) ok = 0;

        while (ok && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
            int want_gain = cur_gain;
            uint64_t now_g = sp2_now_us();
            uint64_t prev_eval = agc.last_eval_us;
            int prev_have = agc.have_eval;
            double w_rms = s->agc_rms_cnt ? (s->agc_rms_sum / (double)s->agc_rms_cnt) : 0.0;
            uint32_t w_peak = s->agc_peak;
            int w_bursts = (s->agc_bursts_win > 0u);
            uint32_t w_raw_peak = s->agc_raw_peak;
            uint32_t w_raw_clip_pm = s->agc_raw_cnt
                                         ? (uint32_t)((s->agc_raw_sat * 1000ULL) / s->agc_raw_cnt)
                                         : 0u;
            int do_gain = sp2_agc_step_ex(&agc, now_g, w_rms, w_peak,
                                          w_raw_peak, w_raw_clip_pm, w_bursts, &want_gain);
            if (agc.have_eval != prev_have || agc.last_eval_us != prev_eval) {
                s->agc_rms_sum = 0.0;
                s->agc_rms_cnt = 0u;
                s->agc_peak = 0u;
                s->agc_bursts_win = 0u;
                s->agc_raw_peak = 0u;
                s->agc_raw_sat = 0u;
                s->agc_raw_cnt = 0u;
            }
            if (do_gain && want_gain != cur_gain) {
                /* Gapless gain update matching mods/analog/view/radio.c: drain current
                 * chunk with next=NULL, issue CMD_WRITE, re-issue more immediately. */
                if (sp2_stream_chunk(s, u, &q, NULL, fbuf, sq_rx, &frames_good) < 0 ||
                    sp2_send_gapless_gain(s, u, want_gain) < 0 ||
                    sp2_ask(u, &more) < 0) {
                    ok = 0;
                } else {
                    cur_gain = want_gain;
                    __atomic_store_n(&s->live_gain_db, cur_gain, __ATOMIC_RELAXED);
                    q = more;
                }
            } else {
                if (sp2_stream_chunk(s, u, &q, &more, fbuf, sq_rx, &frames_good) < 0) {
                    ok = 0;
                } else {
                    q = more;
                }
            }
        }

        if (ok) {
            (void)sp2_stream_chunk(s, u, &q, &last, fbuf, sq_rx, &frames_good);
            (void)sp2_stream_chunk(s, u, &last, NULL, fbuf, sq_rx, &frames_good);
        }
        sp2_queue_stop(u);

        if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) break;
        if (frames_good > 500u) tries = 0;
        if (++tries > 3) {
            sp2_fatal(s, EIO, "sparrow2_sdr: USB stream failed 3 times -- restoring O4");
            break;
        }
        s->usb_restarts++;
        usleep(300000);
        uint8_t junk[16384];
        struct usbdevfs_bulktransfer b = { .ep = (unsigned)u->ep_in, .len = sizeof(junk), .timeout = 50, .data = junk };
        while (ioctl(u->fd, USBDEVFS_BULK, &b) > 0) { }
    }

    if (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        sp2_squelch_flush(s, sq_rx, FIQ1_FMT_IQ8X4);
    }
    (void)iqcap_radio_restore_and_park(u->fd, u->ep_in, u->ep_out);
    close(u->fd);
    /* Free URB buffer strictly after close(fd) so kernel cannot DMA into freed memory. */
    free(u->buf);
    ofdm_rx_destroy(sq_rx);
    free(fbuf);
    free(u);

out:
    __atomic_store_n(&s->feeder_done, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->squelch_done, 1, __ATOMIC_RELEASE);
    sp2_signal_all(s);
    return NULL;
}

static void sp2_guardian_spawn(sp2_ctx_t *s)
{
    int pfd[2];
    if (pipe(pfd) != 0) return;
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return;
    }
    if (pid == 0) {
        /* Guardian ignores group termination signals until parent writes 'K' or dies (pipe EOF). */
        close(pfd[1]);
        if (s->lock_fd >= 0) close(s->lock_fd);
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        signal(SIGPIPE, SIG_IGN);
        char b = 0;
        ssize_t n;
        do {
            n = read(pfd[0], &b, 1);
        } while (n < 0 && errno == EINTR);
        close(pfd[0]);
        if (n == 1 && b == 'K') _exit(0);
        iqcap_gfsk_back();
        (void)iqcap_radio_stock(1);
        iqcap_remove_boot_id_marker(s->analog_dir);
        _exit(0);
    }
    close(pfd[0]);
    s->guardian_fd = pfd[1];
    s->guardian_pid = pid;
}

static void sp2_guardian_finish(sp2_ctx_t *s, int clean)
{
    if (s->guardian_fd >= 0) {
        if (clean) (void)!write(s->guardian_fd, "K", 1);
        close(s->guardian_fd);
        s->guardian_fd = -1;
    }
    if (s->guardian_pid > 0) {
        (void)waitpid(s->guardian_pid, NULL, 0);
        s->guardian_pid = -1;
    }
}

#else /* !__ANDROID__ host offline FIQ1 feeder */

static void *sp2_fiq_feeder_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
    const uint32_t chunk_samps = 3966u;
    const size_t bps = (s->fiq_fmt == FIQ1_FMT_IQ8X4) ? 8u : 2u;
    uint8_t *buf = (uint8_t *)malloc((size_t)chunk_samps * bps);
    ofdm_cfg_t sq_cfg;
    memset(&sq_cfg, 0, sizeof(sq_cfg));
    sq_cfg.phy_mode = OFDM_PHY_AUTO;
    sq_cfg.ant_sel = (s->forced_ant >= 0) ? s->forced_ant : OFDM_ANT_AUTO;
    sq_cfg.mac_filter = 0;
    sq_cfg.ant_shared = s->ant_shared;
    ofdm_rx_t *sq_rx = ofdm_rx_create(&sq_cfg);
    if (!buf || !sq_rx) {
        ofdm_rx_destroy(sq_rx);
        free(buf);
        sp2_fatal(s, ENOMEM, "sparrow2_sdr: out of memory in FIQ1 feeder");
        goto out;
    }
    if (s->forced_ant < 0 && s->fiq_fmt != FIQ1_FMT_IQ8X4) {
        ofdm_rx_set_ant(sq_rx, OFDM_ANT_BEST);
    }

    while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE) && s->fiq_remaining > 0) {
        uint32_t want = chunk_samps;
        if ((uint64_t)want > s->fiq_remaining) want = (uint32_t)s->fiq_remaining;
        size_t got = fread(buf, bps, want, s->fiq_fp);
        if (got == 0) {
            if (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
                if (ferror(s->fiq_fp)) {
                    sp2_fatal(s, EIO, "sparrow2_sdr: FIQ1 read failed");
                } else {
                    sp2_fatal(s, EIO, "sparrow2_sdr: FIQ1 stream ended early");
                }
            }
            break;
        }
        sp2_squelch_feed(s, sq_rx, (const int8_t *)buf, got, s->fiq_fmt);
        s->fiq_remaining -= got;
        if (got < want && s->fiq_remaining > 0) {
            sp2_fatal(s, EIO, "sparrow2_sdr: FIQ1 stream ended early");
            break;
        }
    }
    if (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        sp2_squelch_flush(s, sq_rx, s->fiq_fmt);
    }
    ofdm_rx_destroy(sq_rx);
    free(buf);

out:
    __atomic_store_n(&s->feeder_done, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->squelch_done, 1, __ATOMIC_RELEASE);
    sp2_signal_all(s);
    return NULL;
}

#endif /* __ANDROID__ */

static void sp2_free_ctx(sp2_ctx_t *s)
{
    if (!s) return;
    pthread_mutex_destroy(&s->status_mu);
    pthread_mutex_destroy(&s->b_mu);
    pthread_cond_destroy(&s->b_cv);
    pthread_cond_destroy(&s->b_space_cv);
    pthread_mutex_destroy(&s->o_mu);
    pthread_cond_destroy(&s->o_cv);
    ofdm_ant_shared_destroy(s->ant_shared);
    free(s->burst_q);
    free(s->out_q);
    free(s);
}

static void sparrow2_close(falcon_rx_transport_t *t)
{
    sp2_ctx_t *s = t ? (sp2_ctx_t *)t->priv : NULL;
    if (!s) return;

    __atomic_store_n(&s->stop, 1, __ATOMIC_RELEASE);
    s->stop_sig = 1;
    sp2_signal_all(s);

#ifdef __ANDROID__
    if (s->th_watchdog_started) pthread_join(s->th_watchdog, NULL);
#endif
    if (s->th_feeder_started) pthread_join(s->th_feeder, NULL);
    __atomic_store_n(&s->feeder_done, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->squelch_done, 1, __ATOMIC_RELEASE);
    sp2_signal_all(s);
    if (s->th_workers_started) {
        for (int i = 0; i < s->th_workers_started; i++) pthread_join(s->th_workers[i], NULL);
    }

#ifdef __ANDROID__
    if (s->radio_loaded) {
        iqcap_gfsk_back();
        (void)iqcap_radio_stock(1);
        iqcap_remove_boot_id_marker(s->analog_dir);
        s->radio_loaded = 0;
    }
    sp2_guardian_finish(s, 1);
    if (s->lock_fd >= 0) {
        close(s->lock_fd);
        s->lock_fd = -1;
    }
#else
    if (s->fiq_fp) {
        fclose(s->fiq_fp);
        s->fiq_fp = NULL;
    }
#endif

    sp2_free_ctx(s);
    t->priv = NULL;
}

static int sparrow2_open(falcon_rx_transport_t *t, falcon_rx_transport_opts_t *opts)
{
    int ch = (opts && opts->channel > 0) ? opts->channel : 149;
    int bw_mhz = (opts && opts->bw_mhz == 20) ? 20 : 10;
    uint32_t freq_mhz = 5000u + (uint32_t)ch * 5u;
    if (freq_mhz < 5470u || freq_mhz > 5969u) {
        snprintf(t->status, sizeof(t->status),
                 "sparrow2_sdr: ch %d (%u MHz) outside Band-4 bounds (5470..5969 MHz)", ch, freq_mhz);
        errno = EINVAL;
        return -1;
    }

    int init_gain = SP2_DEFAULT_GAIN_DB;
    if (opts && opts->gain_set) init_gain = iqcap_clamp_gain_db(opts->gain_db);
    const char *env_gain = getenv("FALCON_GAIN_DB");
    if (env_gain && *env_gain) init_gain = iqcap_clamp_gain_db((int)strtol(env_gain, NULL, 10));

    int init_agc = 1;
    if (opts && opts->agc_set) init_agc = opts->agc_en ? 1 : 0;
    const char *env_agc = getenv("FALCON_SDR_AGC");
    if (env_agc && *env_agc) init_agc = (strtol(env_agc, NULL, 10) != 0);

    int init_ant = -1;
    if (opts && opts->ant_set && opts->ant_sel >= -1 && opts->ant_sel <= 3) {
        init_ant = opts->ant_sel;
    }
    const char *env_ant = getenv("FALCON_SDR_ANT");
    if (env_ant && *env_ant) {
        long ea = strtol(env_ant, NULL, 10);
        if (ea >= -1 && ea <= 3) init_ant = (int)ea;
    }

    sp2_ctx_t *s = (sp2_ctx_t *)calloc(1, sizeof(*s));
    if (!s) { errno = ENOMEM; return -1; }
    s->channel = ch;
    s->bw_mhz = bw_mhz;
    s->freq_mhz = freq_mhz;
    s->bw_code = (bw_mhz == 20) ? 5u : 4u;
    init_gain = sp2_agc_clamp(init_gain);
    s->gain_db = init_gain;
    s->live_gain_db = init_gain;
    s->agc_en = init_agc;
    s->forced_ant = init_ant;
    if (opts) {
        s->onboard_frame_cb = opts->onboard_frame_cb;
        s->onboard_frame_user = opts->onboard_frame_user;
    }
#ifdef __ANDROID__
    s->reorder_hold_ns = SP2_REORDER_HOLD_NS;
#else
    /* Offline host replay has no real-time pacing (ASan runs can exceed any wall-clock
     * hold); default to waiting for the in-order head. Tests can set the env below. */
    s->reorder_hold_ns = 0;
#endif
    const char *env_hold = getenv("FALCON_SP2_REORDER_HOLD_MS");
    if (env_hold && *env_hold) {
        char *endp = NULL;
        long hold_ms = strtol(env_hold, &endp, 10);
        if (endp && *endp == '\0' && hold_ms >= 0 && hold_ms <= 1000)
            s->reorder_hold_ns = (uint64_t)hold_ms * 1000000ULL;
    }
    s->t0_us = sp2_now_us();
    s->last_wall_ns = sp2_now_ns();
    s->last_cpu_ns = sp2_cpu_ns();

    pthread_mutex_init(&s->status_mu, NULL);
    pthread_mutex_init(&s->b_mu, NULL);
    sp2_cond_init_mono(&s->b_cv);
    sp2_cond_init_mono(&s->b_space_cv);
    pthread_mutex_init(&s->o_mu, NULL);
    sp2_cond_init_mono(&s->o_cv);

    s->burst_q = (sp2_burst_slot_t *)malloc(SP2_BURST_SLOTS * sizeof(*s->burst_q));
    s->out_q = (sp2_out_slot_t *)malloc(SP2_OUT_SLOTS * sizeof(*s->out_q));
    s->ant_shared = ofdm_ant_shared_create();
    if (!s->burst_q || !s->out_q || !s->ant_shared) {
        sp2_free_ctx(s);
        errno = ENOMEM;
        return -1;
    }

#ifdef __ANDROID__
    s->lock_fd = -1;
    s->guardian_fd = -1;
    s->guardian_pid = -1;

    const char *adir = getenv("FALCON_ANALOG_DIR");
    snprintf(s->analog_dir, sizeof(s->analog_dir), "%s",
             (adir && *adir) ? adir : IQCAP_ANALOG_DEFAULT_DIR);
    sp2_resolve_hook_path(s->hook_path, sizeof(s->hook_path));
    snprintf(s->flying_path, sizeof(s->flying_path), "%s/%s",
             s->analog_dir, IQCAP_FILES_FLYING);

    char err[256] = "";
    errno = 0;
    if (iqcap_check_live_preflight(s->analog_dir, s->hook_path, &s->lock_fd, err, sizeof(err)) != 0) {
        int e = errno ? errno : EIO;
        snprintf(t->status, sizeof(t->status), "sparrow2_sdr: %s", err);
        sp2_free_ctx(s);
        errno = e;
        return -1;
    }

    sp2_guardian_spawn(s);
    if (iqcap_write_boot_id_marker(s->analog_dir) != 0) {
        snprintf(t->status, sizeof(t->status), "sparrow2_sdr: cannot write radio boot_id marker");
        sp2_guardian_finish(s, 1);
        if (s->lock_fd >= 0) close(s->lock_fd);
        sp2_free_ctx(s);
        errno = EIO;
        return -1;
    }
    s->radio_loaded = 1;
    (void)iqcap_gfsk_quiet();

    volatile sig_atomic_t load_stop = 0;
    if (iqcap_radio_load_unmodified(s->hook_path, &load_stop, err, sizeof(err)) != 0) {
        snprintf(t->status, sizeof(t->status), "sparrow2_sdr: hook load failed: %s", err);
        iqcap_gfsk_back();
        (void)iqcap_radio_stock(1);
        iqcap_remove_boot_id_marker(s->analog_dir);
        s->radio_loaded = 0;
        sp2_guardian_finish(s, 1);
        if (s->lock_fd >= 0) close(s->lock_fd);
        sp2_free_ctx(s);
        errno = EIO;
        return -1;
    }

    t->priv = s;
    snprintf(s->status, sizeof(s->status), "ch %d %d MHz | gain %d dB | live Sparrow2",
             s->channel, s->bw_mhz, s->gain_db);
    snprintf(t->status, sizeof(t->status), "%s", s->status);

    for (int i = 0; i < SP2_WORKERS; i++) {
        if (pthread_create(&s->th_workers[i], NULL, sp2_worker_thread, s) != 0) {
            sparrow2_close(t);
            errno = EAGAIN;
            return -1;
        }
        s->th_workers_started++;
    }
    if (pthread_create(&s->th_feeder, NULL, sp2_usb_feeder_thread, s) != 0) {
        sparrow2_close(t);
        errno = EAGAIN;
        return -1;
    }
    s->th_feeder_started = 1;
    if (pthread_create(&s->th_watchdog, NULL, sp2_watchdog_thread, s) != 0) {
        sparrow2_close(t);
        errno = EAGAIN;
        return -1;
    }
    s->th_watchdog_started = 1;
    return 0;

#else /* !__ANDROID__ host offline FIQ1 mode */
    const char *iq_path = (opts && opts->source && opts->source[0])
                              ? opts->source
                              : getenv("FALCON_SPARROW2_IQ_FILE");
    if (!iq_path || !iq_path[0]) {
        snprintf(t->status, sizeof(t->status),
                 "sparrow2_sdr: Sparrow2 hardware unavailable on host (pass -f file.iq for offline FIQ1 replay)");
        sp2_free_ctx(s);
        errno = ENOTSUP;
        return -1;
    }

    FILE *fp = fopen(iq_path, "rb");
    if (!fp) {
        int e = errno ? errno : ENOENT;
        snprintf(t->status, sizeof(t->status), "sparrow2_sdr: cannot open %s: %s", iq_path, strerror(e));
        sp2_free_ctx(s);
        errno = e;
        return -1;
    }
    fiq1_hdr_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || fiq1_hdr_validate(&hdr) != 0) {
        fclose(fp);
        snprintf(t->status, sizeof(t->status), "sparrow2_sdr: invalid FIQ1 header in %s", iq_path);
        sp2_free_ctx(s);
        errno = EINVAL;
        return -1;
    }
    s->fiq_fp = fp;
    s->fiq_fmt = hdr.fmt;
    s->fiq_remaining = hdr.total_samples;
    s->freq_mhz = hdr.center_freq_mhz;
    t->priv = s;
    snprintf(s->status, sizeof(s->status), "offline FIQ1 %s (%u MHz)", iq_path, hdr.center_freq_mhz);
    snprintf(t->status, sizeof(t->status), "%s", s->status);

    for (int i = 0; i < SP2_WORKERS; i++) {
        if (pthread_create(&s->th_workers[i], NULL, sp2_worker_thread, s) != 0) {
            sparrow2_close(t);
            errno = EAGAIN;
            return -1;
        }
        s->th_workers_started++;
    }
    if (pthread_create(&s->th_feeder, NULL, sp2_fiq_feeder_thread, s) != 0) {
        sparrow2_close(t);
        errno = EAGAIN;
        return -1;
    }
    s->th_feeder_started = 1;
    return 0;
#endif
}

static int sparrow2_read(falcon_rx_transport_t *t, uint8_t *buf, size_t cap,
                         size_t *len, uint32_t *ts_ms, int timeout_ms)
{
    sp2_ctx_t *s = t ? (sp2_ctx_t *)t->priv : NULL;
    if (!s || !buf || !len) { errno = EINVAL; return -1; }
    *len = 0;
    if (ts_ms) *ts_ms = 0;

    struct timespec dl;
    sp2_deadline_ms(&dl, timeout_ms);

    pthread_mutex_lock(&s->o_mu);
    while (s->o_count == 0) {
        if (s->reorder_hold_ns > 0 && s->reorder_wait_since_ns != 0) {
            sp2_reorder_flush_locked(s, sp2_now_ns());
            if (s->o_count > 0) break;
        }
        int ferr = __atomic_load_n(&s->fatal_errno, __ATOMIC_ACQUIRE);
        if (ferr != 0) {
            pthread_mutex_unlock(&s->o_mu);
            pthread_mutex_lock(&s->status_mu);
            snprintf(t->status, sizeof(t->status), "%s", s->status);
            pthread_mutex_unlock(&s->status_mu);
            errno = ferr;
            return -1;
        }
        if (s->workers_done >= SP2_WORKERS && __atomic_load_n(&s->squelch_done, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&s->o_mu);
            errno = 0;
            return -1;
        }
        struct timespec wait_dl = dl;
        if (s->reorder_hold_ns > 0 && s->reorder_wait_since_ns != 0) {
            uint64_t rdl_ns = s->reorder_wait_since_ns + s->reorder_hold_ns;
            uint64_t dl_ns = (uint64_t)dl.tv_sec * 1000000000ULL + (uint64_t)dl.tv_nsec;
            if (rdl_ns < dl_ns) {
                wait_dl.tv_sec = (time_t)(rdl_ns / 1000000000ULL);
                wait_dl.tv_nsec = (long)(rdl_ns % 1000000000ULL);
            }
        }
        int wr = pthread_cond_timedwait(&s->o_cv, &s->o_mu, &wait_dl);
        if (wr == ETIMEDOUT) {
            if (s->reorder_hold_ns > 0 && s->reorder_wait_since_ns != 0) {
                sp2_reorder_flush_locked(s, sp2_now_ns());
                if (s->o_count > 0) break;
            }
            uint64_t now_ns = sp2_now_ns();
            uint64_t dl_ns = (uint64_t)dl.tv_sec * 1000000000ULL + (uint64_t)dl.tv_nsec;
            if (now_ns >= dl_ns) {
                pthread_mutex_unlock(&s->o_mu);
                return 0;
            }
        }
    }

    sp2_out_slot_t *slot = &s->out_q[s->o_head];
    size_t n = slot->len;
    if (n > cap) n = cap;
    memcpy(buf, slot->data, n);
    *len = n;
    if (ts_ms) *ts_ms = slot->ts_ms;
    s->o_head = (s->o_head + 1u) % SP2_OUT_SLOTS;
    s->o_count--;
    pthread_mutex_unlock(&s->o_mu);

    pthread_mutex_lock(&s->status_mu);
    snprintf(t->status, sizeof(t->status), "%s", s->status);
    pthread_mutex_unlock(&s->status_mu);
    return 1;
}

static int sparrow2_format_stats(falcon_rx_transport_t *t, char *out, size_t cap)
{
    sp2_ctx_t *s = t ? (sp2_ctx_t *)t->priv : NULL;
    if (!s || !out || cap == 0) return 0;

    uint64_t now_w = sp2_now_ns();
    uint64_t now_c = sp2_cpu_ns();
    uint64_t dw = (now_w > s->last_wall_ns) ? (now_w - s->last_wall_ns) : 0u;
    uint64_t dc = (now_c > s->last_cpu_ns) ? (now_c - s->last_cpu_ns) : 0u;
    double cpu_pct = (dw > 0u) ? ((double)dc * 100.0 / (double)dw) : 0.0;
    s->last_wall_ns = now_w;
    s->last_cpu_ns = now_c;

    int ant = __atomic_load_n(&s->active_ant, __ATOMIC_RELAXED);
    uint64_t bursts = __atomic_load_n(&s->bursts, __ATOMIC_RELAXED);
    uint64_t fcs_ok = __atomic_load_n(&s->fcs_ok, __ATOMIC_RELAXED);
    uint64_t fcs_bad = __atomic_load_n(&s->fcs_bad, __ATOMIC_RELAXED);
    uint64_t usb_lost = __atomic_load_n(&s->usb_lost, __ATOMIC_RELAXED);
    uint64_t ring_drop = __atomic_load_n(&s->b_drops, __ATOMIC_RELAXED);
    uint64_t hdd_r = __atomic_load_n(&s->hdd_retries, __ATOMIC_RELAXED);
    uint64_t hdd_skip = __atomic_load_n(&s->hdd_skipped, __ATOMIC_RELAXED);
    uint64_t last_clip = __atomic_load_n(&s->last_clip_us, __ATOMIC_RELAXED);
    int clip_now = (last_clip != 0 && sp2_now_us() <= last_clip + 2000000ULL) ? 1 : 0;
    uint64_t mrc_r = __atomic_load_n(&s->mrc_retries, __ATOMIC_RELAXED);
    uint64_t mrc_ok = __atomic_load_n(&s->mrc_recovered, __ATOMIC_RELAXED);
    uint64_t mrc_skip = __atomic_load_n(&s->mrc_skipped, __ATOMIC_RELAXED);
    uint64_t dec_att = __atomic_load_n(&s->dec_attempts, __ATOMIC_RELAXED);
    double hdd_pct = dec_att > 0 ? (100.0 * (double)hdd_r / (double)dec_att) : 0.0;
    int tc = __atomic_load_n(&s->thermal_c, __ATOMIC_RELAXED);

    pthread_mutex_lock(&s->b_mu);
    uint32_t q_max = s->q_max_win;
    s->q_max_win = (uint32_t)s->b_count;
    pthread_mutex_unlock(&s->b_mu);

    uint32_t lcopy[SP2_LAT_RING];
    uint32_t lcnt = 0;
    pthread_mutex_lock(&s->o_mu);
    lcnt = s->lat_cnt;
    if (lcnt > 0) memcpy(lcopy, s->lat_ring, lcnt * sizeof(uint32_t));
    uint64_t reorder_to = s->reorder_to;
    uint64_t reorder_drop = s->reorder_drop;
    pthread_mutex_unlock(&s->o_mu);
    double p95_ms = 0.0;
    if (lcnt > 0) {
        for (uint32_t i = 1; i < lcnt; i++) {
            uint32_t key = lcopy[i];
            uint32_t j = i;
            while (j > 0 && lcopy[j - 1u] > key) {
                lcopy[j] = lcopy[j - 1u];
                j--;
            }
            lcopy[j] = key;
        }
        uint32_t idx = (lcnt * 95u) / 100u;
        if (idx >= lcnt) idx = lcnt - 1u;
        p95_ms = (double)lcopy[idx] / 1000.0;
    }

    int n = snprintf(out, cap,
                     "sdr: ch=%d ant=%d gain=%d agc=%d bw=%u bursts=%llu fcs_ok=%llu fcs_bad=%llu "
                     "usb_lost=%llu ring_drop=%llu cpu_pct=%.1f q_max=%u p95_ms=%.1f hdd_pct=%.1f "
                     "hdd_skip=%llu mrc_retry=%llu mrc_ok=%llu mrc_skip=%llu reorder_to=%llu reorder_drop=%llu clip=%d",
                     s->channel, ant, __atomic_load_n(&s->live_gain_db, __ATOMIC_RELAXED), s->agc_en,
                     (unsigned)s->bw_code,
                     (unsigned long long)bursts,
                     (unsigned long long)fcs_ok,
                     (unsigned long long)fcs_bad,
                     (unsigned long long)usb_lost,
                     (unsigned long long)ring_drop,
                     cpu_pct, q_max, p95_ms, hdd_pct,
                     (unsigned long long)hdd_skip,
                     (unsigned long long)mrc_r, (unsigned long long)mrc_ok,
                     (unsigned long long)mrc_skip,
                     (unsigned long long)reorder_to, (unsigned long long)reorder_drop,
                     clip_now);
    if (n > 0 && (size_t)n < cap && tc > 0) {
        int m = snprintf(out + n, cap - (size_t)n, " temp=%dC", tc);
        if (m > 0) n += m;
    }
    return n > 0 ? n : 0;
}

/* Structured live diagnostics for the on-goggles HUD (same counters as format_stats,
 * without mutating the CPU accounting window). */
static void sparrow2_get_diag(falcon_rx_transport_t *t, falcon_rx_transport_diag_t *out)
{
    sp2_ctx_t *s = t ? (sp2_ctx_t *)t->priv : NULL;
    if (!s || !out) return;
    uint64_t fcs_ok = __atomic_load_n(&s->fcs_ok, __ATOMIC_RELAXED);
    uint64_t fcs_bad = __atomic_load_n(&s->fcs_bad, __ATOMIC_RELAXED);
    out->bursts = __atomic_load_n(&s->bursts, __ATOMIC_RELAXED);
    out->fcs_ok = fcs_ok;
    out->fcs_bad = fcs_bad;
    out->fcs_bad_salvaged = 0;
    out->fcs_ok_pct = (fcs_ok + fcs_bad) > 0u
                          ? (100.0 * (double)fcs_ok / (double)(fcs_ok + fcs_bad))
                          : -1.0;
    out->mrc_retries = __atomic_load_n(&s->mrc_retries, __ATOMIC_RELAXED);
    out->mrc_recovered = __atomic_load_n(&s->mrc_recovered, __ATOMIC_RELAXED);
    out->hdd_skipped = __atomic_load_n(&s->hdd_skipped, __ATOMIC_RELAXED);
    out->ring_drop = __atomic_load_n(&s->b_drops, __ATOMIC_RELAXED);
    out->gain_db = __atomic_load_n(&s->live_gain_db, __ATOMIC_RELAXED);
    out->agc_en = s->agc_en;
    {
        uint64_t last_clip = __atomic_load_n(&s->last_clip_us, __ATOMIC_RELAXED);
        uint64_t now_us = sp2_now_us();
        out->clip = (last_clip != 0 && now_us <= last_clip + 2000000ULL) ? 1 : 0;
    }
    uint64_t now_w = sp2_now_ns();
    uint64_t now_c = sp2_cpu_ns();
    uint64_t dw = (s->last_wall_ns && now_w > s->last_wall_ns)
                      ? (now_w - s->last_wall_ns) : 0u;
    uint64_t dc = (s->last_cpu_ns && now_c > s->last_cpu_ns)
                      ? (now_c - s->last_cpu_ns) : 0u;
    out->cpu_pct = dw > 0u ? ((double)dc * 100.0 / (double)dw) : 0.0;

    uint32_t lcopy[SP2_LAT_RING];
    uint32_t lcnt = 0;
    pthread_mutex_lock(&s->o_mu);
    lcnt = s->lat_cnt;
    if (lcnt > SP2_LAT_RING) lcnt = SP2_LAT_RING;
    if (lcnt > 0) memcpy(lcopy, s->lat_ring, lcnt * sizeof(uint32_t));
    out->reorder_drop = s->reorder_drop;
    pthread_mutex_unlock(&s->o_mu);
    if (lcnt > 0) {
        for (uint32_t i = 1; i < lcnt; i++) {
            uint32_t key = lcopy[i];
            uint32_t j = i;
            while (j > 0 && lcopy[j - 1u] > key) {
                lcopy[j] = lcopy[j - 1u];
                j--;
            }
            lcopy[j] = key;
        }
        uint32_t idx = (lcnt * 95u) / 100u;
        if (idx >= lcnt) idx = lcnt - 1u;
        out->p95_ms = (double)lcopy[idx] / 1000.0;
    }
}

const falcon_rx_transport_ops_t falcon_transport_sparrow2_sdr = {
    "sparrow2_sdr", sparrow2_open, sparrow2_read, sparrow2_close, sparrow2_format_stats,
    sparrow2_get_diag,
};
