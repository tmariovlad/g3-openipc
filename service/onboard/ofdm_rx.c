/*
 * ofdm_rx.c — Top-level zero-alloc-per-packet 10 MHz OFDM receiver.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "ofdm_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i = 0;
#if defined(__ARM_FEATURE_CRC32)
    for (; i + 8u <= len; i += 8u) {
        uint64_t v;
        memcpy(&v, data + i, 8u);
        crc = __crc32d(crc, v);
    }
#endif
    for (; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

int ofdm_check_fcs32(const uint8_t *psdu, size_t len)
{
    if (!psdu || len < 4u) return 0;
    uint32_t calc = crc32_ieee(psdu, len - 4u);
    uint32_t rx = (uint32_t)psdu[len - 4u]
                | ((uint32_t)psdu[len - 3u] << 8)
                | ((uint32_t)psdu[len - 2u] << 16)
                | ((uint32_t)psdu[len - 1u] << 24);
    return calc == rx;
}

void ofdm_stats_merge(ofdm_stage_stats_t *dst, const ofdm_stage_stats_t *src)
{
    if (!dst || !src) return;
    dst->samples_in      += src->samples_in;
    dst->bursts_detected += src->bursts_detected;
    dst->bursts_overflow += src->bursts_overflow;
    dst->sync_fail       += src->sync_fail;
    dst->lsig_ok         += src->lsig_ok;
    dst->lsig_fail       += src->lsig_fail;
    dst->htsig_ok        += src->htsig_ok;
    dst->htsig_fail      += src->htsig_fail;
    dst->ht_stbc         += src->ht_stbc;
    dst->ht_ldpc         += src->ht_ldpc;
    dst->ht_sgi          += src->ht_sgi;
    dst->ht_wide         += src->ht_wide;
    dst->ht_streams      += src->ht_streams;
    dst->ht_aggregate    += src->ht_aggregate;
    dst->pkts_ht10       += src->pkts_ht10;
    dst->pkts_11a10      += src->pkts_11a10;
    dst->pkts_decoded    += src->pkts_decoded;
    dst->pkts_mac_ok     += src->pkts_mac_ok;
    dst->pkts_mac_drop   += src->pkts_mac_drop;
    dst->service_bad     += src->service_bad;
    dst->fcs_ok          += src->fcs_ok;
    dst->fcs_bad         += src->fcs_bad;
    dst->hdd_retries     += src->hdd_retries;
    dst->hdd_skipped     += src->hdd_skipped;
    dst->clip_events     += src->clip_events;
    dst->ant_retries     += src->ant_retries;
    dst->ant_recovered   += src->ant_recovered;
    dst->mrc_retries     += src->mrc_retries;
    dst->mrc_recovered   += src->mrc_recovered;
    dst->mrc_fast_retries += src->mrc_fast_retries;
    dst->mrc_hdd_recovered += src->mrc_hdd_recovered;
    dst->mrc_skipped     += src->mrc_skipped;
    dst->ns_squelch      += src->ns_squelch;
    dst->ns_resample     += src->ns_resample;
    dst->ns_fft_eq       += src->ns_fft_eq;
    dst->ns_viterbi      += src->ns_viterbi;
    dst->ns_mac          += src->ns_mac;
}

ofdm_rx_t *ofdm_rx_create(const ofdm_cfg_t *cfg)
{
    ofdm_tables_init();
    ofdm_resample_init();
    ofdm_rx_t *rx = (ofdm_rx_t *)calloc(1, sizeof(*rx));
    if (!rx) return NULL;
    if (cfg) {
        rx->cfg = *cfg;
    } else {
        rx->cfg.phy_mode = OFDM_PHY_AUTO;
        rx->cfg.ant_sel = OFDM_ANT_BEST;
        rx->cfg.mac_filter = 0;
    }
    rx->ant_sel2 = -1;
    rx->last_mcs = OFDM_MCS_NONE;
    rx->last_htsig_mcs = OFDM_MCS_NONE;
    return rx;
}

ofdm_ant_shared_t *ofdm_ant_shared_create(void)
{
    return (ofdm_ant_shared_t *)calloc(1, sizeof(ofdm_ant_shared_t));
}

void ofdm_ant_shared_destroy(ofdm_ant_shared_t *s)
{
    free(s);
}

void ofdm_rx_destroy(ofdm_rx_t *rx)
{
    free(rx);
}

void ofdm_rx_reset(ofdm_rx_t *rx)
{
    if (!rx) return;
    ofdm_cfg_t saved = rx->cfg;
    memset(rx, 0, sizeof(*rx));
    rx->cfg = saved;
    rx->ant_sel2 = -1;
    rx->last_mcs = OFDM_MCS_NONE;
    rx->last_htsig_mcs = OFDM_MCS_NONE;
}

void ofdm_rx_set_ant(ofdm_rx_t *rx, int ant_sel)
{
    if (!rx) return;
    if (ant_sel >= 0 && ant_sel <= 3) rx->cfg.ant_sel = ant_sel;
    else if (ant_sel == OFDM_ANT_AUTO) rx->cfg.ant_sel = OFDM_ANT_AUTO;
    else rx->cfg.ant_sel = OFDM_ANT_BEST;
    rx->ant_sel2 = -1;
}

void ofdm_rx_set_retry_tier(ofdm_rx_t *rx, int tier)
{
    if (!rx) return;
    if (tier >= 2) {
        rx->hdd_budget_disabled = 1;
        rx->retry_budget_disabled = 1;
    } else if (tier == 1) {
        rx->hdd_budget_disabled = 1;
        rx->retry_budget_disabled = 0;
    } else {
        rx->hdd_budget_disabled = 0;
        rx->retry_budget_disabled = 0;
    }
}

void ofdm_rx_set_retry_budget(ofdm_rx_t *rx, int allow_retry)
{
    ofdm_rx_set_retry_tier(rx, allow_retry ? 0 : 2);
}

void ofdm_rx_set_ants(ofdm_rx_t *rx, int ant_primary, int ant_secondary)
{
    if (!rx) return;
    if (ant_primary >= 0 && ant_primary <= 3) rx->cfg.ant_sel = ant_primary;
    else if (ant_primary == OFDM_ANT_AUTO) rx->cfg.ant_sel = OFDM_ANT_AUTO;
    else rx->cfg.ant_sel = OFDM_ANT_BEST;
    if (ant_secondary >= 0 && ant_secondary <= 3 &&
        rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3 &&
        ant_secondary != rx->cfg.ant_sel) {
        rx->ant_sel2 = ant_secondary;
    } else {
        rx->ant_sel2 = -1;
    }
}

int ofdm_rx_get_ants(const ofdm_rx_t *rx, int *ant_primary, int *ant_secondary)
{
    if (!rx) return 0;
    if (ant_primary) *ant_primary = rx->cfg.ant_sel;
    if (ant_secondary) *ant_secondary = rx->ant_sel2;
    return 1;
}

int ofdm_rx_dual_enabled(const ofdm_rx_t *rx, uint8_t fmt)
{
    if (!rx || fmt != 4u) return 0; /* FIQ1_FMT_IQ8X4 */
    if (rx->cfg.ant_sel == OFDM_ANT_AUTO) return 1;
    return rx->cfg.ant_sel >= 0 && rx->cfg.ant_sel <= 3 &&
           rx->ant_sel2 >= 0 && rx->ant_sel2 <= 3 &&
           rx->ant_sel2 != rx->cfg.ant_sel;
}

static inline int8_t clamp_i8(int32_t v)
{
    if (v > 127) return 127;
    if (v < -127) return -127;
    return (int8_t)v;
}

/* Compute interior 4th-moment kurtosis E[|z|^4] / (E[|z|^2])^2 on raw burst samples.
 * Linear Gaussian OFDM has kappa ~= 2.00; PA-saturated OFDM compresses to ~1.22..1.50. */
static float compute_burst_kurtosis(const int8_t *i_raw, const int8_t *q_raw, size_t n_raw,
                                    float *out_mi, float *out_mq, float *out_rms)
{
    /* The preamble has a lower kurtosis than data. In a frame of a few symbols it would pass for a compressed amplifier. */
    if (n_raw < 4096u) {
        if (out_mi) *out_mi = 0.0f;
        if (out_mq) *out_mq = 0.0f;
        if (out_rms) *out_rms = 1.0f;
        return 2.0f;
    }
    /* 16-QAM burst-interior kurtosis mask: squelch pre-roll is ~160 samples, and post-roll
     * can be up to ~128 samples; skipping 256 samples on each side isolates pure payload OFDM
     * symbols (so live_mcs4 noise tails never dilute kappa from ~1.22 to ~1.40). */
    const size_t s0 = 256u;
    const size_t s1 = n_raw - 256u;
    const size_t cnt = s1 - s0;
    double si = 0.0, sq = 0.0;
    for (size_t n = s0; n < s1; n++) {
        si += (double)i_raw[n];
        sq += (double)q_raw[n];
    }
    const double mi = si / (double)cnt;
    const double mq = sq / (double)cnt;
    double m2 = 0.0, m4 = 0.0;
    for (size_t n = s0; n < s1; n++) {
        double zr = (double)i_raw[n] - mi;
        double zq = (double)q_raw[n] - mq;
        double p2 = zr * zr + zq * zq;
        m2 += p2;
        m4 += p2 * p2;
    }
    m2 /= (double)cnt;
    m4 /= (double)cnt;
    if (out_mi) *out_mi = (float)mi;
    if (out_mq) *out_mq = (float)mq;
    if (out_rms) *out_rms = (float)(m2 > 1e-6 ? sqrt(m2) : 1.0);
    if (m2 < 16.0) return 2.0f; /* near noise floor: do not trigger PA post-distortion */
    return (float)(m4 / (m2 * m2));
}

/* Kurtosis-gated memoryless AM-AM + AM-PM post-distorter + CFO pre-shift at 15.36 MS/s.
 * Uses the existing Q15 sin/cos LUT so zero libm trig calls happen inside the sample loop. */
static void apply_pa_postdistort(ofdm_rx_t *rx, const int8_t *i_raw, const int8_t *q_raw,
                                 size_t n_raw, int32_t shift_hz, float kappa,
                                 float mi, float mq, float rms)
{
    /* 16-QAM PA post-distorter: on real Mario AIO captures, interior kurtosis is ~1.22..1.26
     * (live_mcs3) and ~1.22..1.23 (live_mcs4 with interior-only mask; pre/post noise pushes
     * unmasked kurtosis to ~1.40). Tightening full-strength knee to 1.50 avoids under-correcting
     * compressed bursts while leaving linear OFDM (kappa ~= 2.00) 100% untouched. */
    float alpha = (1.72f - kappa) / 0.36f;
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    if (rms < 1.0f) rms = 1.0f;
    const float inv_rms = 1.0f / rms;
    const float am_pm_k = alpha * (50.0f / 360.0f) * (float)OFDM_TRIG_LUT_N;
    const int16_t *sin_t = ofdm_tbl_sin_q15();
    const int16_t *cos_t = ofdm_tbl_cos_q15();
    const int32_t inc_q22 = (shift_hz != 0)
        ? (int32_t)lrint((double)shift_hz * (double)(1 << 22) / (double)OFDM_SAMPLE_RATE_IN)
        : 0;
    const uint32_t step = (uint32_t)inc_q22;

    /* Map expected expanded peak (~1.45 * g_max * rms) smoothly onto 112 (safe inside int8). */
    const float r_max_est = 1.55f;
    const float g_max_est = (1.0f - alpha) + alpha * r_max_est;
    /* Compute interior rms/peak across active burst only (excluding zero/noise margins). */
    const float out_scale = 112.0f / (rms * r_max_est * g_max_est);

    uint32_t ph = 0u;
    for (size_t n = 0; n < n_raw; n++) {
        float zr = (float)i_raw[n] - mi;
        float zq = (float)q_raw[n] - mq;
        float r = sqrtf(zr * zr + zq * zq) * inv_rms;
        float rc = (r > 2.2f) ? 2.2f : r;
        float g = ((1.0f - alpha) + alpha * rc) * out_scale;
        zr *= g;
        zq *= g;
        /* Combined rotation: exp(j * (-shift_hz*2pi*n/fs + am_pm*(rc - 1))) */
        int32_t cfo_idx = (int32_t)(ph >> 12);
        int32_t pm_idx = (int32_t)lrintf(am_pm_k * (rc - 1.0f));
        unsigned idx = (unsigned)((pm_idx - cfo_idx) & (int32_t)(OFDM_TRIG_LUT_N - 1u));
        float c = (float)cos_t[idx] * (1.0f / 32767.0f);
        float s = (float)sin_t[idx] * (1.0f / 32767.0f);
        rx->pre_shift_i[n] = clamp_i8((int32_t)lrintf(zr * c - zq * s));
        rx->pre_shift_q[n] = clamp_i8((int32_t)lrintf(zr * s + zq * c));
        ph += step;
    }
    memset(rx->pre_shift_i + n_raw, 0, 32u);
    memset(rx->pre_shift_q + n_raw, 0, 32u);
}

/* Remove per-burst DC mean and optionally apply coarse CFO pre-shift at 15.36 MS/s
 * BEFORE the polyphase LPF resampler so large LO offsets (e.g., -545 kHz on Sparrow2)
 * do not suffer edge attenuation or aliasing. Zero allocations. */
static void prepare_burst_raw(ofdm_rx_t *rx, const int8_t *i_raw, const int8_t *q_raw,
                              size_t n_raw, int32_t shift_hz)
{
    int64_t si = 0, sq = 0;
    int32_t raw_max = 1;
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    size_t m = 0;
    int32x4_t acc_i = vdupq_n_s32(0);
    int32x4_t acc_q = vdupq_n_s32(0);
    uint8x16_t vmax8 = vdupq_n_u8(1);
    for (; m + 16 <= n_raw; m += 16) {
        int8x16_t xi = vld1q_s8(i_raw + m);
        int8x16_t xq = vld1q_s8(q_raw + m);
        acc_i = vpadalq_s16(acc_i, vpaddlq_s8(xi));
        acc_q = vpadalq_s16(acc_q, vpaddlq_s8(xq));
        vmax8 = vmaxq_u8(vmax8, vmaxq_u8(vreinterpretq_u8_s8(vqabsq_s8(xi)),
                                         vreinterpretq_u8_s8(vqabsq_s8(xq))));
    }
    si = vaddlvq_s32(acc_i);
    sq = vaddlvq_s32(acc_q);
    raw_max = (int32_t)vmaxvq_u8(vmax8);
    for (; m < n_raw; m++) {
        int32_t iv = i_raw[m], qv = q_raw[m];
        si += iv;
        sq += qv;
        int32_t ai = iv < 0 ? -iv : iv;
        int32_t aq = qv < 0 ? -qv : qv;
        if (ai > raw_max) raw_max = ai;
        if (aq > raw_max) raw_max = aq;
    }
#else
    for (size_t n = 0; n < n_raw; n++) {
        int32_t iv = i_raw[n], qv = q_raw[n];
        si += iv;
        sq += qv;
        int32_t ai = iv < 0 ? -iv : iv;
        int32_t aq = qv < 0 ? -qv : qv;
        if (ai > raw_max) raw_max = ai;
        if (aq > raw_max) raw_max = aq;
    }
#endif
    int32_t mi = (int32_t)lrint((double)si / (double)n_raw);
    int32_t mq = (int32_t)lrint((double)sq / (double)n_raw);
    int32_t dc_abs = (mi < 0 ? -mi : mi) > (mq < 0 ? -mq : mq)
                         ? (mi < 0 ? -mi : mi)
                         : (mq < 0 ? -mq : mq);
    int32_t peak = raw_max + dc_abs;
    if (peak < 1) peak = 1;

    int in_sh = 0;
    while (in_sh < 3 && (peak << (in_sh + 1)) <= 120) in_sh++;
    if (shift_hz == 0) {
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
        int16x8_t vmi = vdupq_n_s16((int16_t)mi);
        int16x8_t vmq = vdupq_n_s16((int16_t)mq);
        int16x8_t vsh = vdupq_n_s16((int16_t)in_sh);
        int8x16_t vmin = vdupq_n_s8(-127);
        int8x16_t vmax = vdupq_n_s8(127);
        size_t n = 0;
        for (; n + 16 <= n_raw; n += 16) {
            int8x16_t xi = vld1q_s8(i_raw + n);
            int8x16_t xq = vld1q_s8(q_raw + n);
            int16x8_t ilo = vshlq_s16(vsubq_s16(vmovl_s8(vget_low_s8(xi)), vmi), vsh);
            int16x8_t ihi = vshlq_s16(vsubq_s16(vmovl_high_s8(xi), vmi), vsh);
            int16x8_t qlo = vshlq_s16(vsubq_s16(vmovl_s8(vget_low_s8(xq)), vmq), vsh);
            int16x8_t qhi = vshlq_s16(vsubq_s16(vmovl_high_s8(xq), vmq), vsh);
            int8x16_t oi = vcombine_s8(vqmovn_s16(ilo), vqmovn_s16(ihi));
            int8x16_t oq = vcombine_s8(vqmovn_s16(qlo), vqmovn_s16(qhi));
            vst1q_s8(rx->pre_shift_i + n, vminq_s8(vmaxq_s8(oi, vmin), vmax));
            vst1q_s8(rx->pre_shift_q + n, vminq_s8(vmaxq_s8(oq, vmin), vmax));
        }
        for (; n < n_raw; n++) {
            rx->pre_shift_i[n] = clamp_i8((int32_t)((uint32_t)((int32_t)i_raw[n] - mi) << in_sh));
            rx->pre_shift_q[n] = clamp_i8((int32_t)((uint32_t)((int32_t)q_raw[n] - mq) << in_sh));
        }
#else
        for (size_t n = 0; n < n_raw; n++) {
            rx->pre_shift_i[n] = clamp_i8((int32_t)((uint32_t)((int32_t)i_raw[n] - mi) << in_sh));
            rx->pre_shift_q[n] = clamp_i8((int32_t)((uint32_t)((int32_t)q_raw[n] - mq) << in_sh));
        }
#endif
    } else {
        const int16_t *sin_t = ofdm_tbl_sin_q15();
        const int16_t *cos_t = ofdm_tbl_cos_q15();
        int32_t inc_q22 = (int32_t)lrint((double)shift_hz * (double)(1 << 22) /
                                         (double)OFDM_SAMPLE_RATE_IN);
        uint32_t ph = 0u;
        const uint32_t step = (uint32_t)inc_q22;
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
        /* 8-lane Q15 phasor recurrence with 1/sqrt(2) baked into the anchor every 64 samples. */
        const unsigned step8_idx = ((step << 3) >> 12) & (OFDM_TRIG_LUT_N - 1u);
        const int16x8_t sr8 = vdupq_n_s16(cos_t[step8_idx]);
        const int16x8_t si8 = vdupq_n_s16((int16_t)(-sin_t[step8_idx]));
        const int16x8_t z16 = vdupq_n_s16(0);
        const int16x8_t vmi = vdupq_n_s16((int16_t)mi);
        const int16x8_t vmq = vdupq_n_s16((int16_t)mq);
        const int16x8_t vrsh = vdupq_n_s16((int16_t)(in_sh - 7));
        const int8x8_t vmin8 = vdup_n_s8(-127);
        const int8x8_t vmax8 = vdup_n_s8(127);
        const int16x8_t vinv_s2 = vdupq_n_s16(23170); /* 1/sqrt(2) in Q15 */

        int16x8_t vr = z16, vi = z16;
        size_t n = 0;
        for (; n + 8 <= n_raw; n += 8) {
            if ((n & 63u) == 0u) {
                int16_t ar0[8], ai0[8];
                uint32_t p = ph;
                for (int k = 0; k < 8; k++) {
                    unsigned idx = (p >> 12) & (OFDM_TRIG_LUT_N - 1u);
                    ar0[k] = cos_t[idx];
                    ai0[k] = (int16_t)(-sin_t[idx]);
                    p += step;
                }
                vr = vqrdmulhq_s16(vld1q_s16(ar0), vinv_s2);
                vi = vqrdmulhq_s16(vld1q_s16(ai0), vinv_s2);
            } else {
                int16x8_t nr = vqrdmlshq_s16(vqrdmlahq_s16(z16, vr, sr8), vi, si8);
                int16x8_t ni = vqrdmlahq_s16(vqrdmlahq_s16(z16, vr, si8), vi, sr8);
                vr = nr;
                vi = ni;
            }
            /* Note: (ar * c - ai * s) in int8*Q15. Widen by << 7 (safe: |ar|<=255 -> <=32640),
             * then vqrdmlah yields (ar*c/sqrt2)>>8; vrshl by (in_sh - 7) yields 2^in_sh / sqrt(2). */
            int16x8_t ar = vshlq_n_s16(vsubq_s16(vmovl_s8(vld1_s8(i_raw + n)), vmi), 7);
            int16x8_t ai = vshlq_n_s16(vsubq_s16(vmovl_s8(vld1_s8(q_raw + n)), vmq), 7);
            int16x8_t rr = vrshlq_s16(vqrdmlshq_s16(vqrdmlahq_s16(z16, ar, vr), ai, vi), vrsh);
            int16x8_t ii = vrshlq_s16(vqrdmlahq_s16(vqrdmlahq_s16(z16, ar, vi), ai, vr), vrsh);
            int8x8_t or8 = vmin_s8(vmax_s8(vqmovn_s16(rr), vmin8), vmax8);
            int8x8_t oi8 = vmin_s8(vmax_s8(vqmovn_s16(ii), vmin8), vmax8);
            vst1_s8(rx->pre_shift_i + n, or8);
            vst1_s8(rx->pre_shift_q + n, oi8);
            ph += (step << 3);
        }
        const int rsh = 30 - in_sh;
        const int64_t rnd = 1LL << (rsh - 1);
        for (; n < n_raw; n++) {
            unsigned idx = (ph >> 12) & (OFDM_TRIG_LUT_N - 1u);
            int32_t c = (int32_t)cos_t[idx];
            int32_t s = -(int32_t)sin_t[idx];
            int32_t ar = (int32_t)i_raw[n] - mi;
            int32_t ai = (int32_t)q_raw[n] - mq;
            int32_t rr = (int32_t)((((int64_t)(ar * c - ai * s)) * 23170LL + rnd) >> rsh);
            int32_t ii = (int32_t)((((int64_t)(ar * s + ai * c)) * 23170LL + rnd) >> rsh);
            rx->pre_shift_i[n] = clamp_i8(rr);
            rx->pre_shift_q[n] = clamp_i8(ii);
            ph += step;
        }
#else
        const int rsh = 30 - in_sh;
        const int64_t rnd = 1LL << (rsh - 1);
        for (size_t n = 0; n < n_raw; n++) {
            unsigned idx = (ph >> 12) & (OFDM_TRIG_LUT_N - 1u);
            int32_t c = (int32_t)cos_t[idx];
            int32_t s = -(int32_t)sin_t[idx];
            int32_t ar = (int32_t)i_raw[n] - mi;
            int32_t ai = (int32_t)q_raw[n] - mq;
            /* Scale by 2^in_sh / sqrt(2) so quiet bursts keep SNR and loud ones never clip. */
            int32_t rr = (int32_t)((((int64_t)(ar * c - ai * s)) * 23170LL + rnd) >> rsh);
            int32_t ii = (int32_t)((((int64_t)(ar * s + ai * c)) * 23170LL + rnd) >> rsh);
            rx->pre_shift_i[n] = clamp_i8(rr);
            rx->pre_shift_q[n] = clamp_i8(ii);
            ph += step;
        }
#endif
    }
    memset(rx->pre_shift_i + n_raw, 0, 32u);
    memset(rx->pre_shift_q + n_raw, 0, 32u);
}

/* A frame counts once, however many antennas or corrections were tried: the counters go back to those of the attempt that stands. Second
 * decodings with a better channel, done or left out under load, are work and are counted in every attempt. */
static void roll_back(ofdm_rx_t *rx, const ofdm_stage_stats_t *to)
{
    const uint64_t done = rx->stats.hdd_retries, left_out = rx->stats.hdd_skipped;
    rx->stats = *to;
    rx->stats.hdd_retries = done;
    rx->stats.hdd_skipped = left_out;
}

/* Stage B+C+D+E for one antenna: prepares, resamples and demodulates into rx->psdu.
 * Does not touch FCS/MAC counters or invoke on_mpdu so a diversity retry can decide. */
static int decode_burst_core(ofdm_rx_t *rx, const int8_t *i_raw, const int8_t *q_raw,
                             size_t n_raw, ofdm_pkt_meta_t *meta_out, int *fcs_ok_out,
                             int defer_hdd)
{
    rx->defer_hdd = defer_hdd;
    /* Clear stale sync/demod state before any early return (short resample / retry): the
     * diversity/MRC retry must never reuse previous-burst state for this burst. */
    rx->last_sync_valid = 0;
    rx->last_snr_db_x10 = 0;
    rx->last_sync_n = 0;
    rx->last_htsig_mcs = OFDM_MCS_NONE;
    rx->used_pa_postdist = 0;
    const ofdm_stage_stats_t saved_stats = rx->stats;
    int32_t pre_shift_hz = (rx->have_tracked_cfo &&
                            (rx->tracked_cfo_hz > 100000 || rx->tracked_cfo_hz < -100000))
                               ? rx->tracked_cfo_hz
                               : 0;

    float k_mi = 0.0f, k_mq = 0.0f, k_rms = 1.0f;
    float kappa = 2.0f;
    int have_kurtosis = 0;
    if (rx->last_mcs == OFDM_MCS_NONE || ofdm_mcs_is_qam(rx->last_mcs)) {
        kappa = compute_burst_kurtosis(i_raw, q_raw, n_raw, &k_mi, &k_mq, &k_rms);
        have_kurtosis = 1;
        rx->last_kurtosis = kappa;
        rx->last_pa_compressed = (kappa > 0.5f && kappa < 1.55f) ? 1u : 0u;
    } else {
        rx->last_kurtosis = 2.0f;
        rx->last_pa_compressed = 0u;
    }
    int use_pa_post = (ofdm_mcs_is_qam(rx->last_mcs) && rx->last_pa_compressed);

    ofdm_pkt_meta_t meta;
    int sync_rc = -1;
    int did_retry = 0;

    for (int attempt = 0; attempt < 3; attempt++) {
        const uint64_t t_res = ofdm_now_ns();
        if (use_pa_post) {
            apply_pa_postdistort(rx, i_raw, q_raw, n_raw, pre_shift_hz, kappa,
                                 k_mi, k_mq, k_rms);
            rx->used_pa_postdist = 1u;
        } else {
            prepare_burst_raw(rx, i_raw, q_raw, n_raw, pre_shift_hz);
            rx->used_pa_postdist = 0u;
        }
        rx->last_pre_shift_hz = pre_shift_hz;
        size_t n_10m = ofdm_resample_1536_to_1000(rx->pre_shift_i, rx->pre_shift_q, n_raw,
                                                  rx->sig_re, rx->sig_im, OFDM_MAX_BURST_10M);
        rx->stats.ns_resample += ofdm_now_ns() - t_res;
        if (n_10m < 560u) { rx->defer_hdd = 0; return -1; }

        uint64_t prev_lsig_ok = rx->stats.lsig_ok;
        sync_rc = ofdm_sync_and_demod(rx, n_10m, &meta);
        if (rx->last_htsig_mcs != OFDM_MCS_NONE) {
            rx->last_mcs = rx->last_htsig_mcs;
        }

        if (rx->stats.lsig_ok > prev_lsig_ok) {
            int32_t total_cfo = pre_shift_hz + meta.cfo_hz;
            /* One-time Burst #1 retry if discovery revealed a large uncentered LO offset. */
            if (!did_retry && pre_shift_hz == 0 &&
                (total_cfo > 150000 || total_cfo < -150000) &&
                (sync_rc != 0 || !ofdm_check_fcs32(rx->psdu, meta.psdu_len))) {
                rx->tracked_cfo_hz = total_cfo;
                rx->have_tracked_cfo = 1;
                rx->cfo_miss_streak = 0;
                roll_back(rx, &saved_stats);
                pre_shift_hz = total_cfo;
                if (!have_kurtosis && ofdm_mcs_is_qam(rx->last_mcs)) {
                    kappa = compute_burst_kurtosis(i_raw, q_raw, n_raw, &k_mi, &k_mq, &k_rms);
                    have_kurtosis = 1;
                    rx->last_kurtosis = kappa;
                    rx->last_pa_compressed = (kappa > 0.5f && kappa < 1.55f) ? 1u : 0u;
                }
                if (ofdm_mcs_is_qam(rx->last_mcs) && rx->last_pa_compressed) use_pa_post = 1;
                did_retry = 1;
                continue;
            }
            if (rx->have_tracked_cfo && !did_retry) {
                rx->tracked_cfo_hz = (int32_t)(((int64_t)rx->tracked_cfo_hz * 7 + total_cfo) / 8);
            } else {
                rx->tracked_cfo_hz = total_cfo;
            }
            rx->have_tracked_cfo = 1;
            rx->cfo_miss_streak = 0;
            meta.cfo_hz = total_cfo;
            /* One-time bootstrap retry when Burst #0 (or an MCS transition) reveals PA-compressed 16-QAM. */
            if (!have_kurtosis && ofdm_mcs_is_qam(rx->last_mcs)) {
                kappa = compute_burst_kurtosis(i_raw, q_raw, n_raw, &k_mi, &k_mq, &k_rms);
                have_kurtosis = 1;
                rx->last_kurtosis = kappa;
                rx->last_pa_compressed = (kappa > 0.5f && kappa < 1.55f) ? 1u : 0u;
            }
            if (!use_pa_post && ofdm_mcs_is_qam(rx->last_mcs) && rx->last_pa_compressed &&
                (sync_rc != 0 || !ofdm_check_fcs32(rx->psdu, meta.psdu_len))) {
                roll_back(rx, &saved_stats);
                use_pa_post = 1;
                did_retry = 1;
                continue;
            }
        } else if (sync_rc != 0) {
            rx->cfo_miss_streak++;
            if (rx->have_tracked_cfo && rx->cfo_miss_streak >= 16u) {
                rx->have_tracked_cfo = 0;
                rx->tracked_cfo_hz = 0;
                rx->cfo_miss_streak = 0;
            }
        }
        break;
    }

    rx->defer_hdd = 0;
    if (sync_rc != 0) return -1;
    *meta_out = meta;
    *fcs_ok_out = ofdm_check_fcs32(rx->psdu, meta.psdu_len);
    return 0;
}

static void publish_mpdu(ofdm_rx_t *rx, const uint8_t *psdu, size_t len,
                         ofdm_pkt_meta_t *meta, uint8_t ant_used, int fcs_ok)
{
    meta->ant_used = ant_used;
    meta->mac_matched = 0;
    if (rx->cfg.sample_rate) meta->cfo_hz = (int32_t)((int64_t)meta->cfo_hz * rx->cfg.sample_rate / OFDM_SAMPLE_RATE_IN);
    if (fcs_ok) {
        rx->stats.fcs_ok++;
        rx->stats.pkts_mac_ok++;
    } else {
        rx->stats.fcs_bad++;
    }
    if (fcs_ok && rx->cfg.on_mpdu) {
        rx->cfg.on_mpdu(psdu, len, meta, rx->cfg.user);
    }
}

/* Retry-only coherent 2-antenna MRC fast path: the primary's validated L-LTF timing + common
 * CFO already derotated sig_re/im, so only the secondary antenna is resampled/derotated and
 * both are combined per subcarrier with noise-weighted exact widening multiplies. A burst
 * whose primary could not sync is left to the cheap secondary-only fallback. */
static int decode_burst_mrc(ofdm_rx_t *rx,
                            const int8_t *i1, const int8_t *q1,
                            const int8_t *i2, const int8_t *q2,
                            size_t n_raw, int primary_lsig_ok,
                            ofdm_pkt_meta_t *meta_out, int *fcs_ok_out)
{
    (void)i1; (void)q1;
    if (!rx || !i2 || !q2 || n_raw < 640u) return -2;
    if (!rx->last_sync_valid || rx->last_sync_n < 560u) return -2;

    const uint64_t t_res = ofdm_now_ns();
    const int32_t ps = rx->last_pre_shift_hz;
    if (rx->used_pa_postdist) {
        float k_mi = 0.0f, k_mq = 0.0f, k_rms = 1.0f;
        float kappa = compute_burst_kurtosis(i2, q2, n_raw, &k_mi, &k_mq, &k_rms);
        apply_pa_postdistort(rx, i2, q2, n_raw, ps, kappa, k_mi, k_mq, k_rms);
    } else {
        prepare_burst_raw(rx, i2, q2, n_raw, ps);
    }
    size_t n2 = ofdm_resample_1536_to_1000(rx->pre_shift_i, rx->pre_shift_q, n_raw,
                                           rx->sig2_re, rx->sig2_im, OFDM_MAX_BURST_10M);
    if (n2 >= 560u) {
        ofdm_nco_derotate_q15(rx->sig2_re, rx->sig2_im, rx->sig2_re, rx->sig2_im,
                              n2, 0, rx->last_inc_total_q22);
    }
    rx->stats.ns_resample += ofdm_now_ns() - t_res;
    if (n2 < 560u) return -1;

    ofdm_mrc_sig_t sigs;
    memset(&sigs, 0, sizeof(sigs));
    sigs.n_ants = 2u;
    sigs.re[0] = rx->sig_re;  sigs.im[0] = rx->sig_im;  sigs.n[0] = rx->last_sync_n;
    sigs.ant_id[0] = 0u;
    sigs.re[1] = rx->sig2_re; sigs.im[1] = rx->sig2_im; sigs.n[1] = n2;
    sigs.ant_id[1] = 1u;
    sigs.pre_synced = 1;
    sigs.synced_t_ltf1 = rx->last_t_ltf1;

    ofdm_pkt_meta_t meta;
    uint64_t prev_lsig_ok = rx->stats.lsig_ok;
    int sync_rc = ofdm_sync_and_demod_mrc(rx, &sigs, &meta);
    /* -2 means the MRC path was not applicable (truncated/unusable burst length): do not
     * count it as a coherent retry attempt. */
    if (sync_rc == -2) return -2;
    int32_t total_cfo = ps + rx->last_cfo_hz;
    if (rx->stats.lsig_ok > prev_lsig_ok && !primary_lsig_ok) {
        /* Primary failed before L-SIG but MRC recovered it: adapt the CFO tracker. */
        if (rx->have_tracked_cfo) {
            rx->tracked_cfo_hz = (int32_t)(((int64_t)rx->tracked_cfo_hz * 7 + total_cfo) / 8);
        } else {
            rx->tracked_cfo_hz = total_cfo;
        }
        rx->have_tracked_cfo = 1;
        rx->cfo_miss_streak = 0;
    }
    meta.cfo_hz = total_cfo;
    rx->stats.mrc_fast_retries++;
    if (sync_rc != 0) return -1;
    *meta_out = meta;
    *fcs_ok_out = ofdm_check_fcs32(rx->psdu, meta.psdu_len);
    return 0;
}

static int decode_frame(ofdm_rx_t *rx, const int8_t *i_raw, const int8_t *q_raw,
                        size_t n_raw, uint8_t ant_used)
{
    if (!rx || !i_raw || !q_raw || n_raw < 640u) return -1;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    ofdm_pkt_meta_t meta;
    int fcs_ok = 0;
    if (decode_burst_core(rx, i_raw, q_raw, n_raw, &meta, &fcs_ok, 0) != 0) return -1;
    publish_mpdu(rx, rx->psdu, meta.psdu_len, &meta, ant_used, fcs_ok);
    return 0;
}

static int decode_frame_div(ofdm_rx_t *rx,
                            const int8_t *i1, const int8_t *q1,
                            const int8_t *i2, const int8_t *q2,
                            size_t n_raw, uint8_t ant1, uint8_t ant2)
{
    if (!rx || !i1 || !q1 || n_raw < 640u) return -1;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    if (!i2 || !q2 || ant2 == ant1) return decode_frame(rx, i1, q1, n_raw, ant1);

    const ofdm_stage_stats_t pre = rx->stats;
    ofdm_pkt_meta_t m1;
    int fcs1 = 0;
    /* Primary fast path first; zero extra work on clean bursts. On PA-compressed 16-QAM
     * streams (where TX distortion is ~99% correlated across antennas), let primary run
     * its H_dd + DD-CPE pass immediately; otherwise defer H_dd so weak links go straight
     * to coherent 2-ant MRC. */
    const int defer1 = (ofdm_mcs_is_qam(rx->last_mcs) && rx->last_pa_compressed) ? 0 : 1;
    int rc1 = decode_burst_core(rx, i1, q1, n_raw, &m1, &fcs1, defer1);

    if (rc1 == 0 && fcs1) {
        publish_mpdu(rx, rx->psdu, m1.psdu_len, &m1, ant1, 1);
        return 0;
    }

    /* CPU-load guard: when worker queue exceeds high-water mark, skip expensive MRC and
     * secondary-antenna retries to avoid ring_drop and multi-second latency spirals. */
    if (rx->retry_budget_disabled) {
        rx->stats.mrc_skipped++;
        if (rc1 == 0) {
            publish_mpdu(rx, rx->psdu, m1.psdu_len, &m1, ant1, 0);
            return 0;
        }
        return -1;
    }

    const ofdm_stage_stats_t post1 = rx->stats;
    uint8_t psdu1[OFDM_MAX_PSDU_BYTES + 16];
    const size_t len1 = (rc1 == 0) ? m1.psdu_len : 0u;
    if (len1) memcpy(psdu1, rx->psdu, len1);
    const uint64_t d1_res = post1.ns_resample - pre.ns_resample;
    const uint64_t d1_fft = post1.ns_fft_eq - pre.ns_fft_eq;
    const uint64_t d1_vit = post1.ns_viterbi - pre.ns_viterbi;

    /* Retry only after primary failure. Coherent 2-antenna MRC is engaged on noise-limited
     * bursts (< 19 dB estimated at the primary); clean high-SNR bursts fall through to the
     * cheaper secondary-only retry, keeping clean-capture CPU overhead near zero. */
    const int primary_lsig_ok = (post1.lsig_ok > pre.lsig_ok);
    const int mrc_eligible = (rx->last_sync_valid && rx->last_snr_db_x10 > 0 &&
                              rx->last_snr_db_x10 < ofdm_clean_snr_x10(rx->last_htsig_mcs));
    roll_back(rx, &pre);
    ofdm_pkt_meta_t mm;
    int fcs_m = 0;
    int rcm = -2;
    if (mrc_eligible) {
        rcm = decode_burst_mrc(rx, i1, q1, i2, q2, n_raw, primary_lsig_ok, &mm, &fcs_m);
    }
    const int mrc_attempted = (mrc_eligible && rcm != -2);
    const uint64_t dm_mrc_fast = rx->stats.mrc_fast_retries - pre.mrc_fast_retries;
    const ofdm_stage_stats_t postm = rx->stats;
    const uint64_t dm_res = postm.ns_resample - pre.ns_resample;
    const uint64_t dm_fft = postm.ns_fft_eq - pre.ns_fft_eq;
    const uint64_t dm_vit = postm.ns_viterbi - pre.ns_viterbi;

    if (rcm == 0 && fcs_m) {
        roll_back(rx, &postm);
        rx->stats.ns_resample += d1_res;
        rx->stats.ns_fft_eq += d1_fft;
        rx->stats.ns_viterbi += d1_vit;
        rx->stats.ant_retries++;
        rx->stats.ant_recovered++;
        if (mrc_attempted) {
            rx->stats.mrc_retries++;
            rx->stats.mrc_recovered++;
        }
        if (postm.hdd_retries > post1.hdd_retries) rx->stats.mrc_hdd_recovered++;
        if (rx->cfg.ant_shared) {
            atomic_store_explicit(&rx->cfg.ant_shared->swap_pair, 1, memory_order_relaxed);
        } else {
            rx->auto_pair_a1 = (int)ant2;
            rx->auto_pair_a2 = (int)ant1;
            rx->auto_pair_valid = 1;
        }
        publish_mpdu(rx, rx->psdu, mm.psdu_len, &mm, ant1, 1);
        return 0;
    }

    uint8_t psdu_m[OFDM_MAX_PSDU_BYTES + 16];
    size_t len_m = 0u;
    if (rcm == 0 && !fcs_m && mm.psdu_len > 0 && mm.psdu_len <= sizeof(psdu_m)) {
        len_m = mm.psdu_len;
        memcpy(psdu_m, rx->psdu, len_m);
    }

    /* MRC did not produce a clean FCS: fall back to secondary-only decode (allowing H_dd on
     * high-SNR bursts where MRC was bypassed). Under Tier 1 CPU guard, skip this redundant
     * 3rd decode after an attempted coherent MRC retry. */
    const int skip_sec_fallback = (mrc_attempted && rx->hdd_budget_disabled);
    ofdm_pkt_meta_t m2;
    memset(&m2, 0, sizeof(m2));
    int fcs2 = 0;
    int rc2 = -1;
    ofdm_stage_stats_t post2 = pre;
    uint64_t d2_res = 0, d2_fft = 0, d2_vit = 0;
    if (!skip_sec_fallback) {
        roll_back(rx, &pre);
        rc2 = decode_burst_core(rx, i2, q2, n_raw, &m2, &fcs2, 0);
        post2 = rx->stats;
        d2_res = post2.ns_resample - pre.ns_resample;
        d2_fft = post2.ns_fft_eq - pre.ns_fft_eq;
        d2_vit = post2.ns_viterbi - pre.ns_viterbi;
    }

    if (rc2 == 0 && fcs2) {
        roll_back(rx, &post2);
        rx->stats.mrc_fast_retries += dm_mrc_fast;
        rx->stats.ns_resample += d1_res + dm_res;
        rx->stats.ns_fft_eq += d1_fft + dm_fft;
        rx->stats.ns_viterbi += d1_vit + dm_vit;
        rx->stats.ant_retries++;
        rx->stats.ant_recovered++;
        if (mrc_attempted) rx->stats.mrc_retries++;
        if (rx->cfg.ant_shared) {
            atomic_store_explicit(&rx->cfg.ant_shared->swap_pair, 1, memory_order_relaxed);
        } else {
            rx->auto_pair_a1 = (int)ant2;
            rx->auto_pair_a2 = (int)ant1;
            rx->auto_pair_valid = 1;
        }
        publish_mpdu(rx, rx->psdu, m2.psdu_len, &m2, ant2, 1);
        return 0;
    }

    if (rc1 == 0 || rcm == 0 || rc2 == 0) {
        const uint8_t *base_psdu = (rc1 == 0) ? psdu1 : (rc2 == 0) ? rx->psdu : psdu_m;
        size_t base_len = (rc1 == 0) ? len1 : (rc2 == 0) ? m2.psdu_len : len_m;
        ofdm_pkt_meta_t base_meta = (rc1 == 0) ? m1 : (rc2 == 0) ? m2 : mm;
        uint8_t base_ant = (rc1 == 0) ? ant1 : (rc2 == 0) ? ant2 : ant1;
        if (rc1 == 0) {
            roll_back(rx, &post1);
            rx->stats.mrc_fast_retries += dm_mrc_fast;
            rx->stats.ant_retries++;
            if (mrc_attempted) rx->stats.mrc_retries++;
            rx->stats.ns_resample += d2_res + dm_res;
            rx->stats.ns_fft_eq += d2_fft + dm_fft;
            rx->stats.ns_viterbi += d2_vit + dm_vit;
        } else if (rc2 == 0) {
            roll_back(rx, &post2);
            rx->stats.mrc_fast_retries += dm_mrc_fast;
            rx->stats.ant_retries++;
            if (mrc_attempted) rx->stats.mrc_retries++;
            rx->stats.ns_resample += d1_res + dm_res;
            rx->stats.ns_fft_eq += d1_fft + dm_fft;
            rx->stats.ns_viterbi += d1_vit + dm_vit;
        } else {
            roll_back(rx, &postm);
            rx->stats.mrc_fast_retries += dm_mrc_fast;
            rx->stats.ant_retries++;
            if (mrc_attempted) rx->stats.mrc_retries++;
            rx->stats.ns_resample += d1_res + d2_res;
            rx->stats.ns_fft_eq += d1_fft + d2_fft;
            rx->stats.ns_viterbi += d1_vit + d2_vit;
        }
        if (base_len > 0) {
            publish_mpdu(rx, base_psdu, base_len, &base_meta, base_ant, 0);
        }
        return 0;
    }
    roll_back(rx, &post2);
    rx->stats.mrc_fast_retries += dm_mrc_fast;
    rx->stats.ant_retries++;
    if (mrc_attempted) rx->stats.mrc_retries++;
    rx->stats.ns_resample += d1_res + dm_res;
    rx->stats.ns_fft_eq += d1_fft + dm_fft;
    rx->stats.ns_viterbi += d1_vit + dm_vit;
    return -1;
}

static uint32_t extract_ant_from_iq8x4(const int8_t *raw_iq8x4, size_t n_raw, uint8_t ant,
                                        int8_t *out_i, int8_t *out_q)
{
    const uint8_t a = (uint8_t)(ant & 3u);
    uint32_t peak = 0u;
#if defined(__ARM_NEON)
    size_t i = 0;
    uint8x16_t vmax8 = vdupq_n_u8(0);
    for (; i + 16u <= n_raw; i += 16u) {
        int16x8x4_t v0 = vld4q_s16((const int16_t *)(raw_iq8x4 + i * 8u));
        int16x8x4_t v1 = vld4q_s16((const int16_t *)(raw_iq8x4 + (i + 8u) * 8u));
        int8x16_t p0 = vreinterpretq_s8_s16(v0.val[a]);
        int8x16_t p1 = vreinterpretq_s8_s16(v1.val[a]);
        vmax8 = vmaxq_u8(vmax8, vreinterpretq_u8_s8(vqabsq_s8(p0)));
        vmax8 = vmaxq_u8(vmax8, vreinterpretq_u8_s8(vqabsq_s8(p1)));
        vst1q_s8(out_i + i, vuzp1q_s8(p0, p1));
        vst1q_s8(out_q + i, vuzp2q_s8(p0, p1));
    }
    peak = (uint32_t)vmaxvq_u8(vmax8);
    const size_t off = (size_t)(a * 2u);
    for (; i < n_raw; i++) {
        int8_t iv = raw_iq8x4[i * 8u + off];
        int8_t qv = raw_iq8x4[i * 8u + off + 1u];
        out_i[i] = iv;
        out_q[i] = qv;
        uint32_t ai = (uint32_t)(iv < 0 ? -(int32_t)iv : (int32_t)iv);
        uint32_t aq = (uint32_t)(qv < 0 ? -(int32_t)qv : (int32_t)qv);
        uint32_t ap = ai > aq ? ai : aq;
        if (ap > peak) peak = ap;
    }
#else
    const size_t off = (size_t)(a * 2u);
    for (size_t i = 0; i < n_raw; i++) {
        int8_t iv = raw_iq8x4[i * 8u + off];
        int8_t qv = raw_iq8x4[i * 8u + off + 1u];
        out_i[i] = iv;
        out_q[i] = qv;
        uint32_t ai = (uint32_t)(iv < 0 ? -(int32_t)iv : (int32_t)iv);
        uint32_t aq = (uint32_t)(qv < 0 ? -(int32_t)qv : (int32_t)qv);
        uint32_t ap = ai > aq ? ai : aq;
        if (ap > peak) peak = ap;
    }
#endif
    memset(out_i + n_raw, 0, 32u);
    memset(out_q + n_raw, 0, 32u);
    return peak;
}

static int decode_burst_mrc4(ofdm_rx_t *rx, const int8_t *raw_iq8x4, size_t n_raw,
                             uint8_t ant1, uint8_t ant2, int primary_lsig_ok,
                             int *out_have_ant2, ofdm_pkt_meta_t *meta_out, int *fcs_ok_out)
{
    if (out_have_ant2) *out_have_ant2 = 0;
    if (!rx || !raw_iq8x4 || n_raw < 640u) return -2;
    if (!rx->last_sync_valid || rx->last_sync_n < 560u) return -2;

    const uint64_t t_res = ofdm_now_ns();
    const int32_t ps = rx->last_pre_shift_hz;
    const int32_t inc_tot = rx->last_inc_total_q22;

    int16_t *dst_re[3] = { rx->sig2_re, rx->sig3_re, rx->sig4_re };
    int16_t *dst_im[3] = { rx->sig2_im, rx->sig3_im, rx->sig4_im };

    ofdm_mrc_sig_t sigs;
    memset(&sigs, 0, sizeof(sigs));
    sigs.re[0] = rx->sig_re;
    sigs.im[0] = rx->sig_im;
    sigs.n[0] = rx->last_sync_n;
    sigs.ant_id[0] = ant1;
    sigs.pre_synced = 1;
    sigs.synced_t_ltf1 = rx->last_t_ltf1;
    uint8_t na = 1u;

    /* Order: runner-up ant2 first (also cached in burst_i2/q2 for fallback), then remaining 2. */
    uint8_t cands[3];
    int nc = 0;
    if (ant2 <= 3u && ant2 != ant1) cands[nc++] = ant2;
    for (uint8_t a = 0u; a < 4u; a++) {
        if (a != ant1 && a != ant2 && nc < 3) cands[nc++] = a;
    }

    for (int k = 0; k < nc && na < OFDM_MRC_MAX_ANTS; k++) {
        uint8_t a = cands[k];
        int8_t *ti = (a == ant2) ? rx->burst_i2 : rx->scratch_i;
        int8_t *tq = (a == ant2) ? rx->burst_q2 : rx->scratch_q;
        uint32_t pk = extract_ant_from_iq8x4(raw_iq8x4, n_raw, a, ti, tq);
        if (a == ant2 && out_have_ant2) *out_have_ant2 = 1;
        /* Exclude clipped antennas (peak >= 112) so saturated RF never pollutes MRC. */
        if (pk >= 112u && (na >= 2u || k + 1 < nc)) continue;

        if (rx->used_pa_postdist) {
            float k_mi = 0.0f, k_mq = 0.0f, k_rms = 1.0f;
            float kappa = compute_burst_kurtosis(ti, tq, n_raw, &k_mi, &k_mq, &k_rms);
            apply_pa_postdistort(rx, ti, tq, n_raw, ps, kappa, k_mi, k_mq, k_rms);
        } else {
            prepare_burst_raw(rx, ti, tq, n_raw, ps);
        }
        int slot = (int)(na - 1u);
        size_t nk = ofdm_resample_1536_to_1000(rx->pre_shift_i, rx->pre_shift_q, n_raw,
                                               dst_re[slot], dst_im[slot], OFDM_MAX_BURST_10M);
        if (nk < 560u) continue;
        ofdm_nco_derotate_q15(dst_re[slot], dst_im[slot], dst_re[slot], dst_im[slot],
                              nk, 0, inc_tot);
        sigs.re[na] = dst_re[slot];
        sigs.im[na] = dst_im[slot];
        sigs.n[na] = nk;
        sigs.ant_id[na] = a;
        na++;
    }
    rx->stats.ns_resample += ofdm_now_ns() - t_res;
    if (na < 2u) return -2;
    sigs.n_ants = na;

    ofdm_pkt_meta_t meta;
    uint64_t prev_lsig_ok = rx->stats.lsig_ok;
    int sync_rc = ofdm_sync_and_demod_mrc(rx, &sigs, &meta);
    if (sync_rc == -2) return -2;
    int32_t total_cfo = ps + rx->last_cfo_hz;
    if (rx->stats.lsig_ok > prev_lsig_ok && !primary_lsig_ok) {
        if (rx->have_tracked_cfo) {
            rx->tracked_cfo_hz = (int32_t)(((int64_t)rx->tracked_cfo_hz * 7 + total_cfo) / 8);
        } else {
            rx->tracked_cfo_hz = total_cfo;
        }
        rx->have_tracked_cfo = 1;
        rx->cfo_miss_streak = 0;
    }
    meta.cfo_hz = total_cfo;
    rx->stats.mrc_fast_retries++;
    if (sync_rc != 0) return -1;
    *meta_out = meta;
    *fcs_ok_out = ofdm_check_fcs32(rx->psdu, meta.psdu_len);
    return 0;
}

static int decode_frame_div4(ofdm_rx_t *rx,
                             const int8_t *i1, const int8_t *q1,
                             const int8_t *raw_iq8x4, size_t n_raw,
                             uint8_t ant1, uint8_t ant2)
{
    if (!rx || !i1 || !q1 || n_raw < 640u) return -1;
    if (n_raw > OFDM_MAX_BURST_RAW) n_raw = OFDM_MAX_BURST_RAW;
    if (!raw_iq8x4) return decode_frame(rx, i1, q1, n_raw, ant1);

    const ofdm_stage_stats_t pre = rx->stats;
    ofdm_pkt_meta_t m1;
    int fcs1 = 0;
    const int defer1 = (ofdm_mcs_is_qam(rx->last_mcs) && rx->last_pa_compressed) ? 0 : 1;
    int rc1 = decode_burst_core(rx, i1, q1, n_raw, &m1, &fcs1, defer1);

    if (rc1 == 0 && fcs1) {
        publish_mpdu(rx, rx->psdu, m1.psdu_len, &m1, ant1, 1);
        return 0;
    }

    if (rx->retry_budget_disabled) {
        rx->stats.mrc_skipped++;
        if (rc1 == 0) {
            publish_mpdu(rx, rx->psdu, m1.psdu_len, &m1, ant1, 0);
            return 0;
        }
        return -1;
    }

    const ofdm_stage_stats_t post1 = rx->stats;
    uint8_t psdu1[OFDM_MAX_PSDU_BYTES + 16];
    const size_t len1 = (rc1 == 0) ? m1.psdu_len : 0u;
    if (len1) memcpy(psdu1, rx->psdu, len1);
    const uint64_t d1_res = post1.ns_resample - pre.ns_resample;
    const uint64_t d1_fft = post1.ns_fft_eq - pre.ns_fft_eq;
    const uint64_t d1_vit = post1.ns_viterbi - pre.ns_viterbi;

    const int primary_lsig_ok = (post1.lsig_ok > pre.lsig_ok);
    const int mrc_eligible = (rx->last_sync_valid && rx->last_snr_db_x10 > 0 &&
                              rx->last_snr_db_x10 < ofdm_clean_snr_x10(rx->last_htsig_mcs));
    roll_back(rx, &pre);
    ofdm_pkt_meta_t mm;
    int fcs_m = 0;
    int rcm = -2;
    int have_ant2 = 0;
    if (mrc_eligible) {
        rcm = decode_burst_mrc4(rx, raw_iq8x4, n_raw, ant1, ant2, primary_lsig_ok,
                                &have_ant2, &mm, &fcs_m);
    }
    const int mrc_attempted = (mrc_eligible && rcm != -2);
    const uint64_t dm_mrc_fast = rx->stats.mrc_fast_retries - pre.mrc_fast_retries;
    const ofdm_stage_stats_t postm = rx->stats;
    const uint64_t dm_res = postm.ns_resample - pre.ns_resample;
    const uint64_t dm_fft = postm.ns_fft_eq - pre.ns_fft_eq;
    const uint64_t dm_vit = postm.ns_viterbi - pre.ns_viterbi;


    if (rcm == 0 && fcs_m) {
        roll_back(rx, &postm);
        rx->stats.ns_resample += d1_res;
        rx->stats.ns_fft_eq += d1_fft;
        rx->stats.ns_viterbi += d1_vit;
        rx->stats.ant_retries++;
        rx->stats.ant_recovered++;
        if (mrc_attempted) {
            rx->stats.mrc_retries++;
            rx->stats.mrc_recovered++;
        }
        if (postm.hdd_retries > post1.hdd_retries) rx->stats.mrc_hdd_recovered++;
        if (rx->cfg.ant_shared) {
            atomic_store_explicit(&rx->cfg.ant_shared->swap_pair, 1, memory_order_relaxed);
        } else {
            rx->auto_pair_a1 = (int)ant2;
            rx->auto_pair_a2 = (int)ant1;
            rx->auto_pair_valid = 1;
        }
        publish_mpdu(rx, rx->psdu, mm.psdu_len, &mm, ant1, 1);
        return 0;
    }

    uint8_t psdu_m[OFDM_MAX_PSDU_BYTES + 16];
    size_t len_m = 0u;
    if (rcm == 0 && !fcs_m && mm.psdu_len > 0 && mm.psdu_len <= sizeof(psdu_m)) {
        len_m = mm.psdu_len;
        memcpy(psdu_m, rx->psdu, len_m);
    }

    /* Secondary-only fallback (high-SNR >= 19 dB, primary sync_fail, or Tier 0 fallback).
     * Under Tier 1 load guard, skip this redundant 3rd decode after an attempted MRC retry. */
    const int skip_sec_fallback = (mrc_attempted && rx->hdd_budget_disabled) || (ant2 == ant1);
    ofdm_pkt_meta_t m2;
    memset(&m2, 0, sizeof(m2));
    int fcs2 = 0;
    int rc2 = -1;
    ofdm_stage_stats_t post2 = pre;
    uint64_t d2_res = 0, d2_fft = 0, d2_vit = 0;
    if (!skip_sec_fallback) {
        if (!have_ant2) {
            (void)extract_ant_from_iq8x4(raw_iq8x4, n_raw, ant2, rx->burst_i2, rx->burst_q2);
        }
        roll_back(rx, &pre);
        rc2 = decode_burst_core(rx, rx->burst_i2, rx->burst_q2, n_raw, &m2, &fcs2, 0);
        post2 = rx->stats;
        d2_res = post2.ns_resample - pre.ns_resample;
        d2_fft = post2.ns_fft_eq - pre.ns_fft_eq;
        d2_vit = post2.ns_viterbi - pre.ns_viterbi;
    }

    if (rc2 == 0 && fcs2) {
        roll_back(rx, &post2);
        rx->stats.mrc_fast_retries += dm_mrc_fast;
        rx->stats.ns_resample += d1_res + dm_res;
        rx->stats.ns_fft_eq += d1_fft + dm_fft;
        rx->stats.ns_viterbi += d1_vit + dm_vit;
        rx->stats.ant_retries++;
        rx->stats.ant_recovered++;
        if (mrc_attempted) rx->stats.mrc_retries++;
        if (rx->cfg.ant_shared) {
            atomic_store_explicit(&rx->cfg.ant_shared->swap_pair, 1, memory_order_relaxed);
        } else {
            rx->auto_pair_a1 = (int)ant2;
            rx->auto_pair_a2 = (int)ant1;
            rx->auto_pair_valid = 1;
        }
        publish_mpdu(rx, rx->psdu, m2.psdu_len, &m2, ant2, 1);
        return 0;
    }

    if (rc1 == 0 || rcm == 0 || rc2 == 0) {
        const uint8_t *base_psdu = (rc1 == 0) ? psdu1 : (rc2 == 0) ? rx->psdu : psdu_m;
        size_t base_len = (rc1 == 0) ? len1 : (rc2 == 0) ? m2.psdu_len : len_m;
        ofdm_pkt_meta_t base_meta = (rc1 == 0) ? m1 : (rc2 == 0) ? m2 : mm;
        uint8_t base_ant = (rc1 == 0) ? ant1 : (rc2 == 0) ? ant2 : ant1;
        if (rc1 == 0) {
            roll_back(rx, &post1);
            rx->stats.mrc_fast_retries += dm_mrc_fast;
            rx->stats.ant_retries++;
            if (mrc_attempted) rx->stats.mrc_retries++;
            rx->stats.ns_resample += d2_res + dm_res;
            rx->stats.ns_fft_eq += d2_fft + dm_fft;
            rx->stats.ns_viterbi += d2_vit + dm_vit;
        } else if (rc2 == 0) {
            roll_back(rx, &post2);
            rx->stats.mrc_fast_retries += dm_mrc_fast;
            rx->stats.ant_retries++;
            if (mrc_attempted) rx->stats.mrc_retries++;
            rx->stats.ns_resample += d1_res + dm_res;
            rx->stats.ns_fft_eq += d1_fft + dm_fft;
            rx->stats.ns_viterbi += d1_vit + dm_vit;
        } else {
            roll_back(rx, &postm);
            rx->stats.mrc_fast_retries += dm_mrc_fast;
            rx->stats.ant_retries++;
            if (mrc_attempted) rx->stats.mrc_retries++;
            rx->stats.ns_resample += d1_res + d2_res;
            rx->stats.ns_fft_eq += d1_fft + d2_fft;
            rx->stats.ns_viterbi += d1_vit + d2_vit;
        }
        if (base_len > 0) {
            publish_mpdu(rx, base_psdu, base_len, &base_meta, base_ant, 0);
        }
        return 0;
    }
    roll_back(rx, skip_sec_fallback ? &postm : &post2);
    rx->stats.mrc_fast_retries += dm_mrc_fast;
    rx->stats.ant_retries++;
    if (mrc_attempted) rx->stats.mrc_retries++;
    if (skip_sec_fallback) {
        rx->stats.ns_resample += d1_res;
        rx->stats.ns_fft_eq += d1_fft;
        rx->stats.ns_viterbi += d1_vit;
    } else {
        rx->stats.ns_resample += d1_res + dm_res;
        rx->stats.ns_fft_eq += d1_fft + dm_fft;
        rx->stats.ns_viterbi += d1_vit + dm_vit;
    }
    return -1;
}

typedef struct {
    const int8_t *i1, *q1, *i2, *q2, *raw_iq8x4;
    size_t  n_raw;
    uint8_t ant1, ant2;
} burst_t;

#define MAX_FRAMES_PER_BURST 8
#define MAX_FAILED_FRAMES    2      /* in a burst: those behind them get no second try */
#define HEADER_RAW           1280u  /* room for the search, the preamble and HT-SIG */
#define SHORTEST_FRAME_RAW   1228u  /* an HT preamble and one data symbol: 40 us at 20 MHz */
#define FRAME_MARGIN_RAW     96u

static size_t to_raw(size_t n_10m)
{
    return n_10m * 192u / 125u;
}

static void skip_samples(burst_t *b, size_t n)
{
    b->i1 += n;
    b->q1 += n;
    if (b->i2 && b->q2) {
        b->i2 += n;
        b->q2 += n;
    }
    if (b->raw_iq8x4) b->raw_iq8x4 += n * 8u;
    b->n_raw -= n;
}

static int decode_one_frame(ofdm_rx_t *rx, const burst_t *b)
{
    if (b->raw_iq8x4) return decode_frame_div4(rx, b->i1, b->q1, b->raw_iq8x4, b->n_raw, b->ant1, b->ant2);
    return decode_frame_div(rx, b->i1, b->q1, b->i2, b->q2, b->n_raw, b->ant1, b->ant2);
}

/* Reads only the headers at the start of b and shortens b to that frame. Returns 0 when there is no frame. */
static int find_frame(ofdm_rx_t *rx, burst_t *b)
{
    const ofdm_stage_stats_t before = rx->stats;
    const size_t head = b->n_raw < HEADER_RAW ? b->n_raw : HEADER_RAW;
    const int32_t shift_hz = rx->have_tracked_cfo && abs(rx->tracked_cfo_hz) > 100000 ? rx->tracked_cfo_hz : 0;
    ofdm_pkt_meta_t meta;
    const uint64_t t0 = ofdm_now_ns();
    prepare_burst_raw(rx, b->i1, b->q1, head, shift_hz);
    const size_t n_10m = ofdm_resample_1536_to_1000(rx->pre_shift_i, rx->pre_shift_q, head, rx->sig_re, rx->sig_im, OFDM_MAX_BURST_10M);
    rx->frame_end_10m = 0;
    rx->header_only = 1;
    (void)ofdm_sync_and_demod(rx, n_10m, &meta);
    rx->header_only = 0;
    rx->stats = before; /* the frame is counted when it is decoded */
    rx->stats.ns_fft_eq += ofdm_now_ns() - t0;
    if (!rx->frame_end_10m) return 0;
    rx->sync_hint = rx->last_t_ltf1;
    const size_t end = to_raw(rx->frame_end_10m) + FRAME_MARGIN_RAW;
    if (end < b->n_raw) b->n_raw = end;
    return 1;
}

/* Decodes one frame and counts it in failed when it was tried in full and stayed bad. */
static int decode_counted(ofdm_rx_t *rx, const burst_t *b, unsigned *failed)
{
    const ofdm_stage_stats_t was = rx->stats;
    const int rc = decode_one_frame(rx, b);
    const ofdm_stage_stats_t *const now = &rx->stats;
    if (now->fcs_ok == was.fcs_ok && (now->fcs_bad > was.fcs_bad || now->service_bad > was.service_bad || now->ant_retries > was.ant_retries)) ++*failed;
    return rc;
}

/* A frame that follows another one closely comes in the same burst. What the first frame costs is what a burst of one frame
 * costs. Anyone can send the rest, so its cost is bounded: every step works on the samples of its own frame, and frames,
 * retries and the load are limited over the whole burst. */
static int decode_all_frames(ofdm_rx_t *rx, burst_t b)
{
    if (!rx || !b.i1 || !b.q1 || b.n_raw < 640u) return -1;
    if (b.n_raw > OFDM_MAX_BURST_RAW) b.n_raw = OFDM_MAX_BURST_RAW;
    const int no_hdd = rx->hdd_budget_disabled, no_retry = rx->retry_budget_disabled;
    unsigned failed = 0;

    rx->frame_end_10m = 0;
    int rc = decode_counted(rx, &b, &failed);
    for (int k = 1; k < MAX_FRAMES_PER_BURST; k++) {
        const size_t end = to_raw(rx->frame_end_10m);
        if (!end || end + SHORTEST_FRAME_RAW > b.n_raw) break;
        skip_samples(&b, end);
        burst_t one = b;
        if (!find_frame(rx, &one)) break;
        if (rx->cfg.load_tier) ofdm_rx_set_retry_tier(rx, rx->cfg.load_tier(rx->cfg.user));
        if (failed >= MAX_FAILED_FRAMES) rx->retry_budget_disabled = 1;
        if (decode_counted(rx, &one, &failed) == 0) rc = 0;
        rx->sync_hint = 0;
    }
    rx->hdd_budget_disabled = no_hdd;
    rx->retry_budget_disabled = no_retry;
    return rc;
}

int ofdm_rx_decode_burst(ofdm_rx_t *rx, const int8_t *i_raw, const int8_t *q_raw,
                         size_t n_raw, uint8_t ant_used)
{
    return decode_all_frames(rx, (burst_t){.i1 = i_raw, .q1 = q_raw, .n_raw = n_raw, .ant1 = ant_used, .ant2 = ant_used});
}

int ofdm_rx_decode_burst_div(ofdm_rx_t *rx,
                             const int8_t *i1, const int8_t *q1,
                             const int8_t *i2, const int8_t *q2,
                             size_t n_raw, uint8_t ant1, uint8_t ant2)
{
    return decode_all_frames(rx, (burst_t){.i1 = i1, .q1 = q1, .i2 = i2, .q2 = q2, .n_raw = n_raw, .ant1 = ant1, .ant2 = ant2});
}

int ofdm_rx_decode_burst_div4(ofdm_rx_t *rx,
                              const int8_t *i1, const int8_t *q1,
                              const int8_t *raw_iq8x4, size_t n_raw,
                              uint8_t ant1, uint8_t ant2)
{
    return decode_all_frames(rx, (burst_t){.i1 = i1, .q1 = q1, .raw_iq8x4 = raw_iq8x4, .n_raw = n_raw, .ant1 = ant1, .ant2 = ant2});
}

static void single_thread_burst_cb(const int8_t *i_raw, const int8_t *q_raw,
                                   size_t n_raw, uint8_t ant_used, void *user)
{
    ofdm_rx_t *rx = (ofdm_rx_t *)user;
    (void)ofdm_rx_decode_burst(rx, i_raw, q_raw, n_raw, ant_used);
}

static void single_thread_burst2_cb(const int8_t *i1, const int8_t *q1,
                                    const int8_t *i2, const int8_t *q2,
                                    size_t n_raw, uint8_t ant1, uint8_t ant2, void *user)
{
    ofdm_rx_t *rx = (ofdm_rx_t *)user;
    (void)ofdm_rx_decode_burst_div(rx, i1, q1, i2, q2, n_raw, ant1, ant2);
}

static void single_thread_burst4_cb(const int8_t *i1, const int8_t *q1,
                                    const int8_t *raw_iq8x4, size_t n_raw,
                                    uint8_t ant1, uint8_t ant2, void *user)
{
    ofdm_rx_t *rx = (ofdm_rx_t *)user;
    (void)ofdm_rx_decode_burst_div4(rx, i1, q1, raw_iq8x4, n_raw, ant1, ant2);
}

void ofdm_rx_feed(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples, uint8_t fmt)
{
    if (!rx) return;
    if (rx->cfg.ant_sel == OFDM_ANT_AUTO && fmt == 4u) {
        ofdm_squelch_feed_div4_cb(rx, samples, n_samples, fmt, single_thread_burst4_cb, rx);
    } else if (ofdm_rx_dual_enabled(rx, fmt)) {
        ofdm_squelch_feed_div_cb(rx, samples, n_samples, fmt, single_thread_burst2_cb, rx);
    } else {
        ofdm_squelch_feed_cb(rx, samples, n_samples, fmt, single_thread_burst_cb, rx);
    }
}

void ofdm_rx_flush(ofdm_rx_t *rx)
{
    if (!rx) return;
    if (rx->cfg.ant_sel == OFDM_ANT_AUTO) {
        ofdm_squelch_flush_div4_cb(rx, single_thread_burst4_cb, rx);
    } else if (ofdm_rx_dual_enabled(rx, 4u)) {
        ofdm_squelch_flush_div_cb(rx, single_thread_burst2_cb, rx);
    } else {
        ofdm_squelch_flush_cb(rx, single_thread_burst_cb, rx);
    }
}

int32_t ofdm_rx_cfo_hz(const ofdm_rx_t *rx)
{
    if (!rx || !rx->have_tracked_cfo) return 0;
    const uint32_t rate = rx->cfg.sample_rate ? rx->cfg.sample_rate : OFDM_SAMPLE_RATE_IN;
    return (int32_t)((int64_t)rx->tracked_cfo_hz * rate / OFDM_SAMPLE_RATE_IN);
}

const ofdm_stage_stats_t *ofdm_rx_stats(const ofdm_rx_t *rx)
{
    return rx ? &rx->stats : NULL;
}
