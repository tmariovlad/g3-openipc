/*
 * ofdm_squelch.c — Stage A: Always-On Int8 SDOT Energy + Coarse STF Squelch @ 15.36 MS/s.
 *
 * Uses ARMv8.2-A vdotq_s32 (SDOT) on raw int8 I/Q blocks with clean scalar C fallback.
 * Stays dormant through dead air and triggers burst capture only on real energy + STF peaks.
 *
 * Idle fast path: while no burst is open, 16 raw samples per 64-sample block are probed
 * directly (no full extraction, no 512-byte rolling history copies). Only a candidate block
 * performs the exact SDOT energy + STF autocorrelation check and rebuilds the preceding
 * 160-sample preroll / 192-sample STF history from the incoming frame and a tiny raw tail.
 *
 * Anti-clipping antenna selection: candidates with peak >= 110 (or repeated saturation) are
 * penalised immediately so auto mode picks a clean antenna (rms 20..55, peak < 105) over a
 * full-scale clipped one.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "fiq1.h"
#include "ofdm_internal.h"

#include <stdlib.h>
#include <string.h>

#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define SQ_IDLE_TAIL_SAMPLES 256u
/* More blocks than the longest burst has: noise is heard between two frames, so the least power in so many is noise. */
#define SQ_FLOOR_BLOCKS      4096u
#define SQ_FIRST_FLOOR       (64u << 8) /* at most: the first block may be signal */
#define SQ_LEAST             64u /* a quarter of a step squared: rare single steps in silence are no signal */
_Static_assert(SQ_FLOOR_BLOCKS * OFDM_SQUELCH_BLOCK > OFDM_MAX_BURST_RAW, "the window holds a pause");
#define SQ_CLIP_PEAK         110u /* headroom penalty threshold */
#define SQ_SAT_PEAK          120u /* near-full-scale sample */
#define SQ_HARD_CLIP         124

static inline uint32_t abs_i32(int32_t v) { return (uint32_t)(v < 0 ? -v : v); }

static inline uint32_t dot_i8_energy_and_sum(const int8_t *bi, const int8_t *bq, size_t n,
                                             int32_t *out_sum_i, int32_t *out_sum_q)
{
#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
    int32x4_t acc = vdupq_n_s32(0);
    int16x8_t si_acc = vdupq_n_s16(0);
    int16x8_t sq_acc = vdupq_n_s16(0);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        int8x16_t vi = vld1q_s8(bi + i);
        int8x16_t vq = vld1q_s8(bq + i);
        acc = vdotq_s32(acc, vi, vi);
        acc = vdotq_s32(acc, vq, vq);
        si_acc = vpadalq_s8(si_acc, vi);
        sq_acc = vpadalq_s8(sq_acc, vq);
    }
    int32_t sum = vaddvq_s32(acc);
    int32_t si = vaddlvq_s16(si_acc);
    int32_t sq = vaddlvq_s16(sq_acc);
    for (; i < n; i++) {
        int32_t iv = (int32_t)bi[i];
        int32_t qv = (int32_t)bq[i];
        sum += iv * iv + qv * qv;
        si += iv;
        sq += qv;
    }
    *out_sum_i = si;
    *out_sum_q = sq;
    return (uint32_t)(sum > 0 ? sum : 0);
#else
    uint32_t sum = 0;
    int32_t si = 0, sq = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t iv = (int32_t)bi[i];
        int32_t qv = (int32_t)bq[i];
        sum += (uint32_t)(iv * iv + qv * qv);
        si += iv;
        sq += qv;
    }
    *out_sum_i = si;
    *out_sum_q = sq;
    return sum;
#endif
}

/* Complex autocorrelation R(D) = sum( x[i] * conj(x[i-D]) ) using int8 SDOT on ARM64. */
static inline void dot_i8_autocorr(const int8_t *bi, const int8_t *bq, size_t n,
                                   size_t delay, int32_t *out_re, int32_t *out_im)
{
#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
    int32x4_t acc_re = vdupq_n_s32(0);
    int32x4_t acc_im = vdupq_n_s32(0);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        int8x16_t ir = vld1q_s8(bi + i);
        int8x16_t qr = vld1q_s8(bq + i);
        int8x16_t id = vld1q_s8(bi + i - delay);
        int8x16_t qd = vld1q_s8(bq + i - delay);
        acc_re = vdotq_s32(acc_re, ir, id);
        acc_re = vdotq_s32(acc_re, qr, qd);
        acc_im = vdotq_s32(acc_im, qr, id);
        acc_im = vsubq_s32(acc_im, vdotq_s32(vdupq_n_s32(0), ir, qd));
    }
    int32_t sre = vaddvq_s32(acc_re);
    int32_t sim = vaddvq_s32(acc_im);
    for (; i < n; i++) {
        int32_t a = bi[i], b = bq[i];
        int32_t c = bi[i - delay], d = bq[i - delay];
        sre += a * c + b * d;
        sim += b * c - a * d;
    }
    *out_re = sre;
    *out_im = sim;
#else
    int32_t sre = 0, sim = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t a = bi[i], b = bq[i];
        int32_t c = bi[i - delay], d = bq[i - delay];
        sre += a * c + b * d;
        sim += b * c - a * d;
    }
    *out_re = sre;
    *out_im = sim;
#endif
}

/* Score one antenna over raw IQ bytes. Returns AC energy and writes peak + sat count. */
static uint64_t score_ant_raw(const int8_t *samples, size_t n, uint8_t fmt, int ant,
                              uint32_t *out_peak, uint32_t *out_sat)
{
    const size_t bps = (fmt == FIQ1_FMT_IQ8X4) ? 8u : 2u;
    const size_t off = (fmt == FIQ1_FMT_IQ8X4) ? (size_t)((ant & 3) * 2) : 0u;
    int64_t si = 0, sq = 0;
    uint64_t sum_sq = 0, sat_cnt = 0, cnt = 0;
    uint32_t peak = 0;
    const size_t step = 1u;
    for (size_t i = 0; i < n; i += step) {
        const int8_t *p = samples + i * bps + off;
        int32_t iv = p[0];
        int32_t qv = p[1];
        si += iv;
        sq += qv;
        sum_sq += (uint64_t)(iv * iv + qv * qv);
        uint32_t ai = abs_i32(iv), aq = abs_i32(qv);
        uint32_t ap = ai > aq ? ai : aq;
        if (ap > peak) peak = ap;
        if (iv >= SQ_HARD_CLIP || iv <= -SQ_HARD_CLIP ||
            qv >= SQ_HARD_CLIP || qv <= -SQ_HARD_CLIP) sat_cnt++;
        cnt++;
    }
    if (out_peak) *out_peak = peak;
    if (out_sat) *out_sat = (uint32_t)(sat_cnt > 0xffffu ? 0xffffu : sat_cnt);
    if (cnt == 0) return 0;
    uint64_t dc_e = (uint64_t)(si * si + sq * sq) / cnt;
    uint64_t ac_e = (sum_sq > dc_e) ? (sum_sq - dc_e) : 0u;
    if (dc_e * 16u > ac_e) ac_e = ac_e / 2u;
    /* Immediate headroom penalty: any antenna with peak >= 110 (clipped) drops by at least
     * 64x in score so auto always prefers a clean antenna (rms 20..55, peak < 105). */
    if (peak >= SQ_CLIP_PEAK) {
        ac_e >>= (peak >= SQ_SAT_PEAK ? 10u : 6u);
    }
    if (sat_cnt * 4u > cnt) ac_e = ac_e / (1u + sat_cnt);
    return ac_e;
}

static void score_block_ant_energies(const int8_t *samples, size_t n, uint64_t out[4])
{
    for (int a = 0; a < 4; a++) {
        out[a] = score_ant_raw(samples, n, FIQ1_FMT_IQ8X4, a, NULL, NULL);
    }
}

static void choose_auto_pair(const ofdm_rx_t *rx, const int8_t *samples, size_t n,
                             int *a1, int *a2)
{
    (void)rx;
    uint64_t en[4];
    int order[4] = {0, 2, 1, 3};
    score_block_ant_energies(samples, n, en);
    for (int i = 0; i < 3; i++) {
        for (int j = i + 1; j < 4; j++) {
            int oi = order[i], oj = order[j];
            if (en[oj] > en[oi]) {
                order[i] = oj;
                order[j] = oi;
            }
        }
    }
    *a1 = order[0];
    *a2 = order[1];
}

/* Per-burst 4-antenna non-clipping ranking for IQ8X4 trigger blocks (scalar, <2 us).
 * Strict priority:
 *   1. Non-clipping (peak < 112) ALWAYS beats clipping (peak >= 112).
 *   2. Between two non-clipping antennas: higher DC-removed AC energy wins (tie: lower peak).
 *   3. Between two clipping antennas: lower sat_cnt (|I|,|Q| >= 124) wins, then lower peak,
 *      then higher AC energy. */
static int ant_rank_better(uint64_t ac_a, uint32_t pk_a, uint32_t sat_a,
                           uint64_t ac_b, uint32_t pk_b, uint32_t sat_b)
{
    int clip_a = (pk_a >= 112u);
    int clip_b = (pk_b >= 112u);
    if (clip_a != clip_b) return !clip_a;
    if (!clip_a) {
        if (ac_a != ac_b) return ac_a > ac_b;
        return pk_a < pk_b;
    }
    if (sat_a != sat_b) return sat_a < sat_b;
    if (pk_a != pk_b) return pk_a < pk_b;
    return ac_a > ac_b;
}

static void select_burst_ant_pair(const int8_t *blk_raw, size_t blk, int pref_a,
                                  int *out_a1, int *out_a2)
{
    uint64_t ac[4];
    uint32_t pk[4];
    uint32_t sat[4];
    for (int a = 0; a < 4; a++) {
        const size_t off = (size_t)(a * 2);
        int64_t si = 0, sq = 0;
        uint64_t sum_sq = 0, sat_cnt = 0;
        uint32_t peak = 0;
        for (size_t i = 0; i < blk; i++) {
            const int8_t *p = blk_raw + i * 8u + off;
            int32_t iv = p[0];
            int32_t qv = p[1];
            si += iv;
            sq += qv;
            sum_sq += (uint64_t)(iv * iv + qv * qv);
            uint32_t ai = abs_i32(iv), aq = abs_i32(qv);
            uint32_t ap = ai > aq ? ai : aq;
            if (ap > peak) peak = ap;
            if (iv >= SQ_HARD_CLIP || iv <= -SQ_HARD_CLIP ||
                qv >= SQ_HARD_CLIP || qv <= -SQ_HARD_CLIP) {
                sat_cnt++;
            }
        }
        uint64_t dc_e = blk ? (uint64_t)(si * si + sq * sq) / blk : 0u;
        uint64_t ac_e = (sum_sq > dc_e) ? (sum_sq - dc_e) : 0u;
        if (dc_e * 16u > ac_e) ac_e = ac_e / 2u;
        ac[a] = ac_e;
        pk[a] = peak;
        sat[a] = (uint32_t)(sat_cnt > 0xffffu ? 0xffffu : sat_cnt);
    }
    int order[4] = {0, 1, 2, 3};
    for (int i = 0; i < 3; i++) {
        for (int j = i + 1; j < 4; j++) {
            int oi = order[i], oj = order[j];
            if (ant_rank_better(ac[oj], pk[oj], sat[oj], ac[oi], pk[oi], sat[oi])) {
                order[i] = oj;
                order[j] = oi;
            }
        }
    }
    int best = order[0];
    int second = order[1];
    /* 3 dB anti-chatter hysteresis: stay on preferred antenna if non-clipping and within
     * 3 dB of strongest (strongest stays instant MRC/secondary backup). Switch IMMEDIATELY
     * on clipping (peak >= 112) or > 3 dB Rayleigh null. */
    if (pref_a >= 0 && pref_a <= 3 && pref_a != best &&
        pk[pref_a] < 112u && ac[pref_a] > 0u && ac[pref_a] * 2u >= ac[best]) {
        *out_a1 = pref_a;
        *out_a2 = best;
    } else {
        *out_a1 = best;
        *out_a2 = second;
    }
}

static void refresh_auto_pair(ofdm_rx_t *rx, int *a1, int *a2)
{
    if (!rx || !rx->cfg.ant_shared) return;
    if (atomic_exchange_explicit(&rx->cfg.ant_shared->swap_pair, 0, memory_order_relaxed)) {
        int tmp = rx->auto_pair_a1;
        rx->auto_pair_a1 = rx->auto_pair_a2;
        rx->auto_pair_a2 = tmp;
        rx->auto_pair_valid = 1;
    }
    if (rx->auto_pair_valid) {
        *a1 = rx->auto_pair_a1;
        *a2 = rx->auto_pair_a2;
    }
}

static void extract_block(const int8_t *samples, size_t n, uint8_t fmt, int ant_sel,
                          int8_t *out_i, int8_t *out_q, uint8_t *ant_used)
{
    if (fmt == FIQ1_FMT_IQ8) {
        *ant_used = 0u;
#if defined(__ARM_NEON)
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            int8x16x2_t v = vld2q_s8(samples + i * 2u);
            vst1q_s8(out_i + i, v.val[0]);
            vst1q_s8(out_q + i, v.val[1]);
        }
        for (; i < n; i++) {
            out_i[i] = samples[i * 2u];
            out_q[i] = samples[i * 2u + 1u];
        }
#else
        for (size_t i = 0; i < n; i++) {
            out_i[i] = samples[i * 2u];
            out_q[i] = samples[i * 2u + 1u];
        }
#endif
        return;
    }
    /* IQ8X4: [I0 Q0 I1 Q1 I2 Q2 I3 Q3] per sample */
    int chosen = ant_sel;
    if (chosen < 0 || chosen > 3) {
        uint64_t best_score = 0;
        chosen = 0;
        for (int a = 0; a < 4; a++) {
            uint64_t score = score_ant_raw(samples, n, fmt, a, NULL, NULL);
            if (score > best_score) {
                best_score = score;
                chosen = a;
            }
        }
    }
    *ant_used = (uint8_t)chosen;
#if defined(__ARM_NEON)
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        int16x8x4_t v0 = vld4q_s16((const int16_t *)(samples + i * 8u));
        int16x8x4_t v1 = vld4q_s16((const int16_t *)(samples + (i + 8u) * 8u));
        int8x16_t p0 = vreinterpretq_s8_s16(v0.val[chosen]);
        int8x16_t p1 = vreinterpretq_s8_s16(v1.val[chosen]);
        vst1q_s8(out_i + i, vuzp1q_s8(p0, p1));
        vst1q_s8(out_q + i, vuzp2q_s8(p0, p1));
    }
    const size_t off = (size_t)(chosen * 2);
    for (; i < n; i++) {
        out_i[i] = samples[i * 8u + off];
        out_q[i] = samples[i * 8u + off + 1u];
    }
#else
    const size_t off = (size_t)(chosen * 2);
    for (size_t i = 0; i < n; i++) {
        out_i[i] = samples[i * 8u + off];
        out_q[i] = samples[i * 8u + off + 1u];
    }
#endif
}

/* Extract one antenna from an arbitrary raw interleaved span (candidate/trigger path only). */
static void extract_raw_span(const int8_t *raw, size_t n, uint8_t fmt, int ant,
                             int8_t *out_i, int8_t *out_q)
{
    if (fmt == FIQ1_FMT_IQ8) {
        for (size_t i = 0; i < n; i++) {
            out_i[i] = raw[i * 2u];
            out_q[i] = raw[i * 2u + 1u];
        }
        return;
    }
    const size_t off = (size_t)((ant & 3) * 2);
    for (size_t i = 0; i < n; i++) {
        out_i[i] = raw[i * 8u + off];
        out_q[i] = raw[i * 8u + off + 1u];
    }
}

/* Mean power of n samples without that of their mean, in 1/256 of a step of the samples squared: at a low gain the noise of
 * the receiver is less than one step. */
static uint32_t ac_power(uint64_t sum_sq, int64_t si, int64_t sq, size_t n)
{
    if (n == 0) return 0;
    const uint64_t mean = sum_sq * 256u / n;
    const uint64_t dc = (uint64_t)(si * si + sq * sq) * 256u / (n * n);
    return mean > dc ? (uint32_t)(mean - dc) : 0u;
}

/* AC power and peak of one antenna in a block, from all its samples: stride is the distance between two of them in bytes. */
static uint32_t idle_power(const int8_t *samples, size_t blk, size_t stride, uint32_t *out_peak)
{
    int32_t si = 0, sq = 0;
    uint32_t sum_sq = 0, peak = 0;
    size_t i = 0;
#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
    if (stride == 2u) {
        const int8x16_t only_i = vreinterpretq_s8_s16(vdupq_n_s16(0x0001)), only_q = vreinterpretq_s8_s16(vdupq_n_s16(0x0100));
        int32x4_t acc = vdupq_n_s32(0), acc_i = acc, acc_q = acc;
        uint8x16_t max8 = vdupq_n_u8(0);
        for (; i + 8u <= blk; i += 8u) {
            const int8x16_t v = vld1q_s8(samples + i * 2u);
            acc = vdotq_s32(acc, v, v);
            acc_i = vdotq_s32(acc_i, v, only_i);
            acc_q = vdotq_s32(acc_q, v, only_q);
            max8 = vmaxq_u8(max8, vreinterpretq_u8_s8(vabsq_s8(v)));
        }
        sum_sq = (uint32_t)vaddvq_s32(acc);
        si = vaddvq_s32(acc_i);
        sq = vaddvq_s32(acc_q);
        peak = vmaxvq_u8(max8);
    }
#endif
    for (; i < blk; i++) {
        const int32_t iv = samples[i * stride], qv = samples[i * stride + 1u];
        si += iv;
        sq += qv;
        sum_sq += (uint32_t)(iv * iv + qv * qv);
        if (abs_i32(iv) > peak) peak = abs_i32(iv);
        if (abs_i32(qv) > peak) peak = abs_i32(qv);
    }
    *out_peak = peak;
    return ac_power(sum_sq, si, sq, blk);
}

/* AC power for idle blocks (no extraction, no full history copy), of the strongest antenna when a1 < 0. */
static uint32_t coarse_idle_power(const int8_t *samples, size_t blk, uint8_t fmt,
                                  int a1, uint32_t *out_peak)
{
    if (fmt == FIQ1_FMT_IQ8) return idle_power(samples, blk, 2u, out_peak);
#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
    if (fmt == FIQ1_FMT_IQ8X4 && blk >= 8u) {
        if (a1 < 0) {
            /* Fused 4-antenna idle scan: single vld4q_s16 load per 8 samples. */
            int32x4_t sq_acc[4] = { vdupq_n_s32(0), vdupq_n_s32(0),
                                    vdupq_n_s32(0), vdupq_n_s32(0) };
            int16x8_t si_acc[4] = { vdupq_n_s16(0), vdupq_n_s16(0),
                                    vdupq_n_s16(0), vdupq_n_s16(0) };
            int16x8_t sqi_acc[4] = { vdupq_n_s16(0), vdupq_n_s16(0),
                                     vdupq_n_s16(0), vdupq_n_s16(0) };
            uint8x16_t max8 = vdupq_n_u8(0);
            size_t i = 0;
            for (; i + 16u <= blk; i += 16u) {
                int16x8x4_t va = vld4q_s16((const int16_t *)(samples + i * 8u));
                int16x8x4_t vb = vld4q_s16((const int16_t *)(samples + (i + 8u) * 8u));
                for (int a = 0; a < 4; a++) {
                    int8x16_t ba = vreinterpretq_s8_s16(va.val[a]);
                    int8x16_t bb = vreinterpretq_s8_s16(vb.val[a]);
                    sq_acc[a] = vdotq_s32(sq_acc[a], ba, ba);
                    sq_acc[a] = vdotq_s32(sq_acc[a], bb, bb);
                    si_acc[a] = vpadalq_s8(si_acc[a], vuzp1q_s8(ba, bb));
                    sqi_acc[a] = vpadalq_s8(sqi_acc[a], vuzp2q_s8(ba, bb));
                    max8 = vmaxq_u8(max8, vreinterpretq_u8_s8(vabsq_s8(ba)));
                    max8 = vmaxq_u8(max8, vreinterpretq_u8_s8(vabsq_s8(bb)));
                }
            }
            uint32_t peak = vmaxvq_u8(max8);
            uint32_t best = 0;
            for (int a = 0; a < 4; a++) {
                int64_t sum_sq = (int64_t)vaddvq_s32(sq_acc[a]);
                int64_t si = (int64_t)vaddlvq_s16(si_acc[a]);
                int64_t sq = (int64_t)vaddlvq_s16(sqi_acc[a]);
                size_t cnt = i;
                const size_t off = (size_t)(a * 2);
                for (size_t j = i; j < blk; j++) {
                    const int8_t *pr = samples + j * 8u + off;
                    int32_t iv = pr[0], qv = pr[1];
                    si += iv; sq += qv; sum_sq += (int64_t)iv * iv + (int64_t)qv * qv;
                    uint32_t ap = abs_i32(iv), aq = abs_i32(qv);
                    if (aq > ap) ap = aq;
                    if (ap > peak) peak = ap;
                    cnt++;
                }
                const uint32_t ac = ac_power((uint64_t)sum_sq, si, sq, cnt);
                if (ac > best) best = ac;
            }
            *out_peak = peak;
            return best;
        }
        uint32_t peak = 0, best = 0;
        int ant = a1;
        {
            int32x4_t sq_acc = vdupq_n_s32(0);
            int16x8_t si_acc = vdupq_n_s16(0), sqi_acc = vdupq_n_s16(0);
            uint8x16_t max8 = vdupq_n_u8(0);
            size_t i = 0;
            for (; i + 16u <= blk; i += 16u) {
                int16x8x4_t va = vld4q_s16((const int16_t *)(samples + i * 8u));
                int16x8x4_t vb = vld4q_s16((const int16_t *)(samples + (i + 8u) * 8u));
                int8x16_t ba = vreinterpretq_s8_s16(va.val[ant & 3]);
                int8x16_t bb = vreinterpretq_s8_s16(vb.val[ant & 3]);
                sq_acc = vdotq_s32(sq_acc, ba, ba);
                sq_acc = vdotq_s32(sq_acc, bb, bb);
                si_acc = vpadalq_s8(si_acc, vuzp1q_s8(ba, bb));
                sqi_acc = vpadalq_s8(sqi_acc, vuzp2q_s8(ba, bb));
                max8 = vmaxq_u8(max8, vreinterpretq_u8_s8(vabsq_s8(ba)));
                max8 = vmaxq_u8(max8, vreinterpretq_u8_s8(vabsq_s8(bb)));
            }
            int64_t sum_sq = (int64_t)vaddvq_s32(sq_acc);
            int64_t si = (int64_t)vaddlvq_s16(si_acc);
            int64_t sq = (int64_t)vaddlvq_s16(sqi_acc);
            uint32_t pa = vmaxvq_u8(max8);
            if (pa > peak) peak = pa;
            size_t cnt = i;
            const size_t off = (size_t)((ant & 3) * 2);
            for (; i < blk; i++) {
                const int8_t *pr = samples + i * 8u + off;
                int32_t iv = pr[0], qv = pr[1];
                si += iv; sq += qv; sum_sq += (int64_t)iv * iv + (int64_t)qv * qv;
                uint32_t ap = abs_i32(iv), aq = abs_i32(qv);
                if (aq > ap) ap = aq;
                if (ap > peak) peak = ap;
                cnt++;
            }
            best = ac_power((uint64_t)sum_sq, si, sq, cnt);
        }
        *out_peak = peak;
        return best;
    }
#endif
    uint32_t peak = 0;
    uint32_t best = 0;
    for (int ant = (a1 < 0 ? 0 : a1 & 3); ant <= (a1 < 0 ? 3 : a1 & 3); ant++) {
        uint32_t ant_peak;
        const uint32_t ac = idle_power(samples + ant * 2, blk, 8u, &ant_peak);
        if (ant_peak > peak) peak = ant_peak;
        if (ac > best) best = ac;
    }
    *out_peak = peak;
    return best;
}

/* Copy up to n_before raw samples ending immediately before sample index pos of the current
 * feed buffer, pulling the missing prefix from the cross-call raw tail. */
static void copy_raw_before(const ofdm_rx_t *rx, const int8_t *samples, size_t pos,
                            size_t bps, size_t n_before, int8_t *dst)
{
    size_t from_cur = n_before <= pos ? n_before : pos;
    size_t from_tail = n_before - from_cur;
    size_t tail_off = 0;
    if (from_tail > rx->idle_tail_n) from_tail = rx->idle_tail_n;
    if (from_tail > 0) {
        tail_off = rx->idle_tail_n - from_tail;
        memcpy(dst, rx->idle_tail + tail_off * bps, from_tail * bps);
    }
    if (from_cur > 0) {
        memcpy(dst + from_tail * bps, samples + (pos - from_cur) * bps, from_cur * bps);
    }
    /* If even the tail was short, the window simply starts later; callers know n_before=from_tail+from_cur. */
}

static void idle_tail_update(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples, size_t bps)
{
    const size_t cap = SQ_IDLE_TAIL_SAMPLES;
    if (n_samples >= cap) {
        memcpy(rx->idle_tail, samples + (n_samples - cap) * bps, cap * bps);
        rx->idle_tail_n = cap;
    } else if (n_samples > 0) {
        size_t keep = cap - n_samples;
        if (rx->idle_tail_n < keep) keep = rx->idle_tail_n;
        if (keep > 0 && keep < cap) {
            memmove(rx->idle_tail, rx->idle_tail + (rx->idle_tail_n - keep) * bps, keep * bps);
        }
        memcpy(rx->idle_tail + keep * bps, samples, n_samples * bps);
        rx->idle_tail_n = keep + n_samples;
    }
}

/* A low-pass filter of the channel's width, 192/125 samples per hertz of it: half the power at 0.96 of its edge, below a
 * hundredth from 1.11 on, where the next Wi-Fi channel begins. Symmetric; the sum is 128. */
#define SQ_TAPS 32u
static const int8_t k_channel[SQ_TAPS] = {
    0, 0, 1, 0, -1, 1, 0, -3, 2, 2, -6, 3, 7, -15, 4, 69, 69, 4, -15, 7, 3, -6, 2, 2, -3, 0, 1, -1, 0, 1, 0, 0
};

/* One antenna's stream at 20 MHz takes in part of the next Wi-Fi channel. AC power of the block at pos inside our channel
 * only, or a station there opens a burst and hides the preamble of ours. Every second sample is enough for a mean. */
static uint32_t channel_power(const ofdm_rx_t *rx, const int8_t *samples, size_t pos, size_t blk)
{
    int8_t raw[(SQ_TAPS + OFDM_SQUELCH_BLOCK) * 2u], wi[SQ_TAPS + OFDM_SQUELCH_BLOCK], wq[SQ_TAPS + OFDM_SQUELCH_BLOCK];
    const size_t seen = pos + rx->idle_tail_n, before = seen < SQ_TAPS ? seen : SQ_TAPS, missing = SQ_TAPS - before;
    if (missing) memset(raw, 0, missing * 2u);
    copy_raw_before(rx, samples, pos, 2u, before, raw + missing * 2u);
    memcpy(raw + SQ_TAPS * 2u, samples + pos * 2u, blk * 2u);
    extract_raw_span(raw, SQ_TAPS + blk, FIQ1_FMT_IQ8, 0, wi, wq);

    uint64_t sum_sq = 0;
    int64_t si = 0, sq = 0;
    size_t n = 0;
    for (size_t i = 1; i <= blk; i += 2u, n++) {
        int32_t yi = 0, yq = 0;
#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
        const int8x16_t c0 = vld1q_s8(k_channel), c1 = vld1q_s8(k_channel + 16);
        yi = vaddvq_s32(vdotq_s32(vdotq_s32(vdupq_n_s32(0), vld1q_s8(wi + i), c0), vld1q_s8(wi + i + 16), c1));
        yq = vaddvq_s32(vdotq_s32(vdotq_s32(vdupq_n_s32(0), vld1q_s8(wq + i), c0), vld1q_s8(wq + i + 16), c1));
#else
        for (size_t k = 0; k < SQ_TAPS; k++) {
            yi += k_channel[k] * wi[i + k];
            yq += k_channel[k] * wq[i + k];
        }
#endif
        si += yi;
        sq += yq;
        sum_sq += (uint64_t)((int64_t)yi * yi + (int64_t)yq * yq);
    }
    if (n == 0) return 0;
    /* A sample of s gives 128 s here, and 256 s^2 is asked for. */
    const uint64_t dc = (uint64_t)(si * si + sq * sq) / n;
    return sum_sq > dc ? (uint32_t)((sum_sq - dc) / (64u * n)) : 0u;
}

static void emit_burst(ofdm_rx_t *rx, ofdm_burst_cb cb1, ofdm_burst2_cb cb2,
                       ofdm_burst4_cb cb4, int dual, void *user)
{
    if (rx->burst_len >= 640u) {
        if (cb4) {
            cb4(rx->burst_i, rx->burst_q, rx->burst_raw, rx->burst_len,
                rx->burst_ant, dual ? rx->burst_ant2 : rx->burst_ant, user);
        } else if (cb2) {
            cb2(rx->burst_i, rx->burst_q,
                dual ? rx->burst_i2 : rx->burst_i,
                dual ? rx->burst_q2 : rx->burst_q,
                rx->burst_len, rx->burst_ant,
                dual ? rx->burst_ant2 : rx->burst_ant, user);
        } else if (cb1) {
            cb1(rx->burst_i, rx->burst_q, rx->burst_len, rx->burst_ant, user);
        }
    }
    rx->burst_len = 0;
    rx->in_burst = 0;
    rx->quiet_run = 0;
    rx->burst_peak_pwr = 0;
    rx->sq_delay_valid = 0;
}

static void update_peak_stats(ofdm_rx_t *rx, uint32_t peak)
{
    if (peak > rx->last_peak) rx->last_peak = peak;
    if (peak >= SQ_SAT_PEAK) {
        rx->clip_events++;
        rx->stats.clip_events++;
    }
}

/* The noise floor falls fast, so that the next preamble crosses the threshold, and drifts up slowly. Samples that were lost
 * may be zeros here: they say nothing about the noise, which would count as a signal after them. The floor falls slowly on
 * them, because at a low gain silence is zeros as well. */
static void follow_floor(ofdm_rx_t *rx, uint32_t power)
{
    if (power == 0) rx->noise_q8 -= (rx->noise_q8 + 1023u) >> 10;
    else if (power < rx->noise_q8) rx->noise_q8 = (rx->noise_q8 * 3u + power) >> 2;
    else rx->noise_q8 = (rx->noise_q8 * 63u + power + 32u) >> 6;
}

/* Every block passes here, noise or not. A floor far below the noise takes all of it for signal and learns nothing from it;
 * the least power of a long time puts that right. */
static void raise_floor(ofdm_rx_t *rx, uint32_t power)
{
    if (rx->floor_blocks == 0 || power < rx->floor_min) rx->floor_min = power;
    if (++rx->floor_blocks < SQ_FLOOR_BLOCKS) return;
    if (rx->floor_min > rx->noise_q8) rx->noise_q8 = rx->floor_min;
    rx->floor_blocks = 0;
}

static void squelch_feed_impl(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                              uint8_t fmt, ofdm_burst_cb cb1, ofdm_burst2_cb cb2,
                              ofdm_burst4_cb cb4, int want_dual, void *user)
{
    if (!rx || !samples || n_samples == 0) return;
    uint64_t t0 = ofdm_now_ns();
    const size_t bps = (fmt == FIQ1_FMT_IQ8X4) ? 8u : 2u;
    const int dual = want_dual && fmt == FIQ1_FMT_IQ8X4 &&
                     (rx->cfg.ant_sel == OFDM_ANT_AUTO ||
                      (rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3 &&
                       rx->ant_sel2 >= 0 && rx->ant_sel2 <= 3 &&
                       rx->ant_sel2 != rx->cfg.ant_sel));

    /* Resolve the active auto pair once for the idle probe path.
     * In OFDM_ANT_AUTO on IQ8X4, per-burst selection ranks all 4 antennas fresh on every
     * burst trigger block (instant reaction to Rayleigh nulls and clipping). */
    const int per_burst_auto = dual && (rx->cfg.ant_sel == OFDM_ANT_AUTO) && (fmt == FIQ1_FMT_IQ8X4);
    int pair_a1 = 0, pair_a2 = 1;
    if (dual && !per_burst_auto) {
        if (rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3 &&
            rx->ant_sel2 >= 0 && rx->ant_sel2 <= 3 &&
            rx->ant_sel2 != rx->cfg.ant_sel) {
            pair_a1 = rx->cfg.ant_sel;
            pair_a2 = rx->ant_sel2;
        } else {
            if (rx->cfg.ant_shared &&
                atomic_exchange_explicit(&rx->cfg.ant_shared->swap_pair, 0,
                                         memory_order_relaxed)) {
                int tmp = rx->auto_pair_a1;
                rx->auto_pair_a1 = rx->auto_pair_a2;
                rx->auto_pair_a2 = tmp;
                rx->auto_pair_valid = 1;
            }
            if (!rx->auto_pair_valid) {
                size_t scan_n = n_samples < 2048u ? n_samples : 2048u;
                choose_auto_pair(rx, samples, scan_n,
                                 &rx->auto_pair_a1, &rx->auto_pair_a2);
                rx->auto_pair_valid = 1;
            }
            pair_a1 = rx->auto_pair_a1;
            pair_a2 = rx->auto_pair_a2;
        }
    }

    size_t pos = 0;
    while (pos < n_samples) {
        size_t blk = n_samples - pos;
        if (blk > OFDM_SQUELCH_BLOCK) blk = OFDM_SQUELCH_BLOCK;

        int8_t bi[OFDM_SQUELCH_BLOCK];
        int8_t bq[OFDM_SQUELCH_BLOCK];
        int8_t bi2[OFDM_SQUELCH_BLOCK];
        int8_t bq2[OFDM_SQUELCH_BLOCK];
        uint8_t ant_used = 0, ant_used2 = 0;
        uint32_t in_channel = 0;

        if (!rx->in_burst) {
            int want_a1 = pair_a1;
            if (!dual) {
                want_a1 = (rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3) ? rx->cfg.ant_sel : OFDM_ANT_BEST;
            }
            int cw_a1 = want_a1;
            if (fmt != FIQ1_FMT_IQ8X4) cw_a1 = 0;
            else if (per_burst_auto) cw_a1 = -1; /* scan all 4 antennas so nulls never miss bursts */
            else if (!dual && cw_a1 < 0) cw_a1 = -1;
            uint32_t cpeak = 0;
            uint32_t cpwr = coarse_idle_power(samples + pos * bps, blk, fmt,
                                              cw_a1, &cpeak);
            if (fmt == FIQ1_FMT_IQ8) cpwr = in_channel = channel_power(rx, samples, pos, blk);
            if (!rx->noise_init) {
                rx->noise_q8 = cpwr < SQ_FIRST_FLOOR ? cpwr : SQ_FIRST_FLOOR;
                rx->noise_init = 1;
            }
            raise_floor(rx, cpwr);
            const uint32_t noise_est = rx->noise_q8;
            uint32_t coag_thr = noise_est * 2u + SQ_LEAST;
            if (cpwr <= coag_thr) {
                /* Coarse idle skip: no extraction, no history memmove, no preroll copy. */
                update_peak_stats(rx, cpeak);
                follow_floor(rx, cpwr);
                pos += blk;
                continue;
            }
        }

        /* Exact check: active burst, or an idle candidate that must prove energy/STF. */
        size_t n_before = 0;
        int8_t raw_win[320u * 8u];
        const int8_t *blk_raw = samples + pos * bps;

        if (dual) {
            int a1 = pair_a1, a2 = pair_a2;
            if (rx->in_burst) {
                a1 = (int)rx->burst_ant;
                a2 = (int)rx->burst_ant2;
                if (a2 == a1) a2 = (a1 + 1) & 3;
            } else if (per_burst_auto) {
                if (rx->cfg.ant_shared &&
                    atomic_exchange_explicit(&rx->cfg.ant_shared->swap_pair, 0,
                                             memory_order_relaxed)) {
                    int tmp = rx->auto_pair_a1;
                    rx->auto_pair_a1 = rx->auto_pair_a2;
                    rx->auto_pair_a2 = tmp;
                    rx->auto_pair_valid = 1;
                }
                /* Pick the best non-clipping primary + runner-up FOR THIS VERY BURST
                 * (3 dB hysteresis avoids chatter between near-equal clean antennas). */
                int pref_a = rx->auto_pair_valid ? rx->auto_pair_a1 : -1;
                select_burst_ant_pair(blk_raw, blk, pref_a, &a1, &a2);
            }
            extract_block(blk_raw, blk, fmt, a1, bi, bq, &ant_used);
            if (cb4) {
                ant_used2 = (uint8_t)a2;
            } else {
                extract_block(blk_raw, blk, fmt, a2, bi2, bq2, &ant_used2);
            }
        } else {
            /* Lock selected antenna for the full burst to avoid mid-packet phase jumps. */
            int ant_req = rx->in_burst ? (int)rx->burst_ant : rx->cfg.ant_sel;
            extract_block(blk_raw, blk, fmt, ant_req, bi, bq, &ant_used);
        }

        int32_t sum_i = 0, sum_q = 0;
        uint32_t e_blk = dot_i8_energy_and_sum(bi, bq, blk, &sum_i, &sum_q);
        uint32_t p_ac = ac_power(e_blk, sum_i, sum_q, blk);
        if (fmt == FIQ1_FMT_IQ8) p_ac = rx->in_burst ? channel_power(rx, samples, pos, blk) : in_channel;

        if (!rx->in_burst) {
            const uint32_t noise_est = rx->noise_q8;
            if (p_ac <= noise_est * 4u + 2u * SQ_LEAST) {
                /* May still be noise: the floor follows it. */
                follow_floor(rx, p_ac);
            }
            if (p_ac <= noise_est * 2u + SQ_LEAST) {
                /* Candidate false alarm: skip history/preroll work. Above this the preamble decides: a signal
                 * no stronger than the noise is twice the noise alone, and MCS 0 and 1 are readable near there. */
                pos += blk;
                continue;
            }
            /* Rebuild the raw window + 192-sample STF history only for a real energy candidate. */
            size_t avail = pos + rx->idle_tail_n;
            n_before = avail > 256u ? 256u : avail;
            size_t from_cur = n_before <= pos ? n_before : pos;
            size_t from_tail = n_before - from_cur;
            if (from_tail > rx->idle_tail_n) {
                from_tail = rx->idle_tail_n;
                n_before = from_tail + from_cur;
            }
            copy_raw_before(rx, samples, pos, bps, n_before, raw_win);
            memcpy(raw_win + n_before * bps, blk_raw, blk * bps);
            const int8_t *win_cur = raw_win + n_before * bps;
            const int8_t *cur_raw = samples + pos * bps;

            uint8_t hist_ant = ant_used;
            size_t h = n_before > 192u ? 192u : n_before;
            memset(rx->sq_i_tmp, 0, OFDM_SQUELCH_BLOCK * 4u);
            memset(rx->sq_q_tmp, 0, OFDM_SQUELCH_BLOCK * 4u);
            if (h > 0) {
                extract_raw_span(raw_win + (n_before - h) * bps, h, fmt, hist_ant,
                                 rx->sq_i_tmp + (192u - h), rx->sq_q_tmp + (192u - h));
            }
            extract_raw_span(cur_raw, blk, fmt, hist_ant,
                             rx->sq_i_tmp + 192u, rx->sq_q_tmp + 192u);
            rx->sq_delay_valid = (uint32_t)(h + blk);

            /* Strict peak over the exact extracted block (plus dual antenna). */
            uint32_t bpeak = 0;
            for (size_t i = 0; i < blk; i++) {
                uint32_t ai = abs_i32(bi[i]), aq = abs_i32(bq[i]);
                uint32_t ap = ai > aq ? ai : aq;
                if (ap > bpeak) bpeak = ap;
                if (dual && !cb4) {
                    uint32_t a2i = abs_i32(bi2[i]), a2q = abs_i32(bq2[i]);
                    uint32_t a2p = a2i > a2q ? a2i : a2q;
                    if (a2p > bpeak) bpeak = a2p;
                }
            }
            update_peak_stats(rx, bpeak);

            const size_t hbase = OFDM_SQUELCH_BLOCK * 3u;
            int trigger = (p_ac > noise_est * 8u + 4u * SQ_LEAST);
            if (!trigger && rx->sq_delay_valid >= 96u) {
                int32_t re25 = 0, im25 = 0, re12 = 0, im12 = 0;
                dot_i8_autocorr(rx->sq_i_tmp + hbase, rx->sq_q_tmp + hbase, blk, 25u, &re25, &im25);
                dot_i8_autocorr(rx->sq_i_tmp + hbase, rx->sq_q_tmp + hbase, blk, 12u, &re12, &im12);
                int64_t m25 = (int64_t)re25 * re25 + (int64_t)im25 * im25;
                int64_t m12 = (int64_t)re12 * re12 + (int64_t)im12 * im12;
                int64_t ethr = ((int64_t)e_blk * (int64_t)e_blk) / 8;
                if (m25 > ethr || m12 > ethr) trigger = 1;
            }
            if (trigger) {
                rx->in_burst = 1;
                rx->quiet_run = 0;
                rx->burst_ant = ant_used;
                rx->burst_ant2 = dual ? ant_used2 : ant_used;
                if (per_burst_auto) {
                    rx->auto_pair_a1 = (int)ant_used;
                    rx->auto_pair_a2 = (int)(dual ? ant_used2 : ant_used);
                    rx->auto_pair_valid = 1;
                }
                rx->burst_peak_pwr = p_ac;
                rx->stats.bursts_detected++;
                size_t pre_len = n_before > OFDM_PREROLL_RAW ? OFDM_PREROLL_RAW : n_before;
                rx->burst_len = pre_len;
                if (pre_len > 0) {
                    const int8_t *pre_raw = raw_win + (n_before - pre_len) * bps;
                    extract_raw_span(pre_raw, pre_len, fmt, rx->burst_ant,
                                     rx->burst_i, rx->burst_q);
                    if (cb4) {
                        memcpy(rx->burst_raw, pre_raw, pre_len * 8u);
                    } else if (dual) {
                        extract_raw_span(pre_raw, pre_len, fmt, rx->burst_ant2,
                                         rx->burst_i2, rx->burst_q2);
                    }
                }
                (void)win_cur;
            } else {
                /* Energy-only candidate without STF correlation: leave the noise floor alone
                 * (matching the original squelch contract) so sustained non-STF energy cannot
                 * raise the threshold above the signal and lock out detection. */
                pos += blk;
                continue;
            }
        }

        if (rx->in_burst) {
            if (p_ac > rx->burst_peak_pwr) rx->burst_peak_pwr = p_ac;
            raise_floor(rx, p_ac);
            const uint32_t noise_est = rx->noise_q8;
            uint32_t end_thr = noise_est * 2u + SQ_LEAST;
            /* A weak signal and the noise together are little more than that: a third of the way up from the noise then,
             * or a pause is seen in the middle of the frame. */
            if (rx->burst_peak_pwr > noise_est && noise_est + (rx->burst_peak_pwr - noise_est) / 3u < end_thr)
                end_thr = noise_est + (rx->burst_peak_pwr - noise_est) / 3u;
            if ((rx->burst_peak_pwr / 32u) > end_thr) end_thr = rx->burst_peak_pwr / 32u;
            size_t room = OFDM_MAX_BURST_RAW - rx->burst_len;
            size_t cp = blk < room ? blk : room;
            if (cp > 0) {
                memcpy(rx->burst_i + rx->burst_len, bi, cp);
                memcpy(rx->burst_q + rx->burst_len, bq, cp);
                if (cb4) {
                    memcpy(rx->burst_raw + rx->burst_len * 8u, blk_raw, cp * 8u);
                } else if (dual) {
                    memcpy(rx->burst_i2 + rx->burst_len, bi2, cp);
                    memcpy(rx->burst_q2 + rx->burst_len, bq2, cp);
                }
                rx->burst_len += cp;
            }

            if (cp < blk) {
                rx->stats.bursts_overflow++;
                rx->stats.ns_squelch += ofdm_now_ns() - t0;
                emit_burst(rx, cb1, cb2, cb4, dual, user);
                if (dual && !per_burst_auto && rx->cfg.ant_sel == OFDM_ANT_AUTO) refresh_auto_pair(rx, &pair_a1, &pair_a2);
                t0 = ofdm_now_ns();
                pos += blk;
                continue;
            }
            if (p_ac < end_thr) {
                follow_floor(rx, p_ac);
                rx->quiet_run += (int)blk;
                if (rx->quiet_run >= 128) {
                    rx->stats.ns_squelch += ofdm_now_ns() - t0;
                    emit_burst(rx, cb1, cb2, cb4, dual, user);
                    if (dual && !per_burst_auto && rx->cfg.ant_sel == OFDM_ANT_AUTO) refresh_auto_pair(rx, &pair_a1, &pair_a2);
                    t0 = ofdm_now_ns();
                    pos += blk;
                    continue;
                }
            } else {
                rx->quiet_run = 0;
            }
        }

        pos += blk;
    }

    rx->stats.samples_in += n_samples;
    idle_tail_update(rx, samples, n_samples, bps);
    rx->stats.ns_squelch += ofdm_now_ns() - t0;
}

void ofdm_squelch_feed_cb(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                          uint8_t fmt, ofdm_burst_cb cb, void *user)
{
    squelch_feed_impl(rx, samples, n_samples, fmt, cb, NULL, NULL, 0, user);
}

void ofdm_squelch_feed_div_cb(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                              uint8_t fmt, ofdm_burst2_cb cb, void *user)
{
    squelch_feed_impl(rx, samples, n_samples, fmt, NULL, cb, NULL, 1, user);
}

void ofdm_squelch_feed_div4_cb(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                               uint8_t fmt, ofdm_burst4_cb cb, void *user)
{
    squelch_feed_impl(rx, samples, n_samples, fmt, NULL, NULL, cb, 1, user);
}

void ofdm_squelch_flush_cb(ofdm_rx_t *rx, ofdm_burst_cb cb, void *user)
{
    if (!rx || !rx->in_burst) return;
    emit_burst(rx, cb, NULL, NULL, 0, user);
}

void ofdm_squelch_flush_div_cb(ofdm_rx_t *rx, ofdm_burst2_cb cb, void *user)
{
    if (!rx || !rx->in_burst) return;
    int dual = (rx->cfg.ant_sel == OFDM_ANT_AUTO) ||
               (rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3 &&
                rx->ant_sel2 >= 0 && rx->ant_sel2 <= 3 &&
                rx->ant_sel2 != rx->cfg.ant_sel);
    emit_burst(rx, NULL, cb, NULL, dual, user);
}

void ofdm_squelch_flush_div4_cb(ofdm_rx_t *rx, ofdm_burst4_cb cb, void *user)
{
    if (!rx || !rx->in_burst) return;
    int dual = (rx->cfg.ant_sel == OFDM_ANT_AUTO) ||
               (rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3 &&
                rx->ant_sel2 >= 0 && rx->ant_sel2 <= 3 &&
                rx->ant_sel2 != rx->cfg.ant_sel);
    emit_burst(rx, NULL, NULL, cb, dual, user);
}
