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
 *   - Zero TX writes; refuses to start while an O4 aircraft is armed or that cannot be known, while another mod has
 *     the radio, or without a reading of the processor's temperature
 *   - The guardian (radio_guard.h) puts DJI's firmware back however this process ends, and keeps the locks until then
 *   - Watchdog thread stops the SDR on an armed aircraft, at 82 C (2x), or when the temperature is no longer measured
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
#include "radio_guard.h"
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
#include "oipc_radio_hook.h"

#include <dirent.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

#define SP2_BURST_SLOTS       48u
#define SP2_OUT_SLOTS         64u
#define SP2_OUT_MAX_BYTES     OFDM_MAX_PSDU_BYTES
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
#define SP2_REFUSALS 3
#define SP2_LAT_RING          256u
#define SP2_DEFAULT_GAIN_DB   (-5)
/* Rounding to 8 bits is 4.6 of the radio's steps, the receiver's own noise 0.33 at 0 dB (OpenOFDM, view/gain.h, at half
 * this bandwidth; here 3 dB more). They are equal at about +20 dB: below it a weak signal drowns in the rounding. The
 * price is that a strong one clips, from about -95 + 66 - 20 = -49 dBm at its peaks (the level formula of OpenOFDM's
 * view/iq_capture.c). FALCON_GAIN_DB sets another. */
#define SP2_DEFAULT_GAIN_20_DB 20
#define SP2_CLIP_PEAK          120u        /* of 127 */
#define SP2_CLIP_TELL_US       10000000ULL /* say it again */
/* The antenna when one is asked for at 20 MHz. 2 is the one its program prefers and OpenOFDM's recorder falls back to. */
#define SP2_ONE_ANT_DEFAULT   2
#define SP2_FOUR_FAILS        3   /* so many failed streams of four antennas, then one antenna for good; */
#define SP2_FOUR_STEADY       10000u /* those before a stream of so many frames, 5 s, do not count */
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

#define SP2_BURST_PAD         32u     /* zeros behind each array: the decoder reads whole vectors */
/* The samples of the waiting bursts share one ring: 48 of the longest bursts of one antenna, or 9 of four, 100 ms. A place for
 * the longest burst in every slot would come to 91 MB, about what the goggles have free. */
#define SP2_RING_BYTES        (SP2_BURST_SLOTS * 2u * (OFDM_MAX_BURST_RAW + 2u * SP2_BURST_PAD))

typedef struct {
    int8_t  *i_raw, *q_raw;     /* in the ring */
    int8_t  *i_raw2, *q_raw2;   /* of a second antenna, or NULL */
    int8_t  *raw_iq8x4;         /* of all four antennas, or NULL */
    size_t   ring_end;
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

/* What the longest burst can hold, at 30.72 MS/s: a frame takes 40 us (1228 samples) with one data symbol, and a symbol of
 * 4 us (3072/25 samples) has 260 data bits at the fastest rate of one spatial stream. Half-clocked frames are the same,
 * sample for sample. Symbols with the short guard interval are a tenth shorter, but the decoder takes at most 8 frames from
 * a burst (MAX_FRAMES_PER_BURST in ofdm_rx.c), and those fit. */
#define SP2_BURST_FRAMES      (OFDM_MAX_BURST_RAW / 1228u + 1u)
#define SP2_BURST_BYTES       (OFDM_MAX_BURST_RAW * 1625u / 6144u)
_Static_assert(SP2_BURST_BYTES >= SP2_OUT_MAX_BYTES, "a burst holds the longest frame");

/* The decoded frames of one burst, in the order they were sent */
typedef struct {
    size_t   count, used;       /* frames, and bytes in data */
    struct {
        size_t len;
        int    have_meta;
        ofdm_pkt_meta_t meta;
    } frame[SP2_BURST_FRAMES];
    uint8_t  data[SP2_BURST_BYTES];
} sp2_frames_t;

typedef struct {
    int      ready;
    uint32_t ts_ms;
    uint64_t seq;
    sp2_frames_t frames;
} sp2_reorder_slot_t;

typedef struct {
    int channel;
    int bw_mhz;
    uint32_t freq_mhz;
    uint8_t bw_code;
    int gain_db;
    int live_gain_db;
    int agc_en;
    int agc_asked;  /* what agc_en is with one antenna */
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
    int8_t *ring;
    size_t b_head, b_tail, b_count;
    size_t b_old, b_used;       /* the oldest slot whose samples are still needed, and how many from there on */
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
    uint64_t reorder_drop;      /* frames of late bursts, dropped rather than emitted out of order */
    uint64_t frame_drop;        /* frames that did not fit in their burst's slot */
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
    uint64_t paused;            /* how often the radio itself stopped the stream */
    int cfo_hz;
    uint64_t last_rx_ok_us;
    uint64_t last_cpu_ns;
    uint64_t last_wall_ns;
    int active_ant;
    int thermal_c;
    uint64_t ht_refused[SP2_REFUSALS];
    int refused_said[SP2_REFUSALS];
    int no_rt_said;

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
    const struct sp2_stream *stream;
    uint32_t stream_flags;
    int one_ant;                /* the antenna a one-antenna stream has, -1 at 10 MHz: all four come */
    int four;                   /* atomic: 20 MHz, and the radio combines all four antennas into the one stream */
    char analog_dir[256];
    char run_root[256];
    char hook_path[512];
    oipc_radio radio;
    oipc_heat_watch heat;
    uint32_t feed_steps;        /* atomic: the USB reader still does something */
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

/* Hands on what a burst gave and frees its slot. */
static void sp2_emit_locked(sp2_ctx_t *s, sp2_reorder_slot_t *rs)
{
    const sp2_frames_t *f = &rs->frames;
    const uint8_t *data = f->data;
    for (size_t i = 0; rs->ready && i < f->count; i++) {
        sp2_out_push_locked(s, data, f->frame[i].len, rs->ts_ms, &f->frame[i].meta, f->frame[i].have_meta);
        data += f->frame[i].len;
    }
    rs->ready = 0;
}

/* The next burst is the one all wait for now, and gets the whole hold time: it may have begun only a moment ago. */
static void sp2_next_head_locked(sp2_ctx_t *s)
{
    s->o_next_seq++;
    s->reorder_wait_since_ns = 0;
}

static void sp2_reorder_flush_locked(sp2_ctx_t *s, uint64_t now_ns)
{
    for (;;) {
        for (;;) {
            sp2_reorder_slot_t *rs = &s->reorder[s->o_next_seq % SP2_REORDER_SLOTS];
            if (!rs->ready || rs->seq != s->o_next_seq) break;
            sp2_emit_locked(s, rs);
            sp2_next_head_locked(s);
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
                    if (rs->seq == seq) sp2_emit_locked(s, rs);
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

static void sp2_seq_complete(sp2_ctx_t *s, uint64_t seq, uint64_t enq_ns, const sp2_frames_t *f, uint32_t ts_ms)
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
        if (old->ready && old->seq == s->o_next_seq && old->frames.count > 0) {
            s->reorder_to++;
            sp2_emit_locked(s, old);
        }
        old->ready = 0;
        sp2_next_head_locked(s);
        sp2_reorder_flush_locked(s, now_ns);
    }
    if (seq < s->o_next_seq) {
        /* Late burst after a timeout: never emit it out of order (that scrambles SBI
         * blocks and wipes video sync). Drop it; the block-id gap is handled downstream. */
        s->reorder_drop += f->count;
        pthread_mutex_unlock(&s->o_mu);
        return;
    }
    sp2_reorder_slot_t *rs = &s->reorder[seq % SP2_REORDER_SLOTS];
    if (rs->seq != seq) sp2_emit_locked(s, rs);
    rs->ready = 1;
    rs->seq = seq;
    rs->ts_ms = ts_ms;
    rs->frames.count = f->count;
    rs->frames.used = f->used;
    memcpy(rs->frames.frame, f->frame, f->count * sizeof(f->frame[0]));
    memcpy(rs->frames.data, f->data, f->used);
    sp2_reorder_flush_locked(s, now_ns);
    pthread_mutex_unlock(&s->o_mu);
}

typedef struct {
    sp2_ctx_t *s;
    uint32_t ts_ms;
    sp2_frames_t frames;
} sp2_worker_cb_t;

/* Room for need bytes in one piece, or NULL while there is none. Bursts are decoded side by side and end in any order, but their
 * room is given back in the order in which it was taken. */
static int8_t *sp2_ring_place(sp2_ctx_t *s, size_t need)
{
    while (s->b_used > 0u && !s->burst_q[s->b_old].busy) {
        s->b_old = (s->b_old + 1u) % SP2_BURST_SLOTS;
        s->b_used--;
    }
    if (s->b_used == SP2_BURST_SLOTS || need > SP2_RING_BYTES) return NULL;
    if (s->b_used == 0u) return s->ring;
    const size_t from = (size_t)(s->burst_q[s->b_old].i_raw - s->ring);
    const size_t to = s->burst_q[(s->b_tail + SP2_BURST_SLOTS - 1u) % SP2_BURST_SLOTS].ring_end;
    if (to > from) {
        if (SP2_RING_BYTES - to >= need) return s->ring + to;
        return from >= need ? s->ring : NULL;
    }
    return from - to >= need ? s->ring + to : NULL;
}

static int8_t *sp2_ring_put(int8_t **at, const int8_t *from, size_t n)
{
    int8_t *const to = *at;
    memcpy(to, from, n);
    memset(to + n, 0, SP2_BURST_PAD);
    *at += (n + SP2_BURST_PAD + 15u) & ~(size_t)15u;
    return to;
}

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
    const size_t need1 = (n_raw + SP2_BURST_PAD + 15u) & ~(size_t)15u, need4 = raw_iq8x4 ? n_raw * 8u + SP2_BURST_PAD : 0u;
    const int two = !raw_iq8x4 && ant2 != 0xFFu && i2 && q2;
    const size_t need = need1 * (two ? 4u : 2u) + ((need4 + 15u) & ~(size_t)15u);
    int8_t *at = sp2_ring_place(s, need);
#ifdef __ANDROID__
    if (!at) {
        /* Non-blocking drop-if-full so squelch stays real-time on hardware. */
        __atomic_fetch_add(&s->b_drops, 1u, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&s->b_mu);
        return;
    }
#else
    /* Offline host replay waits for a worker slot so ASan runs stay lossless. */
    while (!at && !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        pthread_cond_wait(&s->b_space_cv, &s->b_mu);
        at = sp2_ring_place(s, need);
    }
    if (!at || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s->b_mu);
        return;
    }
#endif
    sp2_burst_slot_t *slot = &s->burst_q[s->b_tail];
    slot->ring_end = (size_t)(at - s->ring) + need;
    slot->i_raw = sp2_ring_put(&at, i1, n_raw);
    slot->q_raw = sp2_ring_put(&at, q1, n_raw);
    slot->i_raw2 = two ? sp2_ring_put(&at, i2, n_raw) : NULL;
    slot->q_raw2 = two ? sp2_ring_put(&at, q2, n_raw) : NULL;
    slot->raw_iq8x4 = raw_iq8x4 ? sp2_ring_put(&at, raw_iq8x4, n_raw * 8u) : NULL;
    slot->ant_used2 = raw_iq8x4 || two ? ant2 : 0xFFu;
    slot->n_raw = n_raw;
    slot->ant_used = ant1;
    slot->seq = s->b_next_seq++;
    slot->enq_ns = sp2_now_ns();
    slot->busy = 1;
    s->b_tail = (s->b_tail + 1u) % SP2_BURST_SLOTS;
    s->b_count++;
    s->b_used++;
    if ((uint32_t)s->b_count > s->q_max_win) s->q_max_win = (uint32_t)s->b_count;
    pthread_cond_signal(&s->b_cv);
    pthread_mutex_unlock(&s->b_mu);
}

static void sp2_on_burst(const int8_t *i_raw, const int8_t *q_raw,
                         size_t n_raw, uint8_t ant_used, void *user)
{
    sp2_ctx_t *s = (sp2_ctx_t *)user;
#ifdef __ANDROID__
    /* The squelch counts the one antenna as the first. All four combined have no number: they stay the first. */
    if (s->one_ant >= 0 && !__atomic_load_n(&s->four, __ATOMIC_RELAXED)) ant_used = (uint8_t)s->one_ant;
#endif
    sp2_on_burst_common(s, i_raw, q_raw, NULL, NULL, NULL, n_raw, ant_used, 0xFFu);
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
    sp2_frames_t *f = &cb->frames;
    if (!psdu || len == 0u) return;
    if (len > SP2_OUT_MAX_BYTES || f->count == SP2_BURST_FRAMES || len > SP2_BURST_BYTES - f->used) {
        if (__atomic_fetch_add(&cb->s->frame_drop, 1u, __ATOMIC_RELAXED) == 0u) {
            fprintf(stderr, "oipc_onboard: a burst had more frames than fit, the rest is lost (frame_drop counts them)\n");
        }
        return;
    }
    f->frame[f->count].len = len;
    f->frame[f->count].have_meta = meta != NULL;
    if (meta) f->frame[f->count].meta = *meta;
    memcpy(f->data + f->used, psdu, len);
    f->used += len;
    f->count++;
}

/* What is on the channel and cannot be received, counted apart */
static void sp2_refused_counts(const ofdm_stage_stats_t *st, uint64_t out[SP2_REFUSALS])
{
    out[0] = st->ht_wide;
    out[1] = st->ht_streams;
    out[2] = st->ht_aggregate;
}

/* Once per program and kind: which setting has to change. The frames may be a neighbour's, so no sender is named, and one kind
 * does not silence another. Noise passes the 8-bit check of the header now and then with any flags, so it takes several such
 * frames, and more of them than good ones. */
static void sp2_report_refused(sp2_ctx_t *s, const uint64_t add[SP2_REFUSALS])
{
    static const char *const why[SP2_REFUSALS] = {
        "in a 40 MHz channel, more than the goggles' radio can take in. If that is the air unit, set the channel width chosen in this mod there",
        "two streams at once (MCS 8 or higher), which this receiver cannot tell apart. If that is the air unit, set MCS 7 or lower there",
        "aggregates (A-MPDU), which wfb-ng does not send. It is probably another device: if the picture suffers, choose another channel",
    };
    uint64_t least = __atomic_load_n(&s->fcs_ok, __ATOMIC_RELAXED);
    if (least < 8u) least = 8u;
    for (int i = 0; i < SP2_REFUSALS; i++) {
        if (__atomic_add_fetch(&s->ht_refused[i], add[i], __ATOMIC_RELAXED) < least) continue;
        if (__atomic_exchange_n(&s->refused_said[i], 1, __ATOMIC_RELAXED)) continue;
        fprintf(stderr, "oipc_onboard: a station on this channel transmits %s\n", why[i]);
    }
}

/* Tiered CPU-load guard: shed H_dd & redundant 3rd fallback at depth 16, keep coherent
 * MRC active until depth 32 to eliminate mrc_skip spirals with ring_drop == 0. */
static int sp2_load_tier(size_t q_depth)
{
#ifdef __ANDROID__
    return (q_depth >= SP2_GUARD_TIER2_DEPTH) ? 2 : (q_depth >= SP2_GUARD_TIER1_DEPTH) ? 1 : 0;
#else
    /* Offline host replay has no real-time deadline: keep all retries for full quality. */
    (void)q_depth;
    return 0;
#endif
}

/* Asked by the decoder between the frames of one burst: the queue may have grown since the burst was taken from it. */
static int sp2_load_tier_now(void *user)
{
    sp2_ctx_t *s = ((sp2_worker_cb_t *)user)->s;
    pthread_mutex_lock(&s->b_mu);
    const size_t q_depth = s->b_count;
    pthread_mutex_unlock(&s->b_mu);
    return sp2_load_tier(q_depth);
}

static void *sp2_worker_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
#ifdef __ANDROID__
    /* DJI's services take whole cores for a moment, and a burst that waits meanwhile is lost. Raven measured it on these
     * goggles: 162 dropped fields in 30 s at nice 0, 83 at nice -10 and none with real-time priority 1. The USB reader stays
     * above, so that a burst that takes long to decode cannot stop the samples. */
    const struct sched_param sp = { .sched_priority = 1 };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) {
        const int nice_ok = setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10) == 0;
        if (!__atomic_exchange_n(&s->no_rt_said, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "oipc_onboard: no real-time priority for decoding%s\n", nice_ok ? ", nice -10 instead" : " and none above the others");
    }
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
    cfg.load_tier = sp2_load_tier_now;
    cfg.sample_rate = s->bw_mhz * (OFDM_SAMPLE_RATE_IN / 10u);
    cfg.user = &cb;
    cfg.ant_shared = s->ant_shared;
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    if (!rx) {
        sp2_fatal(s, ENOMEM, "sparrow2_sdr: out of memory in OFDM worker");
        return NULL;
    }

    uint64_t prev_fcs_ok = 0, prev_fcs_bad = 0, prev_htsig_ok = 0;
    uint64_t refused[SP2_REFUSALS] = {0};
    uint64_t prev_hdd = 0, prev_hdd_skip = 0, prev_attempts = 0, prev_mrc_retry = 0, prev_mrc_ok = 0, prev_mrc_skip = 0;
    uint64_t prev_ant_r = 0, prev_ant_ok = 0;
    for (;;) {
        pthread_mutex_lock(&s->b_mu);
        while (s->b_count == 0 && !__atomic_load_n(&s->squelch_done, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&s->b_cv, &s->b_mu);
        }
        /* A stop leaves the bursts that still wait: nobody reads them any more, and sparrow2_close waits for this thread. */
        if (s->b_count == 0 || __atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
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

        ofdm_rx_set_retry_tier(rx, sp2_load_tier(q_depth));

        cb.frames.count = cb.frames.used = 0;
        /* Capture/enqueue time, NOT worker completion time: concurrent workers finish out
         * of order, and completion timestamps went backwards on the wire-ordered queue,
         * making falcon_core restart streams several times per second. */
        {
            uint64_t enq_us = local_enq_ns / 1000ULL;
            cb.ts_ms = (uint32_t)((enq_us >= s->t0_us) ? ((enq_us - s->t0_us) / 1000ULL) : 0ULL);
        }
        /* Decode directly from the owned queue slot (zero worker-side copy of up to 213 KB). */
        if (slot->raw_iq8x4) {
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
            __atomic_store_n(&s->cfo_hz, (int)ofdm_rx_cfo_hz(rx), __ATOMIC_RELAXED);
            __atomic_store_n(&s->last_rx_ok_us, sp2_now_us(), __ATOMIC_RELEASE);
        }
        uint64_t now[SP2_REFUSALS], add[SP2_REFUSALS], any = 0;
        sp2_refused_counts(cur, now);
        for (int i = 0; i < SP2_REFUSALS; i++) {
            any |= add[i] = now[i] - refused[i];
            refused[i] = now[i];
        }
        if (any) sp2_report_refused(s, add);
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
        sp2_seq_complete(s, local_seq, local_enq_ns, &cb.frames, cb.ts_ms);
    }

    const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
    pthread_mutex_lock(&s->o_mu);
    s->rx_fcs_ok += st->fcs_ok;
    s->workers_done++;
    if (s->workers_done >= SP2_WORKERS) {
        /* Drain any remaining reorder entries on clean shutdown. */
        for (size_t i = 0; i < SP2_REORDER_SLOTS; i++) {
            sp2_reorder_slot_t *rs = &s->reorder[(s->o_next_seq + i) % SP2_REORDER_SLOTS];
            sp2_emit_locked(s, rs);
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
#ifdef __ANDROID__
    /* The radio scales the four antennas' sum to fill the 8 bits: a large sample there is no receiver that clips. */
    if (__atomic_load_n(&s->four, __ATOMIC_RELAXED)) return;
#endif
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
#define SP2_RADIO_FRAME_MAX 32768u
#define SP2_HOOK_MAGIC      0x494a444fu
#define SP2_IQP_MAGIC       0x31505149u
#define SP2_IQP_STATS_MAGIC 0x53505149u
#define SP2_IQP_FMT_IQ8X4   4u
#define SP2_IQP_FMT_IQ88    12u
#define SP2_IQP_FMT_MASK    0x0fu
#define SP2_IQP_F_IQ88      0x0001u      /* with OFDM30: 8 bits instead of 4 */
#define SP2_IQP_F_CONTINUE  0x0002u
#define SP2_IQP_F_KEEP      0x0004u
#define SP2_IQP_F_CACHED    0x0008u
#define SP2_IQP_F_HOLD      0x0020u
#define SP2_IQP_F_FOUR      0x0080u
#define SP2_IQP_F_BW(c)     (((uint32_t)(c) & 15u) << 8)
#define SP2_IQP_F_OFDM30    0x00200000u  /* one antenna's 30.72 MS/s as they are */
#define SP2_IQP_F_WIDE_RF   0x10000000u  /* filters of +/-16.5 MHz instead of about +/-9.5 MHz */
#define SP2_IQP_F_NCO_500K  0x20000000u
#define SP2_IQP_SHIFT_MAX   8u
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

#define SP2_IQP_STATS_MAX   256u

/*
 * What the radio is asked for. The requests and frames are those of OpenOFDM's iq_pack.h and view/radio.c.
 *
 * 20 MHz: 31744-byte frames of 15864 samples, 0.516 ms each and 61.4 MB/s, 48 to a request. The transfers stay 32 KiB,
 * one packet more than the frame, so that the empty packet after a frame ends the frame's own transfer.
 */
struct sp2_stream {
    uint32_t fmt, bytes_per_sample, frame_samples, chunk_frames, flags;
    uint8_t iq_fmt;             /* for the squelch */
};

static const struct sp2_stream SP2_STREAM_10 = {
    SP2_IQP_FMT_IQ8X4, 8u, (SP2_RADIO_FRAME_MAX - 1024u - (unsigned)sizeof(struct sp2_iqp_hdr)) / 8u, 64u,
    SP2_IQP_F_CACHED | SP2_IQP_F_HOLD | SP2_IQP_F_FOUR | SP2_IQP_F_BW(4u), FIQ1_FMT_IQ8X4
};
static const struct sp2_stream SP2_STREAM_20 = {
    SP2_IQP_FMT_IQ88, 2u, (SP2_RADIO_FRAME_MAX - 1024u - (unsigned)sizeof(struct sp2_iqp_hdr)) / 2u, 48u,
    SP2_IQP_F_CACHED | SP2_IQP_F_HOLD | SP2_IQP_F_BW(5u) | SP2_IQP_F_OFDM30 | SP2_IQP_F_WIDE_RF | SP2_IQP_F_IQ88,
    FIQ1_FMT_IQ8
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
    int left = ms;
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
        const int step = left < 500 ? left : 500;       /* a stop does not wait for all of it */
        const int pr = poll(&p, 1, step);
        if (pr < 0 || (p.revents & ~POLLOUT)) return NULL;
        if (pr > 0) left = ms;
        else if ((left -= step) <= 0) return NULL;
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

/* The radio answers the first request of a stream only once its receivers run: with its program's own waits after up to
 * 0.9 s. Everything after that comes at once. */
#define SP2_FIRST_ANSWER_MS   2000
#define SP2_ANSWER_MS         1000

static int sp2_read_exact(sp2_usb_t *u, void *dst, unsigned n, int ms, const volatile int *stop)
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
        struct usbdevfs_urb *urb = sp2_reap(u, ms, stop);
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
static void sp2_sample_raw_adc(sp2_ctx_t *s, const uint8_t *iq, uint32_t n_samps)
{
    const int8_t *samples = (const int8_t *)iq;
    const size_t stride = s->stream->bytes_per_sample;
    const uint32_t sn = (n_samps > 256u) ? 256u : n_samps;
    if (sn == 0u) return;

    int start_a = 0, end_a = 4;
    if (s->one_ant >= 0) {
        end_a = 1;
    } else if (s->forced_ant >= 0) {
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
            int32_t iv = samples[(size_t)i * stride + off];
            int32_t qv = samples[(size_t)i * stride + off + 1u];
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
    if (f_peak >= SP2_CLIP_PEAK) {
        __atomic_store_n(&s->last_clip_us, sp2_now_us(), __ATOMIC_RELEASE);
    }
}

/* A frame's 8 bits are bits [shift+7 : shift] of the radio's samples, which are 12 bits: v stands for
 * (2v+1) << (shift-1). This mod's program always sends the top 8, on the scale of the four-antenna stream, so that the
 * squelch, the burst levels and the gain control mean the same at both widths. OpenOFDM's program for the same stream
 * picks the shift per frame, and the level would jump inside a packet: bring such frames to the one scale. */
static void sp2_level_frame(int8_t *iq, uint32_t n_samps, uint32_t shift)
{
    if (shift == OIPC_HOOK_SHIFT) return;
    for (uint32_t i = 0; i < n_samps * 2u; i++) {
        const int v = iq[i] * (1 << shift) >> OIPC_HOOK_SHIFT;
        iq[i] = (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v);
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

static int64_t sp2_uptime_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void sp2_fed(sp2_ctx_t *s) { __atomic_fetch_add(&s->feed_steps, 1u, __ATOMIC_RELAXED); }

#define SP2_AIRCRAFT_UNKNOWN_MS 30000   /* DJI's UI may restart; with the radio ours no aircraft can link meanwhile */

static void *sp2_watchdog_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
    unsigned ticks = 0;
    int hushed = 0;
    uint32_t steps = 0;
    int64_t known_ms = sp2_uptime_ms();
    uint64_t clip_told_us = 0;
    while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        struct timespec req = { .tv_sec = 0, .tv_nsec = 500000000L };
        nanosleep(&req, NULL);
        if (__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) break;
        const int64_t now_ms = sp2_uptime_ms();

        const oipc_aircraft air = oipc_aircraft_state(s->analog_dir, s->run_root);
        if (air == OIPC_AIRCRAFT_NONE) known_ms = now_ms;
        if (air == OIPC_AIRCRAFT_ARMED || now_ms - known_ms > SP2_AIRCRAFT_UNKNOWN_MS) {
            sp2_fatal(s, ECANCELED, air == OIPC_AIRCRAFT_ARMED
                      ? "O4 aircraft armed -- stopped SDR & restoring O4"
                      : "cannot tell any more whether an O4 aircraft is armed -- stopped SDR & restoring O4");
            break;
        }
        const uint32_t now_steps = __atomic_load_n(&s->feed_steps, __ATOMIC_RELAXED);
        if (now_steps != steps) {
            steps = now_steps;
            if (oipc_radio_alive(&s->radio) != 0) {
                sp2_fatal(s, EIO, "the radio's guardian is gone -- stopped SDR");
                break;
            }
        }
        const uint64_t clip_us = __atomic_load_n(&s->last_clip_us, __ATOMIC_ACQUIRE);
        if (s->bw_mhz == 20 && !__atomic_load_n(&s->agc_en, __ATOMIC_RELAXED) && clip_us != 0 &&
            (clip_told_us == 0 || clip_us > clip_told_us + SP2_CLIP_TELL_US)) {
            clip_told_us = clip_us;
            fprintf(stderr, "oipc_onboard: the signal clips at a gain of %d dB, set FALCON_GAIN_DB lower\n", s->gain_db);
        }
        if (!hushed && oipc_gfsk_may_stop(now_ms)) {
            hushed = 1;
            (void)iqcap_gfsk_quiet();
        }
        if ((++ticks % 10u) == 0u) {
            char msg[160];
            const oipc_heat heat = oipc_heat_step(&s->heat, now_ms);
            __atomic_store_n(&s->thermal_c, s->heat.c, __ATOMIC_RELEASE);
            if (heat == OIPC_HEAT_HOT) {
                snprintf(msg, sizeof(msg), "Thermal protection: SoC %d C >= %d C -- stopped SDR & restoring O4",
                         s->heat.c, IQCAP_THERMAL_CUTOFF_C);
                sp2_fatal(s, ECANCELED, msg);
                break;
            }
            if (heat == OIPC_HEAT_UNKNOWN) {
                sp2_fatal(s, ECANCELED, "SoC temperature is not measured any more -- stopped SDR & restoring O4");
                break;
            }
            if (heat == OIPC_HEAT_WARM) {
                snprintf(msg, sizeof(msg), "ch %d %d MHz | %d dB | WARN SoC %d C",
                         s->channel, s->bw_mhz, s->gain_db, s->heat.c);
                sp2_set_status(s, msg);
            }
        }
    }
    return NULL;
}

#define SP2_NO_FOUR (-2)

/* 0, -1 when the stream failed, SP2_NO_FOUR when the radio's program refuses to combine four antennas. */
static int sp2_stream_chunk(sp2_ctx_t *s, sp2_usb_t *u, const sp2_req_t *q, const sp2_req_t *next,
                            uint8_t *fbuf, ofdm_rx_t *sq_rx, uint32_t *frames_good)
{
    sp2_rsp_t r;
    const int wait_ms = (q->a[3] & SP2_IQP_F_CONTINUE) ? SP2_ANSWER_MS : SP2_FIRST_ANSWER_MS;
    if (sp2_read_exact(u, &r, (unsigned)sizeof(r), wait_ms, &s->stop) < 0 ||
        r.magic != SP2_HOOK_MAGIC || r.cmd != SP2_CMD_STREAM) {
        return -1;
    }
    uint32_t nf = SP2_STATUS_N(r.status);
    uint32_t fmt = SP2_STATUS_FMT(r.status);
    const struct sp2_stream *st_want = s->stream;
    const uint32_t bps = st_want->bytes_per_sample;
    /* Combined by the radio. The 10 MHz stream has the flag too, for all four side by side. */
    const int four = st_want->fmt == SP2_IQP_FMT_IQ88 && (q->a[3] & OIPC_HOOK_F_FOUR) != 0u;
    uint32_t fbytes = nf * bps + (uint32_t)sizeof(struct sp2_iqp_hdr);
    if (st_want->fmt == SP2_IQP_FMT_IQ88 && r.status == 0u && r.len == 0u) {
        if (four) return SP2_NO_FOUR;
        /* It does not depend on the moment: asking again gets the same answer. */
        sp2_fatal(s, EPROTO, q->a[3] & SP2_IQP_F_NCO_500K
                  ? "the radio's program refuses the stream, perhaps because of the 500 kHz shift (OIPC_ONBOARD_NCO) -- "
                    "restoring O4"
                  : "the radio's program refuses the stream -- restoring O4");
        return -1;
    }
    if (st_want->fmt == SP2_IQP_FMT_IQ88 && nf > 0u && fmt != SP2_IQP_FMT_IQ88) {
        char msg[128];
        snprintf(msg, sizeof(msg), "the radio's program does not send 8-bit samples at 30.72 MS/s (format %u)", fmt);
        sp2_fatal(s, EPROTO, msg);
        return -1;
    }
    if (fmt != st_want->fmt || fbytes > SP2_RADIO_FRAME_MAX) return -1;
    if (st_want->fmt == SP2_IQP_FMT_IQ88 && four != ((r.status & OIPC_HOOK_STATUS_FOUR) != 0u)) return -1;
    /* The statistics at the end are longer in the 20 MHz program and in the Analog mod since its version 0.7.0, and may grow:
     * the answer says how long it is. Only their beginning is used. */
    const uint32_t stats = r.len - q->a[0] * fbytes;
    if (stats < sizeof(struct sp2_iqp_stats) || stats > SP2_IQP_STATS_MAX) return -1;
    const uint32_t more_stats = stats - (uint32_t)sizeof(struct sp2_iqp_stats);
    if (next && sp2_ask(u, next) < 0) return -1;

    for (uint32_t i = 0; i < q->a[0]; i++) {
        if (sp2_read_exact(u, fbuf, fbytes, SP2_ANSWER_MS, &s->stop) < 0) return -1;
        struct sp2_iqp_hdr fh;
        memcpy(&fh, fbuf, sizeof(fh));
        if (fh.magic != SP2_IQP_MAGIC || (fh.fmt & SP2_IQP_FMT_MASK) != st_want->fmt ||
            (uint32_t)fh.n * bps + (uint32_t)sizeof(fh) > fbytes) {
            return -1;
        }
        uint8_t *iq = fbuf + sizeof(fh);
        if (st_want->fmt == SP2_IQP_FMT_IQ88) {
            if (fh.shift > SP2_IQP_SHIFT_MAX) return -1;
            sp2_level_frame((int8_t *)iq, fh.n, fh.shift);
            /* The peak before packing: with a small shift the samples saturate below full scale. With four antennas it is
             * the highest of them, on the same scale, and the only thing that tells the receiver's level. */
            const uint32_t peak = (uint32_t)fh.peak >> OIPC_HOOK_SHIFT;
            if (peak > s->agc_raw_peak) s->agc_raw_peak = peak;
            if (peak >= SP2_CLIP_PEAK) __atomic_store_n(&s->last_clip_us, sp2_now_us(), __ATOMIC_RELEASE);
        }
        /* Unconditional raw-ADC peak/saturation sensing every 4th USB frame (never burst-gated). */
        if (((s->raw_frame_ctr++) & 3u) == 0u && fh.n >= 64u && !four) {
            sp2_sample_raw_adc(s, iq, fh.n);
        }
        /* Zero-copy inline NEON SDOT squelch; four antennas: with per-burst non-clipping selection. */
        sp2_squelch_feed(s, sq_rx, (const int8_t *)iq, fh.n, st_want->iq_fmt);
        (*frames_good)++;
        sp2_fed(s);
    }

    struct sp2_iqp_stats st;
    if (sp2_read_exact(u, &st, (unsigned)sizeof(st), SP2_ANSWER_MS, &s->stop) < 0 ||
        st.magic != SP2_IQP_STATS_MAGIC) {
        return -1;
    }
    __atomic_fetch_add(&s->usb_lost, st.lost, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->paused, st.pauses, __ATOMIC_RELAXED);
    return more_stats > 0u ? sp2_read_exact(u, fbuf, more_stats, SP2_ANSWER_MS, &s->stop) : 0;
}

static int sp2_send_gapless_gain(sp2_ctx_t *s, sp2_usb_t *u, int db)
{
    static uint8_t gmsg[256];
    size_t glen = iqcap_radio_build_gapless_gain_msg(gmsg, sizeof(gmsg), db);
    if (glen == 0 || u->out_busy) return -1;
    if (sp2_urb_submit(u->fd, &g_sp2_out_urb, u->ep_out, gmsg, (int)glen) < 0) return -1;
    u->out_busy = 1;
    sp2_rsp_t grsp;
    if (sp2_read_exact(u, &grsp, (unsigned)sizeof(grsp), SP2_ANSWER_MS, &s->stop) < 0 ||
        grsp.magic != SP2_HOOK_MAGIC || grsp.cmd != 8u || grsp.status != 19u || grsp.len != 0u) {
        return -1;
    }
    return 0;
}

/* The 20 MHz stream needs this mod's own program in the radio. A program that was there before answers PING too, and a
 * wrong one would take the request for something else: ask before anything is written or tuned. */
static int sp2_check_program(const sp2_ctx_t *s, const sp2_usb_t *u, char *err, size_t errlen)
{
    uint32_t proto = 0, words[16];
    if (s->stream->fmt != SP2_IQP_FMT_IQ88) return 0;
    const int n = iqcap_radio_ping(u->fd, u->ep_in, u->ep_out, &proto, words, 16u);
    if (n < 0) {
        snprintf(err, errlen, "the program in the radio does not answer -- restoring O4");
        return -1;
    }
    if (proto != OIPC_HOOK_PROTO) {
        snprintf(err, errlen, "the program in the radio answers 0x%08x, not 0x%08x: it is not " IQCAP_OWN_HOOK_NAME
                 " -- restoring O4", proto, OIPC_HOOK_PROTO);
        return -1;
    }
    char line[16u * 9u + 1u] = "";
    for (int i = 0; i < n; i++) snprintf(line + 9 * i, sizeof(line) - 9u * (unsigned)i, " %08x", words[i]);
    fprintf(stderr, "oipc_onboard: the radio's program says:%s\n", line);
    return iqcap_radio_check_image(u->fd, u->ep_in, u->ep_out, s->hook_path, err, errlen);
}

static void sp2_one_antenna(sp2_ctx_t *s, const char *why)
{
    __atomic_store_n(&s->four, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s->active_ant, s->one_ant, __ATOMIC_RELAXED);
    __atomic_store_n(&s->agc_en, s->agc_asked, __ATOMIC_RELAXED);
    fprintf(stderr, "oipc_onboard: no four antennas (%s): one antenna (%d) instead\n", why, s->one_ant);
}

static void sp2_agc_begin(sp2_ctx_t *s, sp2_agc_t *agc, int gain_db)
{
    sp2_agc_init(agc, s->agc_en, gain_db);
    s->agc_rms_sum = 0.0;
    s->agc_rms_cnt = 0u;
    s->agc_peak = 0u;
    s->agc_bursts_win = 0u;
    s->agc_raw_peak = 0u;
    s->agc_raw_sat = 0u;
    s->agc_raw_cnt = 0u;
}

static void *sp2_usb_feeder_thread(void *arg)
{
    sp2_ctx_t *s = (sp2_ctx_t *)arg;
    struct sched_param sp = { .sched_priority = 10 };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
        fprintf(stderr, "oipc_onboard: no real-time priority for the USB reader: samples may be lost\n");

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

    char err[160] = "";
    if (sp2_check_program(s, u, err, sizeof(err)) < 0 ||
        iqcap_radio_park_and_tune(u->fd, u->ep_in, u->ep_out, s->freq_mhz, s->gain_db, &s->stop_sig,
                                  err, sizeof(err)) < 0) {
        close(u->fd);
        free(u->buf);
        ofdm_rx_destroy(sq_rx);
        free(fbuf);
        free(u);
        sp2_fatal(s, EIO, err);
        goto out;
    }

    /* Fixed manual gain ONLY: IQP_F_FAST_GAIN OFF and IQP_F_CP_OFFLOAD OFF. */
    int tries = 0, four_fails = 0;
    sp2_agc_t agc;
    sp2_agc_begin(s, &agc, s->gain_db);
    int cur_gain = agc.gain_db;
    __atomic_store_n(&s->live_gain_db, cur_gain, __ATOMIC_RELAXED);
    s->raw_frame_ctr = 0u;
    if (s->forced_ant >= 0) {
        ofdm_rx_set_ant(sq_rx, s->forced_ant);
        __atomic_store_n(&s->active_ant, s->forced_ant, __ATOMIC_RELAXED);
    } else {
        ofdm_rx_set_ant(sq_rx, OFDM_ANT_AUTO);
    }

    while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        sp2_fed(s);
        u->head = u->pos = u->len = 0;
        u->have = u->queued = u->out_busy = 0;
        uint32_t frames_good = 0;
        int ok = 1, got = 0;
        const int four = __atomic_load_n(&s->four, __ATOMIC_RELAXED);
        const uint32_t flags = s->stream_flags | SP2_IQP_F_KEEP | (four ? OIPC_HOOK_F_FOUR : 0u);
        const uint32_t ant_mask = four || s->one_ant < 0 ? OIPC_HOOK_ANT_ALL : 1u << s->one_ant;

        for (unsigned i = 0; i < SP2_URBS; i++) {
            if (sp2_submit_in(u, i) < 0) { ok = 0; break; }
        }
        sp2_req_t first = { SP2_HOOK_MAGIC, SP2_CMD_STREAM, { s->stream->chunk_frames, ant_mask,
                                                             s->stream->frame_samples, flags } };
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
                if ((got = sp2_stream_chunk(s, u, &q, &more, fbuf, sq_rx, &frames_good)) < 0) {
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
        if (frames_good >= SP2_FOUR_STEADY) four_fails = 0;
        if (four && (got == SP2_NO_FOUR || ++four_fails >= SP2_FOUR_FAILS)) {
            /* One antenna needs no second core. It starts with all its tries. */
            const char *why = "their stream keeps failing";
            if (got == SP2_NO_FOUR) why = four_fails ? "the radio's second core fell silent" : "the radio's program refuses them";
            sp2_one_antenna(s, why);
            sp2_agc_begin(s, &agc, cur_gain);
            tries = -1;
        }
        if (++tries > 3) {
            sp2_fatal(s, EIO, "sparrow2_sdr: USB stream failed 3 times -- restoring O4");
            break;
        }
        __atomic_fetch_add(&s->usb_restarts, 1u, __ATOMIC_RELAXED);
        usleep(300000);
        uint8_t junk[16384];
        struct usbdevfs_bulktransfer b = { .ep = (unsigned)u->ep_in, .len = sizeof(junk), .timeout = 50, .data = junk };
        while (ioctl(u->fd, USBDEVFS_BULK, &b) > 0) { }
    }

    if (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
        sp2_squelch_flush(s, sq_rx, s->stream->iq_fmt);
    }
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
    free(s->ring);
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
    /* Before the other threads: there are 3 s in all, and the radio's reset also ends a USB read that hangs. */
    oipc_radio_end(&s->radio);
#endif
    if (s->th_feeder_started) pthread_join(s->th_feeder, NULL);
    __atomic_store_n(&s->feeder_done, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&s->squelch_done, 1, __ATOMIC_RELEASE);
    sp2_signal_all(s);
    if (s->th_workers_started) {
        for (int i = 0; i < s->th_workers_started; i++) pthread_join(s->th_workers[i], NULL);
    }

#ifndef __ANDROID__
    if (s->fiq_fp) {
        fclose(s->fiq_fp);
        s->fiq_fp = NULL;
    }
#endif

    sp2_free_ctx(s);
    t->priv = NULL;
}

#ifdef __ANDROID__
static const oipc_radio_ops SP2_RADIO_OPS = { iqcap_radio_put_back, iqcap_radio_is_back, iqcap_radio_resume, NULL, 0, 0 };

static void sp2_env_path(char *out, size_t cap, const char *name, const char *fallback)
{
    const char *v = getenv(name);
    snprintf(out, cap, "%s", v && *v ? v : fallback);
}

/* No O4 aircraft may be armed, and the goggles have to be cooler than where the watchdog stops: a radio that was just
 * stopped for its heat must not start again a degree below that. */
static int sp2_may_start(const sp2_ctx_t *s, char *err, size_t errlen)
{
    const oipc_aircraft air = oipc_aircraft_state(s->analog_dir, s->run_root);
    if (air != OIPC_AIRCRAFT_NONE) {
        snprintf(err, errlen, "%s", air == OIPC_AIRCRAFT_ARMED ? "an O4 aircraft is armed"
                 : "cannot tell whether an O4 aircraft is armed: the Analog FPV mod must be installed");
        return -1;
    }
    int milli[OIPC_SOC_SENSORS];
    const int sensors = oipc_soc_read(OIPC_SOC_MONITOR, milli);
    for (int i = 0; i < sensors; i++) {
        if (milli[i] / 1000 >= IQCAP_THERMAL_WARN_C) {
            snprintf(err, errlen, "the goggles are too warm to start (%d C, not below %d)", milli[i] / 1000, IQCAP_THERMAL_WARN_C);
            return -1;
        }
    }
    if (sensors == 0) snprintf(err, errlen, "the processor's temperature cannot be read");
    return sensors > 0 ? 0 : -1;
}

/* iqcap_may_cb */
static int sp2_may_load(void *ctx, int reset_next, char *err, size_t errlen)
{
    sp2_ctx_t *s = (sp2_ctx_t *)ctx;
    if (oipc_radio_guarded(&s->radio) != 0) {
        snprintf(err, errlen, "the radio's guardian is gone");
        return -1;
    }
    if (reset_next) return sp2_may_start(s, err, errlen);
    const oipc_heat heat = oipc_heat_step(&s->heat, sp2_uptime_ms());
    if (heat != OIPC_HEAT_HOT && heat != OIPC_HEAT_UNKNOWN) return 0;
    snprintf(err, errlen, heat == OIPC_HEAT_HOT ? "the goggles got too hot (%d C)" : "the processor's temperature is not measured any more, last %d C",
             s->heat.c);
    return -1;
}

/* Every reason not to touch the radio, then the guardian, then the load. After a failure oipc_radio_end() does what is
 * left to do. */
static int sp2_take_radio(sp2_ctx_t *s, const volatile sig_atomic_t *stop, char *err, size_t errlen)
{
    char run_dir[320], own[300];
    int analog_fd = -1;
    oipc_radio_init(&s->radio);
    sp2_env_path(s->analog_dir, sizeof(s->analog_dir), "FALCON_ANALOG_DIR", IQCAP_ANALOG_DEFAULT_DIR);
    sp2_env_path(s->run_root, sizeof(s->run_root), "TG_RUN_ROOT", "/data/tinkerglass/run");
    snprintf(own, sizeof(own), "%s/openipc", s->run_root);
    sp2_env_path(run_dir, sizeof(run_dir), "TG_RUN_DIR", own);
    if (s->stream->fmt == SP2_IQP_FMT_IQ88) {
        char exe[512];
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
        exe[n > 0 ? n : 0] = '\0';
        if (iqcap_resolve_own_hook_path(exe, s->hook_path, sizeof(s->hook_path)) != 0) {
            snprintf(err, errlen, "the radio program for 20 MHz is missing: %.200s", s->hook_path);
            errno = ENOENT;
            return -1;
        }
    } else {
        sp2_resolve_hook_path(s->hook_path, sizeof(s->hook_path));
    }

    errno = 0;
    if (oipc_radio_claim(&s->radio, run_dir, s->run_root, OIPC_RADIO_CLAIM_MS, stop, err, errlen) != 0) return -1;
    if (iqcap_check_live_preflight(s->analog_dir, s->hook_path, &analog_fd, err, errlen) != 0) return -1;
    s->radio.analog_fd = analog_fd;
    if (sp2_may_start(s, err, errlen) != 0) return -1;
    if (oipc_radio_begin(&s->radio, s->analog_dir, analog_fd, &SP2_RADIO_OPS, err, errlen) != 0) return -1;
    iqcap_second_t second = { .path = "" };
    if (s->four) {
        const char *slash = strrchr(s->hook_path, '/');
        snprintf(second.path, sizeof(second.path), "%.*s" IQCAP_OWN_SECOND_NAME,
                 slash ? (int)(slash + 1 - s->hook_path) : 0, s->hook_path);
    }
    oipc_heat_init(&s->heat, OIPC_SOC_MONITOR, IQCAP_THERMAL_WARN_C, IQCAP_THERMAL_CUTOFF_C, sp2_uptime_ms());
    int loaded = iqcap_radio_load_unmodified(s->hook_path, s->four ? &second : NULL, sp2_may_load, s, stop, err, errlen);
    if (loaded == IQCAP_UNTOUCHED) oipc_radio_untouched(&s->radio);
    if (loaded == IQCAP_LOAD_AGAIN) loaded = iqcap_radio_load_unmodified(s->hook_path, NULL, sp2_may_load, s, stop, err, errlen);
    if (loaded != 0) return -1;
    if (s->four && !second.loaded) sp2_one_antenna(s, second.why);
    oipc_heat_init(&s->heat, OIPC_SOC_MONITOR, IQCAP_THERMAL_WARN_C, IQCAP_THERMAL_CUTOFF_C, sp2_uptime_ms());
    return 0;
}
#endif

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

    int init_gain = bw_mhz == 20 ? SP2_DEFAULT_GAIN_20_DB : SP2_DEFAULT_GAIN_DB;
    if (opts && opts->gain_set) init_gain = iqcap_clamp_gain_db(opts->gain_db);
    const char *env_gain = getenv("FALCON_GAIN_DB");
    if (env_gain && *env_gain) init_gain = iqcap_clamp_gain_db((int)strtol(env_gain, NULL, 10));

    /* At 20 MHz the gain stays where it is set until it was seen to follow packets there: they last half as long, and
     * a change of gain can stop the radio at this rate (OpenOFDM saw it with four antennas). */
    int init_agc = bw_mhz != 20;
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
    s->agc_en = s->agc_asked = init_agc;
    s->forced_ant = init_ant;
#ifdef __ANDROID__
    s->stream = bw_mhz == 20 ? &SP2_STREAM_20 : &SP2_STREAM_10;
    s->stream_flags = s->stream->flags;
    s->one_ant = -1;
    if (bw_mhz == 20) {
        /* The tuner's steps lie 500 kHz above the channels, and the radio can move the samples back. Off by default: the
         * decoder follows that much offset, whether it is there or not, and it takes the tuner's own leak away only
         * while that is at 0 Hz. */
        const char *env_nco = getenv("OIPC_ONBOARD_NCO");
        const int nco = env_nco && *env_nco && strtol(env_nco, NULL, 10) != 0;
        if (nco) s->stream_flags |= SP2_IQP_F_NCO_500K;
        s->one_ant = s->forced_ant >= 0 ? s->forced_ant : SP2_ONE_ANT_DEFAULT;
        s->forced_ant = s->one_ant;
        s->four = !opts || opts->antennas != 1;
        /* The gain control goes by the size of the samples, which says nothing with four antennas. */
        if (s->four) s->agc_en = 0;
        char which[16] = "s 0 to 3";
        if (!s->four) snprintf(which, sizeof(which), " %d", s->one_ant);
        fprintf(stderr, "oipc_onboard: 20 MHz, antenna%s, 500 kHz shift %s, gain %d dB %s\n", which,
                nco ? "on" : "off", init_gain, s->agc_en ? "automatic" : "fixed");
    }
#endif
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
    s->ring = (int8_t *)malloc(SP2_RING_BYTES);
    s->out_q = (sp2_out_slot_t *)malloc(SP2_OUT_SLOTS * sizeof(*s->out_q));
    s->ant_shared = ofdm_ant_shared_create();
    if (!s->burst_q || !s->ring || !s->out_q || !s->ant_shared) {
        sp2_free_ctx(s);
        errno = ENOMEM;
        return -1;
    }

#ifdef __ANDROID__
    char err[256] = "";
    if (sp2_take_radio(s, opts ? opts->stop : NULL, err, sizeof(err)) != 0) {
        int e = errno ? errno : EIO;
        snprintf(t->status, sizeof(t->status), "sparrow2_sdr: %s", err);
        t->refused = s->radio.guardian <= 0;    /* it is there before DJI's service is stopped */
        oipc_radio_end(&s->radio);
        sp2_free_ctx(s);
        errno = e;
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

    char which[16];
    snprintf(which, sizeof(which), "%d", ant);
#ifdef __ANDROID__
    if (__atomic_load_n(&s->four, __ATOMIC_ACQUIRE)) snprintf(which, sizeof(which), "all");
#endif
    int n = snprintf(out, cap,
                     "sdr: ch=%d ant=%s gain=%d agc=%d bw=%u bursts=%llu fcs_ok=%llu fcs_bad=%llu "
                     "usb_lost=%llu ring_drop=%llu cpu_pct=%.1f q_max=%u p95_ms=%.1f hdd_pct=%.1f "
                     "hdd_skip=%llu mrc_retry=%llu mrc_ok=%llu mrc_skip=%llu reorder_to=%llu reorder_drop=%llu frame_drop=%llu clip=%d "
                     "usb_restarts=%llu paused=%llu cfo=%d",
                     s->channel, which, __atomic_load_n(&s->live_gain_db, __ATOMIC_RELAXED), s->agc_en,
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
                     (unsigned long long)__atomic_load_n(&s->frame_drop, __ATOMIC_RELAXED), clip_now,
                     (unsigned long long)__atomic_load_n(&s->usb_restarts, __ATOMIC_RELAXED),
                     (unsigned long long)__atomic_load_n(&s->paused, __ATOMIC_RELAXED), __atomic_load_n(&s->cfo_hz, __ATOMIC_RELAXED));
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
