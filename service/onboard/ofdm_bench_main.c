/*
 * ofdm_bench_main.c — Standalone ARMv8.2 NEON 10 MHz OFDM Benchmark CLI.
 *
 * Copied from Tinkerglass-Mod-Falcon (AGPL-3.0-or-later) and adapted for g3-openipc:
 * delivers 802.11 MPDUs via on_mpdu instead of falcon-link. Not linked into the
 * goggles service. Supports --phy auto|ht10|11a10, --ant 0..3|best, --threads 1|2,
 * --realtime, --max-speed.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _POSIX_C_SOURCE 200809L

#include "fiq1.h"
#include "ofdm_internal.h"
#include "ofdm_types.h"
#include "onboard_synth_payload.h"

#include <math.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t mpdu_delivered;
    uint64_t mpdu_bytes;
    uint64_t phy_ht10;
    uint64_t phy_11a10;
    uint64_t mcs[8];
    uint64_t rate_0e;
    uint64_t meta_missing;
    uint64_t payload_bad;
    uint8_t ant_mask;
    int32_t snr_min_x10;
    int32_t snr_max_x10;
    int have_snr;
} bench_sink_t;

static void on_mpdu(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    bench_sink_t *s = (bench_sink_t *)user;
    s->mpdu_delivered++;
    s->mpdu_bytes += len;
    if (!onboard_synth_payload_ok(psdu, len)) s->payload_bad++;
    if (!meta) {
        s->meta_missing++;
        return;
    }
    if (meta->phy == OFDM_DET_HT10) s->phy_ht10++;
    else if (meta->phy == OFDM_DET_11A10) s->phy_11a10++;
    if (meta->phy == OFDM_DET_11A10 && meta->mcs_or_rate == OFDM_LSIG_RATE_QPSK_34)
        s->rate_0e++;
    if (meta->phy == OFDM_DET_HT10 && meta->mcs_or_rate < 8u) s->mcs[meta->mcs_or_rate]++;
    if (meta->ant_used <= 3u) s->ant_mask |= (uint8_t)(1u << meta->ant_used);
    if (!s->have_snr) {
        s->snr_min_x10 = meta->snr_db_x10;
        s->snr_max_x10 = meta->snr_db_x10;
        s->have_snr = 1;
    } else {
        if (meta->snr_db_x10 < s->snr_min_x10) s->snr_min_x10 = meta->snr_db_x10;
        if (meta->snr_db_x10 > s->snr_max_x10) s->snr_max_x10 = meta->snr_db_x10;
    }
}

/* ---- Multi-thread burst dispatch queue (Stage A on main, Stages B+C+D+E on workers) ---- */
#define Q_SLOTS 32u
#define REORDER_SLOTS 48u

typedef struct {
    int8_t  i_raw[OFDM_MAX_BURST_RAW + 32];
    int8_t  q_raw[OFDM_MAX_BURST_RAW + 32];
    int8_t  i_raw2[OFDM_MAX_BURST_RAW + 32];
    int8_t  q_raw2[OFDM_MAX_BURST_RAW + 32];
    int8_t  raw_iq8x4[OFDM_MAX_BURST_RAW * 8u + 32u];
    uint8_t has_raw4;
    size_t  n_raw;
    uint8_t ant_used;
    uint8_t ant_used2;
    uint64_t seq;
} burst_slot_t;

typedef struct {
    int      ready;
    uint64_t seq;
    size_t   len;
    ofdm_pkt_meta_t meta;
    uint8_t  psdu[OFDM_MAX_PSDU_BYTES + 16];
} bench_reorder_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv_not_empty;
    pthread_cond_t  cv_not_full;
    burst_slot_t   *slots;
    size_t head, tail, count;
    int done;
    int use_div;
    int use_div4;
    ofdm_cfg_t worker_cfg;
    ofdm_stage_stats_t merged_stats;
    bench_sink_t *sink;
    pthread_mutex_t sink_mu;
    uint64_t next_seq;
    uint64_t out_next_seq;
    bench_reorder_t reorder[REORDER_SLOTS];
} mt_queue_t;

typedef struct {
    mt_queue_t *q;
    int got_mpdu;
    size_t len;
    ofdm_pkt_meta_t meta;
    uint8_t psdu[OFDM_MAX_PSDU_BYTES + 16];
} mt_worker_cb_t;

static void mt_reorder_flush_locked(mt_queue_t *q)
{
    for (;;) {
        bench_reorder_t *rs = &q->reorder[q->out_next_seq % REORDER_SLOTS];
        if (!rs->ready || rs->seq != q->out_next_seq) break;
        if (rs->len > 0) on_mpdu(rs->psdu, rs->len, &rs->meta, q->sink);
        rs->ready = 0;
        q->out_next_seq++;
    }
}

static void mt_seq_complete(mt_queue_t *q, uint64_t seq, const uint8_t *psdu,
                            size_t len, const ofdm_pkt_meta_t *meta)
{
    pthread_mutex_lock(&q->sink_mu);
    while (seq >= q->out_next_seq + REORDER_SLOTS) {
        bench_reorder_t *old = &q->reorder[q->out_next_seq % REORDER_SLOTS];
        if (old->ready && old->seq == q->out_next_seq && old->len > 0) {
            on_mpdu(old->psdu, old->len, &old->meta, q->sink);
        }
        old->ready = 0;
        q->out_next_seq++;
        mt_reorder_flush_locked(q);
    }
    if (seq < q->out_next_seq) {
        if (len > 0) on_mpdu(psdu, len, meta, q->sink);
        pthread_mutex_unlock(&q->sink_mu);
        return;
    }
    bench_reorder_t *rs = &q->reorder[seq % REORDER_SLOTS];
    if (rs->ready && rs->seq != seq && rs->len > 0) {
        on_mpdu(rs->psdu, rs->len, &rs->meta, q->sink);
    }
    rs->ready = 1;
    rs->seq = seq;
    rs->len = len;
    if (meta) rs->meta = *meta;
    if (len > 0) memcpy(rs->psdu, psdu, len);
    mt_reorder_flush_locked(q);
    pthread_mutex_unlock(&q->sink_mu);
}

static void mt_on_mpdu_capture(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    mt_worker_cb_t *cb = (mt_worker_cb_t *)user;
    if (len > sizeof(cb->psdu)) return;
    memcpy(cb->psdu, psdu, len);
    cb->len = len;
    if (meta) cb->meta = *meta;
    cb->got_mpdu = 1;
}

static void *mt_worker(void *arg)
{
    mt_queue_t *q = (mt_queue_t *)arg;
    mt_worker_cb_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.q = q;
    ofdm_cfg_t wcfg = q->worker_cfg;
    wcfg.on_mpdu = mt_on_mpdu_capture;
    wcfg.user = &cb;
    ofdm_rx_t *rx = ofdm_rx_create(&wcfg);
    if (!rx) return NULL;

    burst_slot_t *local = (burst_slot_t *)malloc(sizeof(*local));
    if (!local) {
        ofdm_rx_destroy(rx);
        return NULL;
    }

    for (;;) {
        pthread_mutex_lock(&q->mu);
        while (q->count == 0 && !q->done) {
            pthread_cond_wait(&q->cv_not_empty, &q->mu);
        }
        if (q->count == 0 && q->done) {
            pthread_mutex_unlock(&q->mu);
            break;
        }
        memcpy(local->i_raw, q->slots[q->head].i_raw, q->slots[q->head].n_raw);
        memcpy(local->q_raw, q->slots[q->head].q_raw, q->slots[q->head].n_raw);
        local->has_raw4 = q->slots[q->head].has_raw4;
        if (q->use_div4 && local->has_raw4) {
            memcpy(local->raw_iq8x4, q->slots[q->head].raw_iq8x4, q->slots[q->head].n_raw * 8u);
        } else if (q->use_div) {
            memcpy(local->i_raw2, q->slots[q->head].i_raw2, q->slots[q->head].n_raw);
            memcpy(local->q_raw2, q->slots[q->head].q_raw2, q->slots[q->head].n_raw);
        }
        local->n_raw = q->slots[q->head].n_raw;
        local->ant_used = q->slots[q->head].ant_used;
        local->ant_used2 = q->slots[q->head].ant_used2;
        local->seq = q->slots[q->head].seq;
        memset(local->i_raw + local->n_raw, 0, 32u);
        memset(local->q_raw + local->n_raw, 0, 32u);
        if (q->use_div && !q->use_div4) {
            memset(local->i_raw2 + local->n_raw, 0, 32u);
            memset(local->q_raw2 + local->n_raw, 0, 32u);
        }
        q->head = (q->head + 1u) % Q_SLOTS;
        q->count--;
        pthread_cond_signal(&q->cv_not_full);
        pthread_mutex_unlock(&q->mu);

        cb.got_mpdu = 0;
        cb.len = 0;
        if (q->use_div4 && local->has_raw4) {
            (void)ofdm_rx_decode_burst_div4(rx, local->i_raw, local->q_raw,
                                            local->raw_iq8x4,
                                            local->n_raw, local->ant_used, local->ant_used2);
        } else if (q->use_div) {
            (void)ofdm_rx_decode_burst_div(rx, local->i_raw, local->q_raw,
                                           local->i_raw2, local->q_raw2,
                                           local->n_raw, local->ant_used, local->ant_used2);
        } else {
            (void)ofdm_rx_decode_burst(rx, local->i_raw, local->q_raw, local->n_raw, local->ant_used);
        }
        mt_seq_complete(q, local->seq, cb.psdu, cb.got_mpdu ? cb.len : 0u, &cb.meta);
    }

    pthread_mutex_lock(&q->mu);
    ofdm_stats_merge(&q->merged_stats, ofdm_rx_stats(rx));
    pthread_mutex_unlock(&q->mu);

    free(local);
    ofdm_rx_destroy(rx);
    return NULL;
}

static void mt_enqueue_cb(const int8_t *i_raw, const int8_t *q_raw,
                          size_t n_raw, uint8_t ant_used, void *user)
{
    mt_queue_t *q = (mt_queue_t *)user;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    pthread_mutex_lock(&q->mu);
    while (q->count == Q_SLOTS) {
        pthread_cond_wait(&q->cv_not_full, &q->mu);
    }
    memcpy(q->slots[q->tail].i_raw, i_raw, n_raw);
    memcpy(q->slots[q->tail].q_raw, q_raw, n_raw);
    q->slots[q->tail].n_raw = n_raw;
    q->slots[q->tail].ant_used = ant_used;
    q->slots[q->tail].ant_used2 = ant_used;
    q->slots[q->tail].seq = q->next_seq++;
    q->tail = (q->tail + 1u) % Q_SLOTS;
    q->count++;
    pthread_cond_signal(&q->cv_not_empty);
    pthread_mutex_unlock(&q->mu);
}

static void mt_enqueue2_cb(const int8_t *i1, const int8_t *q1,
                           const int8_t *i2, const int8_t *q2,
                           size_t n_raw, uint8_t ant1, uint8_t ant2, void *user)
{
    mt_queue_t *q = (mt_queue_t *)user;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    pthread_mutex_lock(&q->mu);
    while (q->count == Q_SLOTS) {
        pthread_cond_wait(&q->cv_not_full, &q->mu);
    }
    memcpy(q->slots[q->tail].i_raw, i1, n_raw);
    memcpy(q->slots[q->tail].q_raw, q1, n_raw);
    memcpy(q->slots[q->tail].i_raw2, i2, n_raw);
    memcpy(q->slots[q->tail].q_raw2, q2, n_raw);
    q->slots[q->tail].has_raw4 = 0u;
    q->slots[q->tail].n_raw = n_raw;
    q->slots[q->tail].ant_used = ant1;
    q->slots[q->tail].ant_used2 = ant2;
    q->slots[q->tail].seq = q->next_seq++;
    q->tail = (q->tail + 1u) % Q_SLOTS;
    q->count++;
    pthread_cond_signal(&q->cv_not_empty);
    pthread_mutex_unlock(&q->mu);
}

static void mt_enqueue4_cb(const int8_t *i1, const int8_t *q1,
                           const int8_t *raw_iq8x4, size_t n_raw,
                           uint8_t ant1, uint8_t ant2, void *user)
{
    mt_queue_t *q = (mt_queue_t *)user;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    pthread_mutex_lock(&q->mu);
    while (q->count == Q_SLOTS) {
        pthread_cond_wait(&q->cv_not_full, &q->mu);
    }
    memcpy(q->slots[q->tail].i_raw, i1, n_raw);
    memcpy(q->slots[q->tail].q_raw, q1, n_raw);
    memcpy(q->slots[q->tail].raw_iq8x4, raw_iq8x4, n_raw * 8u);
    q->slots[q->tail].has_raw4 = 1u;
    q->slots[q->tail].n_raw = n_raw;
    q->slots[q->tail].ant_used = ant1;
    q->slots[q->tail].ant_used2 = ant2;
    q->slots[q->tail].seq = q->next_seq++;
    q->tail = (q->tail + 1u) % Q_SLOTS;
    q->count++;
    pthread_cond_signal(&q->cv_not_empty);
    pthread_mutex_unlock(&q->mu);
}

static uint64_t cpu_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s <input.iq> [--phy auto|ht10|11a10] [--ant 0|1|2|3|best|auto]\n"
            "          [--ant-pair P,S] [--threads 1|2|3|4] [--realtime | --max-speed] [--iters N]\n"
            "          [--add-noise-snr DB] [--noise-seed S]\n",
            prog);
}

static uint32_t bench_noise_next(uint32_t *st)
{
    uint32_t x = *st;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *st = x ? x : 0x9E3779B9u;
    return *st;
}

static double bench_noise_gauss(uint32_t *st)
{
    double u1 = ((double)(bench_noise_next(st) >> 8) + 0.5) / 16777216.0;
    double u2 = ((double)(bench_noise_next(st) >> 8) + 0.5) / 16777216.0;
    return sqrt(-2.0 * log(u1)) * cos(2.0 * 3.14159265358979323846 * u2);
}

int main(int argc, char **argv)
{
    alarm(600);

    if (argc < 2) {
        usage(argv[0]);
        return 2;
    }

    const char *path = NULL;
    ofdm_phy_mode_t phy_mode = OFDM_PHY_AUTO;
    int ant_sel = OFDM_ANT_BEST;
    int threads = 1;
    int realtime = 0;
    int iters = 1;
    int ant_pair_p = -1, ant_pair_s = -1;
    double add_noise_snr = 0.0;
    uint32_t noise_seed = 0x5EED1234u;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--phy") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "auto") == 0) phy_mode = OFDM_PHY_AUTO;
            else if (strcmp(v, "ht10") == 0) phy_mode = OFDM_PHY_HT10;
            else if (strcmp(v, "11a10") == 0) phy_mode = OFDM_PHY_11A10;
            else { usage(argv[0]); return 2; }
        } else if (strcmp(argv[i], "--ant") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (strcmp(v, "best") == 0) ant_sel = OFDM_ANT_BEST;
            else if (strcmp(v, "auto") == 0) ant_sel = OFDM_ANT_AUTO;
            else {
                int a = atoi(v);
                if (a < 0 || a > 3) { usage(argv[0]); return 2; }
                ant_sel = a;
            }
        } else if (strcmp(argv[i], "--ant-pair") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            if (sscanf(v, "%d,%d", &ant_pair_p, &ant_pair_s) != 2 ||
                ant_pair_p < 0 || ant_pair_p > 3 ||
                ant_pair_s < 0 || ant_pair_s > 3 ||
                ant_pair_p == ant_pair_s) {
                usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            threads = atoi(argv[++i]);
            if (threads < 1 || threads > 4) { usage(argv[0]); return 2; }
        } else if (strcmp(argv[i], "--realtime") == 0) {
            realtime = 1;
        } else if (strcmp(argv[i], "--max-speed") == 0) {
            realtime = 0;
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            iters = atoi(argv[++i]);
            if (iters < 1) iters = 1;
        } else if (strcmp(argv[i], "--add-noise-snr") == 0 && i + 1 < argc) {
            add_noise_snr = atof(argv[++i]);
        } else if (strcmp(argv[i], "--noise-seed") == 0 && i + 1 < argc) {
            noise_seed = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (argv[i][0] == '-') {
            usage(argv[0]);
            return 2;
        } else {
            path = argv[i];
        }
    }
    if (!path) {
        usage(argv[0]);
        return 2;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "falcon_ofdm_bench: cannot open %s\n", path);
        return 1;
    }
    fiq1_hdr_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr) || fiq1_hdr_validate(&hdr) != 0) {
        fprintf(stderr, "falcon_ofdm_bench: invalid FIQ1 header in %s\n", path);
        fclose(f);
        return 1;
    }
    size_t bps = fiq1_bytes_per_sample(hdr.fmt);
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    long fsz = ftell(f);
    if (fsz < (long)sizeof(hdr)) { fclose(f); return 1; }
    size_t data_bytes = (size_t)fsz - sizeof(hdr);
    size_t n_samples = data_bytes / bps;
    fseek(f, (long)sizeof(hdr), SEEK_SET);
    int8_t *samples = (int8_t *)malloc(n_samples * bps);
    if (!samples) { fclose(f); return 1; }
    if (fread(samples, 1, n_samples * bps, f) != n_samples * bps) {
        fprintf(stderr, "falcon_ofdm_bench: short read\n");
        free(samples);
        fclose(f);
        return 1;
    }
    fclose(f);

    /* Offline AWGN sensitivity sweep: add deterministic Gaussian noise in-place at the given
     * per-component SNR relative to the capture RMS (same noisy capture for single vs MRC). */
    if (add_noise_snr > 0.0 && n_samples > 0) {
        long double sq = 0.0;
        size_t total_bytes = n_samples * bps;
        for (size_t i = 0; i < total_bytes; i++) {
            int v = samples[i];
            sq += (long double)v * (long double)v;
        }
        double rms = (double)sqrtl(sq / (long double)total_bytes);
        double snr_lin = pow(10.0, add_noise_snr / 10.0);
        double sigma = rms / sqrt(snr_lin);
        uint32_t nst = noise_seed ? noise_seed : 1u;
        for (size_t i = 0; i < total_bytes; i++) {
            int v = (int)lrint((double)samples[i] + sigma * bench_noise_gauss(&nst));
            if (v > 127) v = 127;
            if (v < -127) v = -127;
            samples[i] = (int8_t)v;
        }
    }

    double sig_dur_s = (double)n_samples / (double)hdr.sample_rate_hz;
    bench_sink_t sink;
    memset(&sink, 0, sizeof(sink));
    sink.snr_min_x10 = INT_MAX;
    sink.snr_max_x10 = INT_MIN;

    ofdm_ant_shared_t *ant_shared = NULL;
    if (ant_sel == OFDM_ANT_AUTO) {
        ant_shared = ofdm_ant_shared_create();
        if (!ant_shared) {
            free(samples);
            return 1;
        }
    }
    const int use_div = (ant_sel == OFDM_ANT_AUTO) || (ant_pair_p >= 0);

    ofdm_cfg_t ocfg = {
        .phy_mode = phy_mode,
        .ant_sel = ant_sel,
        .mac_filter = 0,
        .on_mpdu = on_mpdu,
        .user = &sink,
        .ant_shared = ant_shared,
    };

    ofdm_stage_stats_t tot_stats;
    memset(&tot_stats, 0, sizeof(tot_stats));

    const uint64_t wall0 = ofdm_now_ns();
    const uint64_t cpu0 = cpu_now_ns();

    for (int it = 0; it < iters; it++) {
        if (threads == 1) {
            ofdm_rx_t *rx = ofdm_rx_create(&ocfg);
            if (!rx) { free(samples); return 1; }
            if (ant_pair_p >= 0) ofdm_rx_set_ants(rx, ant_pair_p, ant_pair_s);
            if (realtime) {
                const size_t chunk = hdr.sample_rate_hz / 100u; /* 10 ms slices */
                const uint64_t iter0 = ofdm_now_ns();
                for (size_t off = 0; off < n_samples; off += chunk) {
                    size_t n = n_samples - off;
                    if (n > chunk) n = chunk;
                    ofdm_rx_feed(rx, samples + off * bps, n, hdr.fmt);
                    uint64_t target = iter0 + (uint64_t)(((double)(off + n) / (double)hdr.sample_rate_hz) * 1e9);
                    uint64_t now = ofdm_now_ns();
                    if (target > now) {
                        struct timespec sl = {
                            .tv_sec = (time_t)((target - now) / 1000000000ULL),
                            .tv_nsec = (long)((target - now) % 1000000000ULL),
                        };
                        nanosleep(&sl, NULL);
                    }
                }
            } else {
                ofdm_rx_feed(rx, samples, n_samples, hdr.fmt);
            }
            ofdm_rx_flush(rx);
            ofdm_stats_merge(&tot_stats, ofdm_rx_stats(rx));
            ofdm_rx_destroy(rx);
        } else {
            mt_queue_t q;
            memset(&q, 0, sizeof(q));
            pthread_mutex_init(&q.mu, NULL);
            pthread_mutex_init(&q.sink_mu, NULL);
            pthread_cond_init(&q.cv_not_empty, NULL);
            pthread_cond_init(&q.cv_not_full, NULL);
            q.slots = (burst_slot_t *)calloc(Q_SLOTS, sizeof(burst_slot_t));
            q.worker_cfg = ocfg;
            q.use_div4 = (ant_sel == OFDM_ANT_AUTO) && (hdr.fmt == FIQ1_FMT_IQ8X4);
            q.use_div = use_div && hdr.fmt == FIQ1_FMT_IQ8X4 && !q.use_div4;
            q.sink = &sink;

            pthread_t th[4];
            for (int w = 0; w < threads; w++) pthread_create(&th[w], NULL, mt_worker, &q);

            ofdm_rx_t *sq = ofdm_rx_create(&ocfg);
            if (ant_pair_p >= 0) ofdm_rx_set_ants(sq, ant_pair_p, ant_pair_s);
            if (q.use_div4) {
                ofdm_squelch_feed_div4_cb(sq, samples, n_samples, hdr.fmt, mt_enqueue4_cb, &q);
                ofdm_squelch_flush_div4_cb(sq, mt_enqueue4_cb, &q);
            } else if (q.use_div) {
                ofdm_squelch_feed_div_cb(sq, samples, n_samples, hdr.fmt, mt_enqueue2_cb, &q);
                ofdm_squelch_flush_div_cb(sq, mt_enqueue2_cb, &q);
            } else {
                ofdm_squelch_feed_cb(sq, samples, n_samples, hdr.fmt, mt_enqueue_cb, &q);
                ofdm_squelch_flush_cb(sq, mt_enqueue_cb, &q);
            }

            pthread_mutex_lock(&q.mu);
            q.done = 1;
            pthread_cond_broadcast(&q.cv_not_empty);
            pthread_mutex_unlock(&q.mu);

            for (int w = 0; w < threads; w++) pthread_join(th[w], NULL);

            pthread_mutex_lock(&q.sink_mu);
            for (size_t ri = 0; ri < REORDER_SLOTS; ri++) {
                bench_reorder_t *rs = &q.reorder[(q.out_next_seq + ri) % REORDER_SLOTS];
                if (rs->ready && rs->len > 0) on_mpdu(rs->psdu, rs->len, &rs->meta, q.sink);
                rs->ready = 0;
            }
            pthread_mutex_unlock(&q.sink_mu);

            ofdm_stats_merge(&tot_stats, ofdm_rx_stats(sq));
            ofdm_stats_merge(&tot_stats, &q.merged_stats);
            ofdm_rx_destroy(sq);
            free(q.slots);
            pthread_cond_destroy(&q.cv_not_empty);
            pthread_cond_destroy(&q.cv_not_full);
            pthread_mutex_destroy(&q.sink_mu);
            pthread_mutex_destroy(&q.mu);
        }
    }

    const uint64_t wall_ns = ofdm_now_ns() - wall0;
    const uint64_t cpu_ns = cpu_now_ns() - cpu0;
    const double total_sig_s = sig_dur_s * (double)iters;
    const double wall_s = (double)wall_ns / 1e9;
    const double cpu_s = (double)cpu_ns / 1e9;
    const double rt_speedup = wall_s > 0.0 ? (total_sig_s / wall_s) : 0.0;
    const double cpu_pct_1core = total_sig_s > 0.0 ? (cpu_s / total_sig_s) * 100.0 : 0.0;

    printf("FIQ1: %s | rate=%u Hz | freq=%u MHz | bw=%u | fmt=%u | samples=%zu (%.3f s x %d)\n",
           path, hdr.sample_rate_hz, hdr.center_freq_mhz, hdr.bw_code, hdr.fmt,
           n_samples, sig_dur_s, iters);
    printf("MODE: phy=%s ant=%s threads=%d pacing=%s\n",
           phy_mode == OFDM_PHY_AUTO ? "auto" : (phy_mode == OFDM_PHY_HT10 ? "ht10" : "11a10"),
           ant_sel == OFDM_ANT_AUTO ? "auto" : (ant_sel == OFDM_ANT_BEST ? "best" : (ant_sel == 0 ? "0" : ant_sel == 1 ? "1" : ant_sel == 2 ? "2" : "3")),
           threads, realtime ? "realtime" : "max-speed");
    printf("PERF: wall=%.4f s | cpu=%.4f s | speedup=%.2fx RT | 1-core_cpu=%.1f%% | 4-core_cpu=%.1f%%\n",
           wall_s, cpu_s, rt_speedup, cpu_pct_1core, cpu_pct_1core * 0.25);
    printf("STAGE_US: squelch=%.1f resample=%.1f fft_eq=%.1f viterbi=%.1f mac=%.1f\n",
           (double)tot_stats.ns_squelch / 1e3,
           (double)tot_stats.ns_resample / 1e3,
           (double)tot_stats.ns_fft_eq / 1e3,
           (double)tot_stats.ns_viterbi / 1e3,
           (double)tot_stats.ns_mac / 1e3);
    uint64_t dec_attempts = tot_stats.pkts_decoded + tot_stats.service_bad + tot_stats.pkts_mac_drop;
    double hdd_pct = dec_attempts > 0 ? (100.0 * (double)tot_stats.hdd_retries / (double)dec_attempts) : 0.0;
    printf("PHY: bursts=%llu ovf=%llu sync_fail=%llu lsig_ok=%llu htsig_ok=%llu htsig_fail=%llu ht10=%llu 11a10=%llu decoded=%llu fcs_ok=%llu fcs_bad=%llu mac_ok=%llu mac_drop=%llu svc_bad=%llu hdd_retry=%llu hdd_skip=%llu (%.1f%%) ant_retry=%llu ant_ok=%llu mrc_retry=%llu mrc_ok=%llu mrc_fast=%llu mrc_hdd_ok=%llu\n",
           (unsigned long long)tot_stats.bursts_detected,
           (unsigned long long)tot_stats.bursts_overflow,
           (unsigned long long)tot_stats.sync_fail,
           (unsigned long long)tot_stats.lsig_ok,
           (unsigned long long)tot_stats.htsig_ok,
           (unsigned long long)tot_stats.htsig_fail,
           (unsigned long long)tot_stats.pkts_ht10,
           (unsigned long long)tot_stats.pkts_11a10,
           (unsigned long long)tot_stats.pkts_decoded,
           (unsigned long long)tot_stats.fcs_ok,
           (unsigned long long)tot_stats.fcs_bad,
           (unsigned long long)tot_stats.pkts_mac_ok,
           (unsigned long long)tot_stats.pkts_mac_drop,
           (unsigned long long)tot_stats.service_bad,
           (unsigned long long)tot_stats.hdd_retries,
           (unsigned long long)tot_stats.hdd_skipped,
           hdd_pct,
           (unsigned long long)tot_stats.ant_retries,
           (unsigned long long)tot_stats.ant_recovered,
           (unsigned long long)tot_stats.mrc_retries,
           (unsigned long long)tot_stats.mrc_recovered,
           (unsigned long long)tot_stats.mrc_fast_retries,
           (unsigned long long)tot_stats.mrc_hdd_recovered);
    printf("OIPC: mpdu_delivered=%llu ht_stbc=%llu ht_ldpc=%llu ht_sgi=%llu ht_wide=%llu ht_streams=%llu ht_aggregate=%llu\n", (unsigned long long)sink.mpdu_delivered,
           (unsigned long long)tot_stats.ht_stbc, (unsigned long long)tot_stats.ht_ldpc,
           (unsigned long long)tot_stats.ht_sgi, (unsigned long long)tot_stats.ht_wide,
           (unsigned long long)tot_stats.ht_streams, (unsigned long long)tot_stats.ht_aggregate);
    printf("META: bytes=%llu ant_mask=0x%02x snr_min_x10=%d snr_max_x10=%d ht10_meta=%llu 11a10_meta=%llu mcs0_meta=%llu mcs1_meta=%llu mcs2_meta=%llu mcs3_meta=%llu mcs4_meta=%llu mcs5_meta=%llu mcs6_meta=%llu mcs7_meta=%llu rate_0e_meta=%llu meta_missing=%llu payload_bad=%llu\n",
           (unsigned long long)sink.mpdu_bytes,
           sink.ant_mask,
           sink.have_snr ? sink.snr_min_x10 : 0,
           sink.have_snr ? sink.snr_max_x10 : 0,
           (unsigned long long)sink.phy_ht10,
           (unsigned long long)sink.phy_11a10,
           (unsigned long long)sink.mcs[0],
           (unsigned long long)sink.mcs[1],
           (unsigned long long)sink.mcs[2],
           (unsigned long long)sink.mcs[3],
           (unsigned long long)sink.mcs[4],
           (unsigned long long)sink.mcs[5],
           (unsigned long long)sink.mcs[6],
           (unsigned long long)sink.mcs[7],
           (unsigned long long)sink.rate_0e,
           (unsigned long long)sink.meta_missing,
           (unsigned long long)sink.payload_bad);
    ofdm_ant_shared_destroy(ant_shared);
    free(samples);
    return 0;
}
