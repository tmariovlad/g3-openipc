/*
 * ofdm_viterbi.c — Stage D: 64-State K=7 (133_8/171_8) Soft-Decision NEON Viterbi BCC Decoder.
 *
 * Register-resident 4x uint8x16_t ACS butterfly on ARM64 NEON with portable C11 fallback.
 * Features:
 *   - Branchless 64-bit decision packer (vpaddq_u8 + vpadd_u8 -> single vst1_u8).
 *   - Direct unrolled 6-info-bit (8 coded LLRs) Rate-3/4 kernel (IEEE 802.11 Fig. 18-9)
 *     normalizing metrics once per 6 bits (zero depuncturing pass, zero uint8_t overflow).
 *   - Rate-1/2 (L-SIG, HT-SIG) normalizing once per 3 bits (zero uint8_t overflow).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "ofdm_internal.h"

#include <pthread.h>
#include <string.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/* G0 = 133_8 (0x6D), G1 = 171_8 (0x4F) for reg = (prev_state << 1) | new_bit.
 * s_g_idx[s_next] = (g0 << 1) | g1 for predecessor p0 = s_next >> 1 (d6=0).
 * Predecessor p1 = (s_next >> 1) | 32 has flipped (g0, g1) => index = 3 ^ s_g_idx[s_next]. */
static uint8_t s_g_idx[64]   __attribute__((aligned(16)));
static uint8_t s_g0_mask[64] __attribute__((aligned(16)));
static uint8_t s_g1_mask[64] __attribute__((aligned(16)));
static uint8_t s_g0_even[32] __attribute__((aligned(16)));
static uint8_t s_g1_even[32] __attribute__((aligned(16)));
/* Precomputed Rate-1/2 butterfly branch metrics for all clamped LLR pairs (r0,r1 in -7..7).
 * Cuts ~14 vector ALU ops (4 broadcasts + 4 selects + 2 adds per half) down to 2 loads per
 * info bit on ARM64, and the equivalent scalar lookup per state on host fallback. */
static uint8_t s_bm0_tbl[225][16] __attribute__((aligned(16)));
static uint8_t s_bm1_tbl[225][16] __attribute__((aligned(16)));
static uint8_t s_bm_s_tbl[225][64] __attribute__((aligned(16)));
static pthread_once_t s_vit_once = PTHREAD_ONCE_INIT;

static inline uint8_t parity7(uint8_t x)
{
    x ^= (uint8_t)(x >> 4);
    x ^= (uint8_t)(x >> 2);
    x ^= (uint8_t)(x >> 1);
    return (uint8_t)(x & 1u);
}

static void init_branch_table(void)
{
    for (unsigned s = 0; s < 64u; s++) {
        uint8_t g0 = parity7((uint8_t)(s & 0x6Du));
        uint8_t g1 = parity7((uint8_t)(s & 0x4Fu));
        s_g_idx[s]   = (uint8_t)((g0 << 1) | g1);
        s_g0_mask[s] = g0 ? 0xFFu : 0x00u;
        s_g1_mask[s] = g1 ? 0xFFu : 0x00u;
    }
    for (unsigned p = 0; p < 32u; p++) {
        s_g0_even[p] = s_g0_mask[p * 2u];
        s_g1_even[p] = s_g1_mask[p * 2u];
    }
    for (unsigned i0 = 0; i0 < 15u; i0++) {
        for (unsigned i1 = 0; i1 < 15u; i1++) {
            int r0 = (int)i0 - 7;
            int r1 = (int)i1 - 7;
            unsigned idx = i0 * 15u + i1;
            for (unsigned lane = 0; lane < 16u; lane++) {
                int c0 = (s_g0_even[lane] ? (7 - r0) : (7 + r0)) +
                         (s_g1_even[lane] ? (7 - r1) : (7 + r1));
                int c1 = (s_g0_even[16u + lane] ? (7 - r0) : (7 + r0)) +
                         (s_g1_even[16u + lane] ? (7 - r1) : (7 + r1));
                s_bm0_tbl[idx][lane] = (uint8_t)c0;
                s_bm1_tbl[idx][lane] = (uint8_t)c1;
            }
            for (unsigned s = 0; s < 64u; s++) {
                uint8_t g = s_g_idx[s];
                int b = 14 + ((g & 2u) ? -r0 : r0) + ((g & 1u) ? -r1 : r1);
                s_bm_s_tbl[idx][s] = (uint8_t)b;
            }
        }
    }
}

static inline int8_t clamp_llr(int8_t v)
{
    if (v > 7) return 7;
    if (v < -7) return -7;
    return v;
}

static void viterbi_traceback(size_t n_info_bits, const uint8_t final_pm[64],
                              const uint64_t *dec_buf, uint8_t *out_bits, int tail_zero)
{
    unsigned s = 0;
    if (!tail_zero) {
        uint8_t best = 255;
        for (unsigned i = 0; i < 64u; i++) {
            if (final_pm[i] < best) {
                best = final_pm[i];
                s = i;
            }
        }
    }
    for (size_t t = n_info_bits; t > 0; t--) {
        size_t idx = t - 1u;
        out_bits[idx] = (uint8_t)(s & 1u);
        uint64_t dec = (dec_buf[idx] >> s) & 1ULL;
        s = (unsigned)((s >> 1) | (dec << 5));
    }
}

static int descramble_prefix_check(const uint8_t *info_bits, uint8_t hdr_out[24], int *out_svc_err)
{
    uint8_t b[7];
    for (int i = 0; i < 7; i++) b[i] = (uint8_t)(info_bits[i] & 1u);
    uint8_t reg = 0;
    for (int i = 0; i < 7; i++) reg = (uint8_t)(((reg << 1) | b[i]) & 0x7Fu);

    uint8_t x2 = (uint8_t)(b[4] ^ b[0]);
    uint8_t x1 = (uint8_t)(b[5] ^ b[1]);
    uint8_t x0 = (uint8_t)(b[6] ^ b[2]);
    uint8_t x3 = (uint8_t)(b[3] ^ x0);
    uint8_t x4 = (uint8_t)(b[2] ^ x1);
    uint8_t x5 = (uint8_t)(b[1] ^ x2);
    uint8_t x6 = (uint8_t)(b[0] ^ x3);
    uint8_t s0 = (uint8_t)((x6 << 6) | (x5 << 5) | (x4 << 4) | (x3 << 3) | (x2 << 2) | (x1 << 1) | x0);
    if (s0 == 0) return -1;

    int svc_err = 0;
    for (size_t i = 7; i < 16; i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        if (((info_bits[i] & 1u) ^ fb) != 0) svc_err++;
    }
    if (out_svc_err) *out_svc_err = svc_err;
    if (svc_err > 1) return -1;

    memset(hdr_out, 0, 24u);
    for (size_t i = 0; i < 192u; i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        if ((info_bits[16u + i] & 1u) ^ fb) {
            hdr_out[i >> 3] |= (uint8_t)(1u << (i & 7u));
        }
    }
    return 0;
}

#if defined(__ARM_NEON)
/* Karn 32-butterfly NEON ACS: ZERO tbl shuffles, 1-cycle vzip1/vzip2 butterflies. */
#define NEON_ACS_KARN(bm0, bm1, vmax, dec_ptr) do {                            \
    uint8x16_t _bmc0 = vsubq_u8((vmax), (bm0));                                \
    uint8x16_t _bmc1 = vsubq_u8((vmax), (bm1));                                \
    uint8x16_t _e0_0 = vaddq_u8(pm0, (bm0));                                   \
    uint8x16_t _e1_0 = vaddq_u8(pm2, _bmc0);                                   \
    uint8x16_t _o0_0 = vaddq_u8(pm0, _bmc0);                                   \
    uint8x16_t _o1_0 = vaddq_u8(pm2, (bm0));                                   \
    uint8x16_t _e0_1 = vaddq_u8(pm1, (bm1));                                   \
    uint8x16_t _e1_1 = vaddq_u8(pm3, _bmc1);                                   \
    uint8x16_t _o0_1 = vaddq_u8(pm1, _bmc1);                                   \
    uint8x16_t _o1_1 = vaddq_u8(pm3, (bm1));                                   \
    uint8x16_t _ev0  = vminq_u8(_e0_0, _e1_0);                                 \
    uint8x16_t _od0  = vminq_u8(_o0_0, _o1_0);                                 \
    uint8x16_t _ev1  = vminq_u8(_e0_1, _e1_1);                                 \
    uint8x16_t _od1  = vminq_u8(_o0_1, _o1_1);                                 \
    pm0 = vzip1q_u8(_ev0, _od0);                                               \
    pm1 = vzip2q_u8(_ev0, _od0);                                               \
    pm2 = vzip1q_u8(_ev1, _od1);                                               \
    pm3 = vzip2q_u8(_ev1, _od1);                                               \
    uint8x16_t _dl = vorrq_u8(vandq_u8(vcltq_u8(_e1_0, _e0_0), k_even),        \
                              vandq_u8(vcltq_u8(_o1_0, _o0_0), k_odd));        \
    uint8x16_t _dh = vorrq_u8(vandq_u8(vcltq_u8(_e1_1, _e0_1), k_even),        \
                              vandq_u8(vcltq_u8(_o1_1, _o0_1), k_odd));        \
    uint8x16_t _p0 = vpaddq_u8(_dl, _dh);                                      \
    vst1_u8((uint8_t *)(dec_ptr), vpadd_u8(vget_low_u8(_p0), vget_high_u8(_p0))); \
} while (0)

#define NEON_ACS_2LLR(r0_raw, r1_raw, dec_ptr) do {                            \
    unsigned _idx = (unsigned)(clamp_llr(r0_raw) + 7) * 15u +                   \
                    (unsigned)(clamp_llr(r1_raw) + 7);                          \
    uint8x16_t _bm0 = vld1q_u8(s_bm0_tbl[_idx]);                                \
    uint8x16_t _bm1 = vld1q_u8(s_bm1_tbl[_idx]);                                \
    NEON_ACS_KARN(_bm0, _bm1, v28, (dec_ptr));                                  \
} while (0)

/* Single present coded bit (g_even=0xFF where g==1, 0x00 where g==0):
 * g==0 -> cost = 7 + r; g==1 -> cost = 7 - r; complement = 14 - bm. */
#define NEON_ACS_1LLR(r_raw, ge0, ge1, dec_ptr) do {                           \
    int _r = clamp_llr(r_raw);                                                 \
    uint8x16_t _vp = vdupq_n_u8((uint8_t)(7 + _r));                            \
    uint8x16_t _vm = vdupq_n_u8((uint8_t)(7 - _r));                            \
    NEON_ACS_KARN(vbslq_u8((ge0), _vm, _vp), vbslq_u8((ge1), _vm, _vp),        \
                  v14, (dec_ptr));                                             \
} while (0)

/* Pure-SIMD vpminq_u8 global-min normalization: ZERO uminv/addv cross-domain stalls. */
#define NEON_NORM_PM() do {                                                    \
    uint8x16_t _m = vminq_u8(vminq_u8(pm0, pm1), vminq_u8(pm2, pm3));          \
    _m = vpminq_u8(_m, _m);                                                    \
    _m = vpminq_u8(_m, _m);                                                    \
    _m = vpminq_u8(_m, _m);                                                    \
    _m = vpminq_u8(_m, _m);                                                    \
    pm0 = vsubq_u8(pm0, _m);                                                   \
    pm1 = vsubq_u8(pm1, _m);                                                   \
    pm2 = vsubq_u8(pm2, _m);                                                   \
    pm3 = vsubq_u8(pm3, _m);                                                   \
} while (0)
#endif

static int early_mac_abort(const uint64_t *dec_buf, uint8_t *out_bits,
                           const uint8_t final_pm[64])
{
    viterbi_traceback(252u, final_pm, dec_buf, out_bits, 0);
    uint8_t mac_hdr[24];
    int svc_err = 0;
    if (descramble_prefix_check(out_bits, mac_hdr, &svc_err) != 0) return -1;
    if (!ofdm_check_falcon_mac_hdr(mac_hdr, 24u)) {
        /* Allow salvage past bit 252 when SERVICE is clean and either SA or BSSID
         * still matches Falcon's 48-bit identity (single bit error in the other copy
         * or FC byte); non-Falcon Wi-Fi frames still abort immediately. */
        if (svc_err == 0 &&
            (memcmp(mac_hdr + 10, g_ofdm_falcon_sa, 6u) == 0 ||
             memcmp(mac_hdr + 16, g_ofdm_falcon_sa, 6u) == 0)) {
            return 0;
        }
        return (svc_err == 0 && mac_hdr[0] != OFDM_FALCON_FC0) ? -2 : -3;
    }
    return 0;
}

/* Soft-decision Rate-1/2 Viterbi decoder (MCS1 / L-SIG / HT-SIG).
 * llrs: 2 * n_info_bits signed values in [-7..+7] (+ favors bit 1, - favors bit 0).
 * Returns: 0 = full decode complete; -1 = early SERVICE fail; -2 = clean non-Data FC mismatch;
 *          -3 = early MAC mismatch (caller may retry other equalizer paths). */
int ofdm_viterbi_decode_r12_ex(const int8_t *llrs, size_t n_info_bits,
                               uint64_t *dec_buf, uint8_t *out_bits,
                               int tail_zero, int early_mac_check)
{
    pthread_once(&s_vit_once, init_branch_table);
    if (!llrs || !dec_buf || !out_bits || n_info_bits == 0) return -1;
    const int do_early = (early_mac_check && n_info_bits >= 300u);

#if defined(__ARM_NEON)
    static const uint8_t s_k_even[16] = {1,4,16,64, 1,4,16,64, 1,4,16,64, 1,4,16,64};
    static const uint8_t s_k_odd[16]  = {2,8,32,128, 2,8,32,128, 2,8,32,128, 2,8,32,128};
    const uint8x16_t k_even = vld1q_u8(s_k_even);
    const uint8x16_t k_odd  = vld1q_u8(s_k_odd);

    /* Max metric spread <= 168; normalize every 3 bits (168 + 3*28 = 252 <= 255). */
    uint8x16_t pm0 = vdupq_n_u8(168);
    uint8x16_t pm1 = vdupq_n_u8(168);
    uint8x16_t pm2 = vdupq_n_u8(168);
    uint8x16_t pm3 = vdupq_n_u8(168);
    pm0 = vsetq_lane_u8(0, pm0, 0);

    const uint8x16_t v28  = vdupq_n_u8(28);

    size_t t = 0;
    for (; t + 6u <= n_info_bits; t += 6u) {
        NEON_ACS_2LLR(llrs[(t + 0u) * 2u], llrs[(t + 0u) * 2u + 1u], &dec_buf[t + 0u]);
        NEON_ACS_2LLR(llrs[(t + 1u) * 2u], llrs[(t + 1u) * 2u + 1u], &dec_buf[t + 1u]);
        NEON_ACS_2LLR(llrs[(t + 2u) * 2u], llrs[(t + 2u) * 2u + 1u], &dec_buf[t + 2u]);
        NEON_NORM_PM();
        NEON_ACS_2LLR(llrs[(t + 3u) * 2u], llrs[(t + 3u) * 2u + 1u], &dec_buf[t + 3u]);
        NEON_ACS_2LLR(llrs[(t + 4u) * 2u], llrs[(t + 4u) * 2u + 1u], &dec_buf[t + 4u]);
        NEON_ACS_2LLR(llrs[(t + 5u) * 2u], llrs[(t + 5u) * 2u + 1u], &dec_buf[t + 5u]);
        NEON_NORM_PM();
        if (do_early && t + 6u == 252u) {
            uint8_t cur_pm[64];
            vst1q_u8(cur_pm + 0,  pm0);
            vst1q_u8(cur_pm + 16, pm1);
            vst1q_u8(cur_pm + 32, pm2);
            vst1q_u8(cur_pm + 48, pm3);
            int erc = early_mac_abort(dec_buf, out_bits, cur_pm);
            if (erc != 0) return erc;
        }
    }
    for (; t + 3u <= n_info_bits; t += 3u) {
        NEON_ACS_2LLR(llrs[(t + 0u) * 2u], llrs[(t + 0u) * 2u + 1u], &dec_buf[t + 0u]);
        NEON_ACS_2LLR(llrs[(t + 1u) * 2u], llrs[(t + 1u) * 2u + 1u], &dec_buf[t + 1u]);
        NEON_ACS_2LLR(llrs[(t + 2u) * 2u], llrs[(t + 2u) * 2u + 1u], &dec_buf[t + 2u]);
        NEON_NORM_PM();
    }
    for (; t < n_info_bits; t++) {
        NEON_ACS_2LLR(llrs[t * 2u], llrs[t * 2u + 1u], &dec_buf[t]);
    }
    uint8_t final_pm[64];
    vst1q_u8(final_pm + 0,  pm0);
    vst1q_u8(final_pm + 16, pm1);
    vst1q_u8(final_pm + 32, pm2);
    vst1q_u8(final_pm + 48, pm3);
#else
    uint8_t pm[64], n_pm[64];
    memset(pm, 128, sizeof(pm));
    pm[0] = 0;

    for (size_t t = 0; t < n_info_bits; t++) {
        int r0 = clamp_llr(llrs[t * 2u]);
        int r1 = clamp_llr(llrs[t * 2u + 1u]);
        const uint8_t *bm = s_bm_s_tbl[(unsigned)(r0 + 7) * 15u + (unsigned)(r1 + 7)];
        uint64_t d = 0;
        uint8_t mn = 255;
        for (unsigned s = 0; s < 64u; s++) {
            unsigned p0 = s >> 1;
            unsigned p1 = p0 | 32u;
            uint8_t b0 = bm[s];
            uint8_t b1 = (uint8_t)(28u - b0);
            uint16_t c0 = (uint16_t)pm[p0] + b0;
            uint16_t c1 = (uint16_t)pm[p1] + b1;
            uint8_t best;
            if (c1 < c0) {
                best = (uint8_t)c1;
                d |= (1ULL << s);
            } else {
                best = (uint8_t)c0;
            }
            n_pm[s] = best;
            if (best < mn) mn = best;
        }
        dec_buf[t] = d;
        for (unsigned s = 0; s < 64u; s++) {
            pm[s] = (uint8_t)(n_pm[s] - mn);
        }
        if (do_early && t + 1u == 252u) {
            int erc = early_mac_abort(dec_buf, out_bits, pm);
            if (erc != 0) return erc;
        }
    }
    uint8_t final_pm[64];
    memcpy(final_pm, pm, 64u);
#endif

    viterbi_traceback(n_info_bits, final_pm, dec_buf, out_bits, tail_zero);
    return 0;
}

void ofdm_viterbi_decode_r12(const int8_t *llrs, size_t n_info_bits,
                             uint64_t *dec_buf, uint8_t *out_bits, int tail_zero)
{
    (void)ofdm_viterbi_decode_r12_ex(llrs, n_info_bits, dec_buf, out_bits,
                                     tail_zero, 0);
}

/* Direct IEEE 802.11 Fig. 18-9 Rate-3/4 Viterbi decoder (no intermediate depunc buffer).
 * Every 3 info bits consume 4 coded LLRs [r0, r1, r2, r3] -> (r0, r1), (r2, --), (--, r3).
 * Returns: 0 = full decode complete; -1 = early SERVICE fail; -2 = clean non-Data FC mismatch;
 *          -3 = early MAC mismatch (caller may retry H_dd). */
int ofdm_viterbi_decode_r34_ex(const int8_t *llrs, size_t n_coded_bits,
                               size_t n_info_bits, uint64_t *dec_buf,
                               uint8_t *out_bits, int early_mac_check)
{
    pthread_once(&s_vit_once, init_branch_table);
    if (!llrs || !dec_buf || !out_bits || n_info_bits == 0) return -1;
    const int do_early = (early_mac_check && n_info_bits >= 300u);

#if defined(__ARM_NEON)
    static const uint8_t s_k_even[16] = {1,4,16,64, 1,4,16,64, 1,4,16,64, 1,4,16,64};
    static const uint8_t s_k_odd[16]  = {2,8,32,128, 2,8,32,128, 2,8,32,128, 2,8,32,128};
    const uint8x16_t k_even = vld1q_u8(s_k_even);
    const uint8x16_t k_odd  = vld1q_u8(s_k_odd);

    /* Max 6-bit delta = 2 * (28 + 14 + 14) = 112.
     * Init non-zero states to 128 -> max after first 6 bits = 240 <= 255.
     * After norm, spread <= 112 -> 112 + 112 = 224 <= 255. */
    uint8x16_t pm0 = vdupq_n_u8(128);
    uint8x16_t pm1 = vdupq_n_u8(128);
    uint8x16_t pm2 = vdupq_n_u8(128);
    uint8x16_t pm3 = vdupq_n_u8(128);
    pm0 = vsetq_lane_u8(0, pm0, 0);

    const uint8x16_t v28  = vdupq_n_u8(28);
    const uint8x16_t v14  = vdupq_n_u8(14);
    const uint8x16_t g0e0 = vld1q_u8(s_g0_even + 0);
    const uint8x16_t g0e1 = vld1q_u8(s_g0_even + 16);
    const uint8x16_t g1e0 = vld1q_u8(s_g1_even + 0);
    const uint8x16_t g1e1 = vld1q_u8(s_g1_even + 16);

    size_t t = 0;
    size_t ci = 0;
    while (t + 6u <= n_info_bits && ci + 8u <= n_coded_bits) {
        NEON_ACS_2LLR(llrs[ci + 0u], llrs[ci + 1u], &dec_buf[t + 0u]);
        NEON_ACS_1LLR(llrs[ci + 2u], g0e0, g0e1, &dec_buf[t + 1u]);
        NEON_ACS_1LLR(llrs[ci + 3u], g1e0, g1e1, &dec_buf[t + 2u]);
        NEON_ACS_2LLR(llrs[ci + 4u], llrs[ci + 5u], &dec_buf[t + 3u]);
        NEON_ACS_1LLR(llrs[ci + 6u], g0e0, g0e1, &dec_buf[t + 4u]);
        NEON_ACS_1LLR(llrs[ci + 7u], g1e0, g1e1, &dec_buf[t + 5u]);
        NEON_NORM_PM();
        t += 6u;
        ci += 8u;

        if (do_early && t == 252u) {
            uint8_t cur_pm[64];
            vst1q_u8(cur_pm + 0,  pm0);
            vst1q_u8(cur_pm + 16, pm1);
            vst1q_u8(cur_pm + 32, pm2);
            vst1q_u8(cur_pm + 48, pm3);
            int erc = early_mac_abort(dec_buf, out_bits, cur_pm);
            if (erc != 0) return erc;
        }
    }
    while (t < n_info_bits) {
        unsigned phase = (unsigned)(t % 3u);
        if (phase == 0u) {
            int8_t r0 = (ci < n_coded_bits) ? llrs[ci] : 0;
            int8_t r1 = (ci + 1u < n_coded_bits) ? llrs[ci + 1u] : 0;
            NEON_ACS_2LLR(r0, r1, &dec_buf[t]);
            ci += 2u;
        } else if (phase == 1u) {
            int8_t r2 = (ci < n_coded_bits) ? llrs[ci] : 0;
            NEON_ACS_1LLR(r2, g0e0, g0e1, &dec_buf[t]);
            ci += 1u;
        } else {
            int8_t r3 = (ci < n_coded_bits) ? llrs[ci] : 0;
            NEON_ACS_1LLR(r3, g1e0, g1e1, &dec_buf[t]);
            ci += 1u;
        }
        t++;
        if ((t % 6u) == 0u) NEON_NORM_PM();
    }

    uint8_t final_pm[64];
    vst1q_u8(final_pm + 0,  pm0);
    vst1q_u8(final_pm + 16, pm1);
    vst1q_u8(final_pm + 32, pm2);
    vst1q_u8(final_pm + 48, pm3);
#else
    uint8_t pm[64], n_pm[64];
    memset(pm, 128, sizeof(pm));
    pm[0] = 0;

    size_t t = 0;
    size_t ci = 0;
    while (t < n_info_bits) {
        unsigned phase = (unsigned)(t % 3u);
        uint64_t d = 0;
        if (phase == 0u) {
            int r0 = clamp_llr((ci < n_coded_bits) ? llrs[ci] : 0);
            int r1 = clamp_llr((ci + 1u < n_coded_bits) ? llrs[ci + 1u] : 0);
            ci += 2u;
            uint8_t bm4[4] = {
                (uint8_t)(14 + r0 + r1),
                (uint8_t)(14 + r0 - r1),
                (uint8_t)(14 - r0 + r1),
                (uint8_t)(14 - r0 - r1),
            };
            for (unsigned s = 0; s < 64u; s++) {
                unsigned p0 = s >> 1;
                unsigned p1 = p0 | 32u;
                uint8_t b0 = bm4[s_g_idx[s]];
                uint16_t c0 = (uint16_t)pm[p0] + b0;
                uint16_t c1 = (uint16_t)pm[p1] + (uint16_t)(28u - b0);
                if (c1 < c0) { n_pm[s] = (uint8_t)c1; d |= (1ULL << s); }
                else         { n_pm[s] = (uint8_t)c0; }
            }
        } else {
            int r = clamp_llr((ci < n_coded_bits) ? llrs[ci] : 0);
            ci += 1u;
            const uint8_t *gm = (phase == 1u) ? s_g0_mask : s_g1_mask;
            uint8_t bp = (uint8_t)(7 + r);
            uint8_t bm = (uint8_t)(7 - r);
            for (unsigned s = 0; s < 64u; s++) {
                unsigned p0 = s >> 1;
                unsigned p1 = p0 | 32u;
                uint8_t b0 = gm[s] ? bm : bp;
                uint16_t c0 = (uint16_t)pm[p0] + b0;
                uint16_t c1 = (uint16_t)pm[p1] + (uint16_t)(14u - b0);
                if (c1 < c0) { n_pm[s] = (uint8_t)c1; d |= (1ULL << s); }
                else         { n_pm[s] = (uint8_t)c0; }
            }
        }
        dec_buf[t] = d;
        t++;
        if ((t % 6u) == 0u) {
            uint8_t mn = 255;
            for (unsigned s = 0; s < 64u; s++) if (n_pm[s] < mn) mn = n_pm[s];
            for (unsigned s = 0; s < 64u; s++) pm[s] = (uint8_t)(n_pm[s] - mn);
            if (do_early && t == 252u) {
                int erc = early_mac_abort(dec_buf, out_bits, pm);
                if (erc != 0) return erc;
            }
        } else {
            memcpy(pm, n_pm, 64u);
        }
    }
    uint8_t final_pm[64];
    memcpy(final_pm, pm, 64u);
#endif

    viterbi_traceback(n_info_bits, final_pm, dec_buf, out_bits, 1);
    return 0;
}

void ofdm_viterbi_decode_r34(const int8_t *llrs, size_t n_coded_bits,
                             size_t n_info_bits, int8_t *depunc_buf,
                             uint64_t *dec_buf, uint8_t *out_bits)
{
    (void)depunc_buf;
    (void)ofdm_viterbi_decode_r34_ex(llrs, n_coded_bits, n_info_bits, dec_buf, out_bits, 0);
}

/* Descramble IEEE 802.11 DATA field using x^7 + x^4 + 1.
 * First 7 SERVICE bits are 0, so scrambled[0..6] directly gives the LFSR state after step 6. */
int ofdm_descramble_and_pack(const uint8_t *info_bits, size_t psdu_len,
                             uint8_t *psdu_out, uint8_t *seed_out)
{
    if (!info_bits || !psdu_out || psdu_len == 0 || psdu_len > OFDM_MAX_PSDU_BYTES) {
        return -1;
    }
    uint8_t b[7];
    for (int i = 0; i < 7; i++) b[i] = (uint8_t)(info_bits[i] & 1u);

    uint8_t reg = 0;
    for (int i = 0; i < 7; i++) {
        reg = (uint8_t)(((reg << 1) | b[i]) & 0x7Fu);
    }
    uint8_t x2 = (uint8_t)(b[4] ^ b[0]);
    uint8_t x1 = (uint8_t)(b[5] ^ b[1]);
    uint8_t x0 = (uint8_t)(b[6] ^ b[2]);
    uint8_t x3 = (uint8_t)(b[3] ^ x0);
    uint8_t x4 = (uint8_t)(b[2] ^ x1);
    uint8_t x5 = (uint8_t)(b[1] ^ x2);
    uint8_t x6 = (uint8_t)(b[0] ^ x3);
    uint8_t s0 = (uint8_t)((x6 << 6) | (x5 << 5) | (x4 << 4) | (x3 << 3) | (x2 << 2) | (x1 << 1) | x0);
    if (seed_out) *seed_out = s0;
    if (s0 == 0) return -1;

    int svc_err = 0;
    for (size_t i = 7; i < 16; i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        uint8_t dec = (uint8_t)((info_bits[i] & 1u) ^ fb);
        if (dec != 0) svc_err++;
    }
    if (svc_err > 1) return -1;

    memset(psdu_out, 0, psdu_len);
    size_t total_bits = psdu_len * 8u;
    for (size_t i = 0; i < total_bits; i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        uint8_t dec = (uint8_t)((info_bits[16u + i] & 1u) ^ fb);
        if (dec) {
            psdu_out[i >> 3] |= (uint8_t)(1u << (i & 7u));
        }
    }
    return 0;
}
