/*
 * ofdm_fft_eq.c — Stage C: Q15 Sync, CFO, 64-pt Radix-4 FFT (SQRDMLAH), Equalizer & LLR Demapper.
 *
 * Uses ARMv8.2-A vqrdmlahq_s16 / vqrdmlshq_s16 (SQRDMLAH / SQRDMLSH) across NCO phasor
 * recurrence, all 3 radix-4 FFT64 stages, pilot/SFO derotation, decision-directed channel
 * update (H_dd), and QPSK soft-LLR equalization with exact portable C11 fallbacks on x86_64.
 *
 * Real-RF resilience:
 *   - Aligns L-LTF phase to HT-LTF1 before 3-symbol channel averaging (prevents edge discontinuity).
 *   - Smooths unwrapped pilot CPE with a 5-symbol filter (+ linear boundary fit) and fits a
 *     burst-wide linear SFO trend to eliminate per-symbol IMD3/noise jitter.
 *   - Performs a single fast Decision-Directed channel update (H_dd) across the burst to average
 *     out fixed TX PA-compression IMD3 baked into L-LTF/HT-LTF1.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "ofdm_internal.h"
#include "ofdm_ldpc.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Precomputed aligned Stage-0 (2x8) and Stage-1 (8-lane) twiddles for 64-pt DIF radix-4 FFT. */
static int16_t s_s0_w1r[16] __attribute__((aligned(16)));
static int16_t s_s0_w1i[16] __attribute__((aligned(16)));
static int16_t s_s0_w2r[16] __attribute__((aligned(16)));
static int16_t s_s0_w2i[16] __attribute__((aligned(16)));
static int16_t s_s0_w3r[16] __attribute__((aligned(16)));
static int16_t s_s0_w3i[16] __attribute__((aligned(16)));
static int16_t s_s1_w1r[8]  __attribute__((aligned(16)));
static int16_t s_s1_w1i[8]  __attribute__((aligned(16)));
static int16_t s_s1_w2r[8]  __attribute__((aligned(16)));
static int16_t s_s1_w2i[8]  __attribute__((aligned(16)));
static int16_t s_s1_w3r[8]  __attribute__((aligned(16)));
static int16_t s_s1_w3i[8]  __attribute__((aligned(16)));
static pthread_once_t s_tw_once = PTHREAD_ONCE_INIT;

static void init_fft_twiddles(void)
{
    ofdm_tables_init();
    const int16_t *tw_re = ofdm_tbl_tw64_re();
    const int16_t *tw_im = ofdm_tbl_tw64_im();
    for (int j = 0; j < 16; j++) {
        s_s0_w1r[j] = tw_re[j];             s_s0_w1i[j] = tw_im[j];
        s_s0_w2r[j] = tw_re[(j * 2) & 63];  s_s0_w2i[j] = tw_im[(j * 2) & 63];
        s_s0_w3r[j] = tw_re[(j * 3) & 63];  s_s0_w3i[j] = tw_im[(j * 3) & 63];
    }
    for (int i = 0; i < 8; i++) {
        int j = i & 3;
        s_s1_w1r[i] = tw_re[(j * 4) & 63];  s_s1_w1i[i] = tw_im[(j * 4) & 63];
        s_s1_w2r[i] = tw_re[(j * 8) & 63];  s_s1_w2i[i] = tw_im[(j * 8) & 63];
        s_s1_w3r[i] = tw_re[(j * 12) & 63]; s_s1_w3i[i] = tw_im[(j * 12) & 63];
    }
}

static inline int16_t q15_mul(int16_t a, int16_t b)
{
    int32_t p = (int32_t)a * (int32_t)b;
    int32_t r = (p + 16384) >> 15;
    if (r > 32767) return 32767;
    if (r < -32767) return -32767;
    return (int16_t)r;
}

static inline int16_t q15_sat(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return (int16_t)v;
}

/* Exact Q15 rotation multiply of a wide (int32) MRC symbol without narrowing to Q15. */
static inline int32_t q15_mul_s32(int32_t a, int16_t b)
{
    int64_t p = (int64_t)a * (int64_t)b;
    return (int32_t)((p + 16384) >> 15);
}

#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
/* Complex multiply with rounding doubling high half: (ar+j*ai)*(br+j*bi) >> 15 via SQRDMLAH/SH. */
static inline void cmul_q15_vec8(int16x8_t ar, int16x8_t ai, int16x8_t br, int16x8_t bi,
                                 int16x8_t *or_, int16x8_t *oi)
{
    int16x8_t z = vdupq_n_s16(0);
    int16x8_t rr = vqrdmlahq_s16(z, ar, br);
    rr = vqrdmlshq_s16(rr, ai, bi);
    int16x8_t ii = vqrdmlahq_s16(z, ar, bi);
    ii = vqrdmlahq_s16(ii, ai, br);
    *or_ = rr;
    *oi = ii;
}
#endif

/* Q15 NCO derotation: out[n] = in[n] * exp(-j * (phase_q22 + n * inc_q22) * 2pi / 2^22).
 * Uses 8-lane Q15 phasor recurrence re-anchored every 64 samples via SQRDMLAH/SQRDMLSH. */
void ofdm_nco_derotate_q15(const int16_t *in_re, const int16_t *in_im,
                           int16_t *out_re, int16_t *out_im, size_t n,
                           int32_t phase_q22, int32_t inc_q22)
{
    const int16_t *sin_t = ofdm_tbl_sin_q15();
    const int16_t *cos_t = ofdm_tbl_cos_q15();
    uint32_t ph = (uint32_t)phase_q22;
    const uint32_t step = (uint32_t)inc_q22;

#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    const unsigned step8_idx = ((step << 3) >> 12) & (OFDM_TRIG_LUT_N - 1u);
    const int16x8_t sr8 = vdupq_n_s16(cos_t[step8_idx]);
    const int16x8_t si8 = vdupq_n_s16((int16_t)(-sin_t[step8_idx]));
    int16x8_t vr = vdupq_n_s16(0), vi = vdupq_n_s16(0);

    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        if ((i & 63u) == 0u) {
            int16_t cr[8], ci[8];
            uint32_t p = ph;
            for (int k = 0; k < 8; k++) {
                unsigned idx = (p >> 12) & (OFDM_TRIG_LUT_N - 1u);
                cr[k] = cos_t[idx];
                ci[k] = (int16_t)(-sin_t[idx]);
                p += step;
            }
            vr = vld1q_s16(cr);
            vi = vld1q_s16(ci);
        } else {
            int16x8_t nr, ni;
            cmul_q15_vec8(vr, vi, sr8, si8, &nr, &ni);
            vr = nr;
            vi = ni;
        }
        int16x8_t ar = vld1q_s16(in_re + i);
        int16x8_t ai = vld1q_s16(in_im + i);
        int16x8_t rr, ii;
        cmul_q15_vec8(ar, ai, vr, vi, &rr, &ii);
        vst1q_s16(out_re + i, rr);
        vst1q_s16(out_im + i, ii);
        ph += (step << 3);
    }
    for (; i < n; i++) {
        unsigned idx = (ph >> 12) & (OFDM_TRIG_LUT_N - 1u);
        int16_t c = cos_t[idx];
        int16_t s = (int16_t)(-sin_t[idx]);
        int16_t ar = in_re[i], ai = in_im[i];
        out_re[i] = q15_sat((int32_t)q15_mul(ar, c) - (int32_t)q15_mul(ai, s));
        out_im[i] = q15_sat((int32_t)q15_mul(ar, s) + (int32_t)q15_mul(ai, c));
        ph += step;
    }
#else
    for (size_t i = 0; i < n; i++) {
        unsigned idx = (ph >> 12) & (OFDM_TRIG_LUT_N - 1u);
        int16_t c = cos_t[idx];
        int16_t s = (int16_t)(-sin_t[idx]);
        int16_t ar = in_re[i], ai = in_im[i];
        out_re[i] = q15_sat((int32_t)q15_mul(ar, c) - (int32_t)q15_mul(ai, s));
        out_im[i] = q15_sat((int32_t)q15_mul(ar, s) + (int32_t)q15_mul(ai, c));
        ph += step;
    }
#endif
}

/* 64-point forward Radix-4 Q15 FFT (3 stages, scaled by 1/4 per stage => 1/64 total). */
#if !(defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON))
static inline void radix4_bfly(int16_t x0r, int16_t x0i, int16_t x1r, int16_t x1i,
                               int16_t x2r, int16_t x2i, int16_t x3r, int16_t x3i,
                               int16_t *y0r, int16_t *y0i, int16_t *y1r, int16_t *y1i,
                               int16_t *y2r, int16_t *y2i, int16_t *y3r, int16_t *y3i)
{
    int32_t t0r = (int32_t)x0r + x2r;
    int32_t t0i = (int32_t)x0i + x2i;
    int32_t t1r = (int32_t)x0r - x2r;
    int32_t t1i = (int32_t)x0i - x2i;
    int32_t t2r = (int32_t)x1r + x3r;
    int32_t t2i = (int32_t)x1i + x3i;
    int32_t t3r = (int32_t)x1r - x3r;
    int32_t t3i = (int32_t)x1i - x3i;
    /* Forward DFT: W_4 = -j => -j*(t3r + j*t3i) = t3i - j*t3r */
    *y0r = (int16_t)((t0r + t2r) >> 2);
    *y0i = (int16_t)((t0i + t2i) >> 2);
    *y1r = (int16_t)((t1r + t3i) >> 2);
    *y1i = (int16_t)((t1i - t3r) >> 2);
    *y2r = (int16_t)((t0r - t2r) >> 2);
    *y2i = (int16_t)((t0i - t2i) >> 2);
    *y3r = (int16_t)((t1r - t3i) >> 2);
    *y3i = (int16_t)((t1i + t3r) >> 2);
}
#endif

#define FFT_SWAP_PAIR(a, b) do { \
    int16_t _tr = re[(a)]; re[(a)] = re[(b)]; re[(b)] = _tr; \
    int16_t _ti = im[(a)]; im[(a)] = im[(b)]; im[(b)] = _ti; \
} while (0)

void ofdm_fft64_q15(int16_t re[64], int16_t im[64])
{
    pthread_once(&s_tw_once, init_fft_twiddles);

#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    /* Stage 0: stride=16, 2x8 NEON using precomputed aligned twiddles. */
    for (int off = 0; off < 16; off += 8) {
        int16x8_t x0r = vld1q_s16(re + off),      x0i = vld1q_s16(im + off);
        int16x8_t x1r = vld1q_s16(re + off + 16), x1i = vld1q_s16(im + off + 16);
        int16x8_t x2r = vld1q_s16(re + off + 32), x2i = vld1q_s16(im + off + 32);
        int16x8_t x3r = vld1q_s16(re + off + 48), x3i = vld1q_s16(im + off + 48);

        int16x8_t t0r = vhaddq_s16(x0r, x2r), t0i = vhaddq_s16(x0i, x2i);
        int16x8_t t1r = vhsubq_s16(x0r, x2r), t1i = vhsubq_s16(x0i, x2i);
        int16x8_t t2r = vhaddq_s16(x1r, x3r), t2i = vhaddq_s16(x1i, x3i);
        int16x8_t t3r = vhsubq_s16(x1r, x3r), t3i = vhsubq_s16(x1i, x3i);

        int16x8_t y0r = vhaddq_s16(t0r, t2r), y0i = vhaddq_s16(t0i, t2i);
        int16x8_t y1r = vhaddq_s16(t1r, t3i), y1i = vhsubq_s16(t1i, t3r);
        int16x8_t y2r = vhsubq_s16(t0r, t2r), y2i = vhsubq_s16(t0i, t2i);
        int16x8_t y3r = vhsubq_s16(t1r, t3i), y3i = vhaddq_s16(t1i, t3r);

        int16x8_t z1r, z1i, z2r, z2i, z3r, z3i;
        cmul_q15_vec8(y1r, y1i, vld1q_s16(s_s0_w1r + off), vld1q_s16(s_s0_w1i + off), &z1r, &z1i);
        cmul_q15_vec8(y2r, y2i, vld1q_s16(s_s0_w2r + off), vld1q_s16(s_s0_w2i + off), &z2r, &z2i);
        cmul_q15_vec8(y3r, y3i, vld1q_s16(s_s0_w3r + off), vld1q_s16(s_s0_w3i + off), &z3r, &z3i);

        vst1q_s16(re + off,      y0r); vst1q_s16(im + off,      y0i);
        vst1q_s16(re + off + 16, z1r); vst1q_s16(im + off + 16, z1i);
        vst1q_s16(re + off + 32, z2r); vst1q_s16(im + off + 32, z2i);
        vst1q_s16(re + off + 48, z3r); vst1q_s16(im + off + 48, z3i);
    }

    /* Stage 1: stride=4, pair groups (0,16) and (32,48) into 8-lane NEON vectors. */
    const int16x8_t w1r = vld1q_s16(s_s1_w1r), w1i = vld1q_s16(s_s1_w1i);
    const int16x8_t w2r = vld1q_s16(s_s1_w2r), w2i = vld1q_s16(s_s1_w2i);
    const int16x8_t w3r = vld1q_s16(s_s1_w3r), w3i = vld1q_s16(s_s1_w3i);
    for (int g = 0; g < 64; g += 32) {
        int g1 = g + 16;
        int16x8_t x0r = vcombine_s16(vld1_s16(re + g +  0), vld1_s16(re + g1 +  0));
        int16x8_t x0i = vcombine_s16(vld1_s16(im + g +  0), vld1_s16(im + g1 +  0));
        int16x8_t x1r = vcombine_s16(vld1_s16(re + g +  4), vld1_s16(re + g1 +  4));
        int16x8_t x1i = vcombine_s16(vld1_s16(im + g +  4), vld1_s16(im + g1 +  4));
        int16x8_t x2r = vcombine_s16(vld1_s16(re + g +  8), vld1_s16(re + g1 +  8));
        int16x8_t x2i = vcombine_s16(vld1_s16(im + g +  8), vld1_s16(im + g1 +  8));
        int16x8_t x3r = vcombine_s16(vld1_s16(re + g + 12), vld1_s16(re + g1 + 12));
        int16x8_t x3i = vcombine_s16(vld1_s16(im + g + 12), vld1_s16(im + g1 + 12));

        int16x8_t t0r = vhaddq_s16(x0r, x2r), t0i = vhaddq_s16(x0i, x2i);
        int16x8_t t1r = vhsubq_s16(x0r, x2r), t1i = vhsubq_s16(x0i, x2i);
        int16x8_t t2r = vhaddq_s16(x1r, x3r), t2i = vhaddq_s16(x1i, x3i);
        int16x8_t t3r = vhsubq_s16(x1r, x3r), t3i = vhsubq_s16(x1i, x3i);

        int16x8_t y0r = vhaddq_s16(t0r, t2r), y0i = vhaddq_s16(t0i, t2i);
        int16x8_t y1r = vhaddq_s16(t1r, t3i), y1i = vhsubq_s16(t1i, t3r);
        int16x8_t y2r = vhsubq_s16(t0r, t2r), y2i = vhsubq_s16(t0i, t2i);
        int16x8_t y3r = vhsubq_s16(t1r, t3i), y3i = vhaddq_s16(t1i, t3r);

        int16x8_t z1r, z1i, z2r, z2i, z3r, z3i;
        cmul_q15_vec8(y1r, y1i, w1r, w1i, &z1r, &z1i);
        cmul_q15_vec8(y2r, y2i, w2r, w2i, &z2r, &z2i);
        cmul_q15_vec8(y3r, y3i, w3r, w3i, &z3r, &z3i);

        vst1_s16(re + g  +  0, vget_low_s16(y0r));  vst1_s16(im + g  +  0, vget_low_s16(y0i));
        vst1_s16(re + g1 +  0, vget_high_s16(y0r)); vst1_s16(im + g1 +  0, vget_high_s16(y0i));
        vst1_s16(re + g  +  4, vget_low_s16(z1r));  vst1_s16(im + g  +  4, vget_low_s16(z1i));
        vst1_s16(re + g1 +  4, vget_high_s16(z1r)); vst1_s16(im + g1 +  4, vget_high_s16(z1i));
        vst1_s16(re + g  +  8, vget_low_s16(z2r));  vst1_s16(im + g  +  8, vget_low_s16(z2i));
        vst1_s16(re + g1 +  8, vget_high_s16(z2r)); vst1_s16(im + g1 +  8, vget_high_s16(z2i));
        vst1_s16(re + g  + 12, vget_low_s16(z3r));  vst1_s16(im + g  + 12, vget_low_s16(z3i));
        vst1_s16(re + g1 + 12, vget_high_s16(z3r)); vst1_s16(im + g1 + 12, vget_high_s16(z3i));
    }

    /* Stage 2: stride=1, 2x8 NEON via vld4q_s16 / vst4q_s16. */
    for (int g = 0; g < 64; g += 32) {
        int16x8x4_t xr = vld4q_s16(re + g);
        int16x8x4_t xi = vld4q_s16(im + g);

        int16x8_t t0r = vhaddq_s16(xr.val[0], xr.val[2]), t0i = vhaddq_s16(xi.val[0], xi.val[2]);
        int16x8_t t1r = vhsubq_s16(xr.val[0], xr.val[2]), t1i = vhsubq_s16(xi.val[0], xi.val[2]);
        int16x8_t t2r = vhaddq_s16(xr.val[1], xr.val[3]), t2i = vhaddq_s16(xi.val[1], xi.val[3]);
        int16x8_t t3r = vhsubq_s16(xr.val[1], xr.val[3]), t3i = vhsubq_s16(xi.val[1], xi.val[3]);

        int16x8x4_t yr, yi;
        yr.val[0] = vhaddq_s16(t0r, t2r); yi.val[0] = vhaddq_s16(t0i, t2i);
        yr.val[1] = vhaddq_s16(t1r, t3i); yi.val[1] = vhsubq_s16(t1i, t3r);
        yr.val[2] = vhsubq_s16(t0r, t2r); yi.val[2] = vhsubq_s16(t0i, t2i);
        yr.val[3] = vhsubq_s16(t1r, t3i); yi.val[3] = vhaddq_s16(t1i, t3r);

        vst4q_s16(re + g, yr);
        vst4q_s16(im + g, yi);
    }
#else
    for (int j = 0; j < 16; j++) {
        int16_t y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i;
        radix4_bfly(re[j], im[j], re[j+16], im[j+16], re[j+32], im[j+32], re[j+48], im[j+48],
                    &y0r, &y0i, &y1r, &y1i, &y2r, &y2i, &y3r, &y3i);
        re[j] = y0r; im[j] = y0i;
        re[j+16] = q15_sat((int32_t)q15_mul(y1r, s_s0_w1r[j]) - (int32_t)q15_mul(y1i, s_s0_w1i[j]));
        im[j+16] = q15_sat((int32_t)q15_mul(y1r, s_s0_w1i[j]) + (int32_t)q15_mul(y1i, s_s0_w1r[j]));
        re[j+32] = q15_sat((int32_t)q15_mul(y2r, s_s0_w2r[j]) - (int32_t)q15_mul(y2i, s_s0_w2i[j]));
        im[j+32] = q15_sat((int32_t)q15_mul(y2r, s_s0_w2i[j]) + (int32_t)q15_mul(y2i, s_s0_w2r[j]));
        re[j+48] = q15_sat((int32_t)q15_mul(y3r, s_s0_w3r[j]) - (int32_t)q15_mul(y3i, s_s0_w3i[j]));
        im[j+48] = q15_sat((int32_t)q15_mul(y3r, s_s0_w3i[j]) + (int32_t)q15_mul(y3i, s_s0_w3r[j]));
    }
    for (int g = 0; g < 64; g += 16) {
        for (int j = 0; j < 4; j++) {
            int i0 = g + j;
            int16_t y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i;
            radix4_bfly(re[i0], im[i0], re[i0+4], im[i0+4], re[i0+8], im[i0+8], re[i0+12], im[i0+12],
                        &y0r, &y0i, &y1r, &y1i, &y2r, &y2i, &y3r, &y3i);
            re[i0] = y0r; im[i0] = y0i;
            re[i0+4]  = q15_sat((int32_t)q15_mul(y1r, s_s1_w1r[j]) - (int32_t)q15_mul(y1i, s_s1_w1i[j]));
            im[i0+4]  = q15_sat((int32_t)q15_mul(y1r, s_s1_w1i[j]) + (int32_t)q15_mul(y1i, s_s1_w1r[j]));
            re[i0+8]  = q15_sat((int32_t)q15_mul(y2r, s_s1_w2r[j]) - (int32_t)q15_mul(y2i, s_s1_w2i[j]));
            im[i0+8]  = q15_sat((int32_t)q15_mul(y2r, s_s1_w2i[j]) + (int32_t)q15_mul(y2i, s_s1_w2r[j]));
            re[i0+12] = q15_sat((int32_t)q15_mul(y3r, s_s1_w3r[j]) - (int32_t)q15_mul(y3i, s_s1_w3i[j]));
            im[i0+12] = q15_sat((int32_t)q15_mul(y3r, s_s1_w3i[j]) + (int32_t)q15_mul(y3i, s_s1_w3r[j]));
        }
    }
    for (int g = 0; g < 64; g += 4) {
        radix4_bfly(re[g], im[g], re[g+1], im[g+1], re[g+2], im[g+2], re[g+3], im[g+3],
                    &re[g], &im[g], &re[g+1], &im[g+1], &re[g+2], &im[g+2], &re[g+3], &im[g+3]);
    }
#endif

    /* Unrolled base-4 digit reversal: 6-bit index (a b c) -> (c b a), 24 distinct pairs. */
    FFT_SWAP_PAIR( 1, 16); FFT_SWAP_PAIR( 2, 32); FFT_SWAP_PAIR( 3, 48);
    FFT_SWAP_PAIR( 4,  4); /* no-op */
    FFT_SWAP_PAIR( 5, 20); FFT_SWAP_PAIR( 6, 36); FFT_SWAP_PAIR( 7, 52);
    FFT_SWAP_PAIR( 9, 24); FFT_SWAP_PAIR(10, 40); FFT_SWAP_PAIR(11, 56);
    FFT_SWAP_PAIR(13, 28); FFT_SWAP_PAIR(14, 44); FFT_SWAP_PAIR(15, 60);
    FFT_SWAP_PAIR(18, 33); FFT_SWAP_PAIR(19, 49);
    FFT_SWAP_PAIR(22, 37); FFT_SWAP_PAIR(23, 53);
    FFT_SWAP_PAIR(26, 41); FFT_SWAP_PAIR(27, 57);
    FFT_SWAP_PAIR(30, 45); FFT_SWAP_PAIR(31, 61);
    FFT_SWAP_PAIR(35, 50); FFT_SWAP_PAIR(39, 54);
    FFT_SWAP_PAIR(43, 58); FFT_SWAP_PAIR(47, 62);
}

#undef FFT_SWAP_PAIR

static void fft_symbol_scaled_buf(const int16_t *sr, const int16_t *si,
                                  int16_t out_re[64], int16_t out_im[64])
{
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    int16x8_t vmax = vdupq_n_s16(1);
    for (size_t i = 0; i < 64u; i += 8u) {
        int16x8_t ar = vabsq_s16(vld1q_s16(sr + i));
        int16x8_t ai = vabsq_s16(vld1q_s16(si + i));
        vmax = vmaxq_s16(vmax, vmaxq_s16(ar, ai));
    }
    int16_t peak = vmaxvq_s16(vmax);
    int sh = 0;
    while (sh < 5 && (peak << (sh + 1)) < 16384) sh++;
    if (sh == 0) {
        memcpy(out_re, sr, 64u * sizeof(int16_t));
        memcpy(out_im, si, 64u * sizeof(int16_t));
        ofdm_fft64_q15(out_re, out_im);
        return;
    }
    int16x8_t vsh = vdupq_n_s16((int16_t)sh);
    for (size_t i = 0; i < 64u; i += 8u) {
        vst1q_s16(out_re + i, vshlq_s16(vld1q_s16(sr + i), vsh));
        vst1q_s16(out_im + i, vshlq_s16(vld1q_s16(si + i), vsh));
    }
    ofdm_fft64_q15(out_re, out_im);
    int16x8_t vnsh = vdupq_n_s16((int16_t)(-sh));
    for (size_t i = 0; i < 64u; i += 8u) {
        vst1q_s16(out_re + i, vshlq_s16(vld1q_s16(out_re + i), vnsh));
        vst1q_s16(out_im + i, vshlq_s16(vld1q_s16(out_im + i), vnsh));
    }
#else
    int16_t peak = 1;
    for (size_t i = 0; i < 64u; i++) {
        int16_t ar = sr[i] < 0 ? (int16_t)(-sr[i]) : sr[i];
        int16_t ai = si[i] < 0 ? (int16_t)(-si[i]) : si[i];
        if (ar > peak) peak = ar;
        if (ai > peak) peak = ai;
    }
    int sh = 0;
    while (sh < 5 && (peak << (sh + 1)) < 16384) sh++;
    if (sh == 0) {
        memcpy(out_re, sr, 64u * sizeof(int16_t));
        memcpy(out_im, si, 64u * sizeof(int16_t));
        ofdm_fft64_q15(out_re, out_im);
        return;
    }
    for (size_t i = 0; i < 64u; i++) {
        out_re[i] = (int16_t)((uint16_t)sr[i] << sh);
        out_im[i] = (int16_t)((uint16_t)si[i] << sh);
    }
    ofdm_fft64_q15(out_re, out_im);
    for (size_t i = 0; i < 64u; i++) {
        out_re[i] = (int16_t)(out_re[i] >> sh);
        out_im[i] = (int16_t)(out_im[i] >> sh);
    }
#endif
}

static void fft_symbol_scaled(ofdm_rx_t *rx, size_t offset)
{
    fft_symbol_scaled_buf(rx->sig_re + offset, rx->sig_im + offset,
                          rx->fft_re, rx->fft_im);
}

/* Phase left on the 4 pilots {-21,-7,+7,+21}: theta0 at tone kbar, theta1 more for every tone above it. kbar is where the
 * weight of the pilots lies: 0 for a flat channel, off centre when some of them fade. */
static void track_pilots_f(const int64_t zr[4], const int64_t zi[4],
                           const int8_t exp_pol[4], float *theta0, float *theta1, float *kbar)
{
    static const float pk[4] = {-21.0f, -7.0f, 7.0f, 21.0f};
    static const float k_pi = (float)M_PI;
    static const float k_2pi = (float)(2.0 * M_PI);
    float w[4], wsum = 0.0f;
    float sr = 0.0f, si = 0.0f;
    float pr_a[4], pi_a[4];
    for (int i = 0; i < 4; i++) {
        float ep = (float)exp_pol[i];
        float pr = (float)zr[i] * ep;
        float pi = (float)zi[i] * ep;
        pr_a[i] = pr;
        pi_a[i] = pi;
        sr += pr;
        si += pi;
        w[i] = sqrtf(pr * pr + pi * pi);
        wsum += w[i];
    }
    float base = ofdm_atan2f(si, sr);
    float a[4], mean_a = 0.0f, mean_k = 0.0f;
    for (int i = 0; i < 4; i++) {
        a[i] = ofdm_atan2f(pi_a[i], pr_a[i]) - base;
        if (a[i] > k_pi) a[i] -= k_2pi;
        else if (a[i] < -k_pi) a[i] += k_2pi;
        mean_a += w[i] * a[i];
        mean_k += w[i] * pk[i];
    }
    if (wsum > 1e-3f) {
        mean_a /= wsum;
        mean_k /= wsum;
    } else {
        mean_a = 0.0f;
        mean_k = 0.0f;
    }
    float num_s = 0.0f, den_s = 0.0f;
    for (int i = 0; i < 4; i++) {
        const float dk = pk[i] - mean_k;
        num_s += w[i] * dk * (a[i] - mean_a);
        den_s += w[i] * dk * dk;
    }
    *theta0 = base + mean_a;
    *kbar = mean_k;
    float t1 = (den_s > 1e-3f) ? (num_s / den_s) : 0.0f;
    if (t1 > 0.20f) t1 = 0.20f;
    if (t1 < -0.20f) t1 = -0.20f;
    *theta1 = t1;
}

/* The clocks of the two ends differ, so over a long frame the symbols move against the FFT window: 40 ppm are four samples
 * in 10 ms. Every sample turns neighbouring tones by OFDM_SHIFT_RAD against each other. The window follows when the average
 * of the measured slope passes six tenths of a sample; what the pilots show plus the moves made is a straight line again. */
#define OFDM_SHIFT_RAD ((float)(2.0 * M_PI / OFDM_FFT_N))

typedef struct {
    int   shift; /* samples, negative = earlier */
    float avg;
} window_track_t;

/* th1: slope measured in symbol m. Returns it with the moves of the window taken out. */
static inline float window_follow(ofdm_rx_t *rx, window_track_t *w, size_t m, float th1)
{
    rx->win_shift[m] = (int8_t)w->shift;
    const float moved = (float)w->shift * OFDM_SHIFT_RAD;
    w->avg += (th1 - w->avg) * (1.0f / 16.0f);
    if (w->avg > 0.6f * OFDM_SHIFT_RAD && w->shift > -8) {
        w->shift--;
        w->avg -= OFDM_SHIFT_RAD;
    } else if (w->avg < -0.6f * OFDM_SHIFT_RAD && w->shift < 8) {
        w->shift++;
        w->avg += OFDM_SHIFT_RAD;
    }
    return th1 - moved;
}

/* Phase slope between neighbouring tones to remove from symbol m: the line through the burst and the window's position */
static inline float slope_at(const ofdm_rx_t *rx, size_t m, float th1_a, float th1_b, float mid_m)
{
    const float th1 = th1_a + th1_b * ((float)m - mid_m) + (float)rx->win_shift[m] * OFDM_SHIFT_RAD;
    return th1 > 0.20f ? 0.20f : th1 < -0.20f ? -0.20f : th1;
}

static inline int8_t to_llr4_f(float v, float inv_scale)
{
    float x = v * inv_scale;
    if (x > 7.0f) return 7;
    if (x < -7.0f) return -7;
    return (int8_t)lrintf(x);
}

/* What turns a symbol of the header back by the phase of its pilots. One angle for all tones: the header comes 80 to 240
 * samples after the training symbol of the channel estimate, too soon for the clocks to have moved the window, and a slope
 * read off four pilots of one symbol, one of them in a fade, turns the outer tones by up to a radian. */
static void header_rotation(const int64_t zr[4], const int64_t zi[4], const int8_t exp_pol[4], float *c, float *s)
{
    float sr = 0.0f, si = 0.0f;
    for (int i = 0; i < 4; i++) {
        sr += (float)zr[i] * (float)exp_pol[i];
        si += (float)zi[i] * (float)exp_pol[i];
    }
    const float ang = -ofdm_atan2f(si, sr);
    *c = cosf(ang);
    *s = sinf(ang);
}

/* Decode L-SIG (48 coded BPSK bits @ offset -> rate & length). Returns 0 if valid. */
static int decode_lsig(ofdm_rx_t *rx, size_t sym_off, int8_t pol,
                       uint8_t *out_rate, uint16_t *out_len)
{
    const uint8_t *d48 = ofdm_tbl_deint_48();
    fft_symbol_scaled(rx, sym_off);

    int64_t pr[4], pi[4];
    int8_t ep[4] = {pol, pol, pol, (int8_t)(-pol)};
    for (int i = 0; i < 4; i++) {
        int b = g_ofdm_pilot_idx[i];
        int64_t yr = rx->fft_re[b], yi = rx->fft_im[b];
        int64_t hr = rx->h_re[b], hi = rx->h_im[b];
        pr[i] = yr * hr + yi * hi;
        pi[i] = yi * hr - yr * hi;
    }
    float ca, sa;
    header_rotation(pr, pi, ep, &ca, &sa);

    float zr[48], zabs = 0.0f;
    for (int i = 0; i < 48; i++) {
        int b = g_ofdm_data_idx_48[i];
        float yr = (float)rx->fft_re[b], yi = (float)rx->fft_im[b];
        float hr = (float)rx->h_re[b], hi = (float)rx->h_im[b];
        float er = yr * hr + yi * hi;
        float ei = yi * hr - yr * hi;
        zr[i] = er * ca - ei * sa;
        zabs += fabsf(zr[i]);
    }
    float inv_sc = zabs > 1.0f ? (4.5f * 48.0f / zabs) : 1.0f;
    int8_t llr48[48];
    for (int k = 0; k < 48; k++) {
        llr48[k] = to_llr4_f(zr[d48[k]], inv_sc);
    }
    uint8_t bits[24];
    uint64_t dec[24];
    ofdm_viterbi_decode_r12(llr48, 24u, dec, bits, 1);

    int par = 0;
    for (int i = 0; i <= 17; i++) par ^= bits[i];
    if (par != 0 || bits[4] != 0) return -1;
    uint8_t rate = (uint8_t)(bits[0] | (bits[1] << 1) | (bits[2] << 2) | (bits[3] << 3));
    uint16_t len = 0;
    for (int i = 0; i < 12; i++) len |= (uint16_t)((bits[5 + i] & 1u) << i);
    if (len < 14u || len > OFDM_MAX_PSDU_BYTES) return -1;
    *out_rate = rate;
    *out_len = len;
    return 0;
}

/* arctan by the polynomial 4.4.49 of Abramowitz and Stegun */
float ofdm_atan2f(float y, float x)
{
    const float ax = fabsf(x), ay = fabsf(y);
    const float hi = ax > ay ? ax : ay, lo = ax > ay ? ay : ax;
    if (hi == 0.0f) return 0.0f;
    const float a = lo / hi, s = a * a;
    float r = ((((((((0.0028662257f * s - 0.0161657367f) * s + 0.0429096138f) * s - 0.0752896400f) * s
                   + 0.1065626393f) * s - 0.1420889944f) * s + 0.1999355085f) * s - 0.3333314528f) * s) * a + a;
    if (ay > ax) r = (float)M_PI_2 - r;
    if (x < 0.0f) r = (float)M_PI - r;
    return y < 0.0f ? -r : r;
}

/* How the Data field of a frame is sent */
typedef struct {
    uint8_t  is_ht;
    uint8_t  mcs_or_rate;  /* as in ofdm_pkt_meta_t */
    uint8_t  bpsc;         /* coded bits on a tone: 1 = BPSK, 2 = QPSK, 4 = 16-QAM, 6 = 64-QAM */
    uint8_t  rate;         /* ofdm_code_rate_t */
    uint8_t  stbc;
    uint16_t psdu_len;
    uint8_t  ldpc;
    uint8_t  sym_n;        /* samples of a data symbol: the FFT and a guard interval of 16, or of 8 when it is short */
    const int8_t  *tones;
    const uint8_t *deint;  /* where in a symbol each coded bit is, for the convolutional code only; not for 64-QAM */
    size_t   n_tones, n_cbps, n_dbps, n_syms, info_bits;
    ofdm_ldpc_plan_t plan; /* with ldpc */
} data_mode_t;

/* The numbers that follow from the rate and the length. Returns 0 when the frame fits the buffers. */
static int mode_sizes(data_mode_t *md)
{
    static const uint8_t num[] = {1u, 2u, 3u, 5u}, den[] = {2u, 3u, 4u, 6u}; /* by ofdm_code_rate_t */
    const size_t step = md->stbc ? 2u : 1u; /* symbols are sent in pairs with STBC */
    md->n_cbps = md->n_tones * md->bpsc;
    md->n_dbps = md->n_cbps * num[md->rate] / den[md->rate];
    if (md->ldpc) {
        if (ofdm_ldpc_plan(md->psdu_len, (uint32_t)md->n_cbps, md->rate, (unsigned)step, &md->plan) != 0) return -1;
        md->n_syms = md->plan.n_sym;
        md->info_bits = md->plan.n_pld;
        return md->plan.n_avbits <= OFDM_MAX_CODED_BITS && md->info_bits <= OFDM_MAX_INFO_BITS && md->n_syms <= OFDM_MAX_DATA_SYMS ? 0 : -1;
    }
    md->info_bits = 16u + (size_t)md->psdu_len * 8u + 6u;
    md->n_syms = step * ((md->info_bits + step * md->n_dbps - 1u) / (step * md->n_dbps));
    return md->n_syms * md->n_cbps <= OFDM_MAX_CODED_BITS && md->n_syms * md->n_dbps <= OFDM_MAX_INFO_BITS &&
           md->n_syms <= OFDM_MAX_DATA_SYMS ? 0 : -1;
}

/* The L-SIG of any OFDM frame, HT or not, gives the time it takes. An HT header gives it again: the later end counts, or
 * the rest of a frame with a wrong L-SIG would be searched for another one. */
static void note_frame_end(ofdm_rx_t *rx, size_t lsig_sym_start, uint8_t rate, uint16_t len)
{
    /* Data bits in a symbol by the four RATE bits, first bit lowest */
    static const uint8_t n_dbps[16] = {[0xB] = 24, [0xF] = 36, [0xA] = 48, [0xE] = 72, [0x9] = 96, [0xD] = 144, [0x8] = 192, [0xC] = 216};
    if (!n_dbps[rate & 15u]) return;
    const size_t n_sym = (16u + 8u * (size_t)len + 6u + n_dbps[rate & 15u] - 1u) / n_dbps[rate & 15u];
    rx->frame_end_10m = lsig_sym_start + (1u + n_sym) * OFDM_SYM_N;
}

/* First sample of the FFT window in a data symbol: two samples before the guard interval ends */
static inline size_t window_start(const data_mode_t *md)
{
    return md->sym_n - OFDM_FFT_N - 2u;
}

static void note_ht_end(ofdm_rx_t *rx, size_t lsig_sym_start, data_mode_t *md)
{
    if (mode_sizes(md) != 0) return;
    const size_t end = lsig_sym_start + (md->stbc ? 6u : 5u) * OFDM_SYM_N + md->n_syms * md->sym_n;
    if (end > rx->frame_end_10m) rx->frame_end_10m = end;
}

static data_mode_t legacy_mode(uint8_t rate, uint16_t psdu_len)
{
    data_mode_t md = {.mcs_or_rate = rate, .bpsc = 2u, .rate = OFDM_RATE_34, .psdu_len = psdu_len,
                      .tones = g_ofdm_data_idx_48, .n_tones = 48u, .sym_n = OFDM_SYM_N, .deint = ofdm_tbl_deint_96()};
    return md;
}

static uint32_t bits_lsb_first(const uint8_t *bits, unsigned n)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint32_t)(bits[i] & 1u) << i;
    return v;
}

/* bits: HT-SIG after the Viterbi decoder. Returns 1 and the mode when the frame can be decoded, else -1. */
static int parse_htsig(ofdm_rx_t *rx, const uint8_t bits[48], data_mode_t *md)
{
    static const uint8_t bpsc[8] = {1u, 2u, 2u, 4u, 4u, 6u, 6u, 6u};
    static const uint8_t rate[8] = {OFDM_RATE_12, OFDM_RATE_12, OFDM_RATE_34, OFDM_RATE_12,
                                    OFDM_RATE_34, OFDM_RATE_23, OFDM_RATE_34, OFDM_RATE_56};
    const uint8_t crc = ofdm_htsig_crc8(bits, 34u);
    uint8_t got = 0;
    for (int i = 0; i < 8; i++) got = (uint8_t)((got << 1) | (bits[34 + i] & 1u));
    if (crc != got) return -1;

    const uint32_t mcs = bits_lsb_first(bits, 7u), len = bits_lsb_first(bits + 8, 16u);
    const uint32_t stbc = bits_lsb_first(bits + 28, 2u), ldpc = bits[30] & 1u, sgi = bits[31] & 1u;
    const uint32_t wide = bits[7] & 1u, extension_streams = bits_lsb_first(bits + 32, 2u);
    if (wide) rx->stats.ht_wide++;
    else if (mcs > 7u || stbc > 1u || extension_streams) rx->stats.ht_streams++;
    if (wide || mcs > 7u || stbc > 1u || extension_streams) return -1;
    rx->stats.ht_stbc += stbc != 0u;
    rx->stats.ht_ldpc += ldpc;
    rx->stats.ht_sgi += sgi;
    if (len < 14u || len > OFDM_MAX_PSDU_BYTES) return -1;

    memset(md, 0, sizeof(*md));
    md->is_ht = 1u;
    md->mcs_or_rate = (uint8_t)mcs;
    md->bpsc = bpsc[mcs];
    md->rate = rate[mcs];
    md->stbc = (uint8_t)stbc;
    md->ldpc = (uint8_t)ldpc;
    md->sym_n = sgi ? OFDM_FFT_N + 8u : OFDM_SYM_N;
    md->psdu_len = (uint16_t)len;
    md->tones = g_ofdm_data_idx_52;
    md->n_tones = 52u;
    md->deint = md->bpsc == 4u ? ofdm_tbl_deint_208() : md->bpsc == 2u ? ofdm_tbl_deint_104() : ofdm_tbl_deint_52();
    rx->last_htsig_mcs = (uint8_t)mcs;
    return 1;
}

/* Check Q-BPSK rotation on HT-SIG1 and decode 48-bit HT-SIG if present.
 * Returns 1 if valid HT-SIG decoded, 0 if legacy 11a (BPSK), -1 if invalid HT-SIG. */
static int check_and_decode_htsig(ofdm_rx_t *rx, size_t sym1_off, size_t sym2_off,
                                  int force_ht, data_mode_t *md)
{
    const uint8_t *d48 = ofdm_tbl_deint_48();
    int8_t llr96[96];
    float re_e = 0.0f, im_e = 0.0f;

    for (int s = 0; s < 2; s++) {
        size_t off = (s == 0) ? sym1_off : sym2_off;
        int8_t pol = g_ofdm_pilot_pol[1 + s];
        fft_symbol_scaled(rx, off);
        int64_t pr[4], pi[4];
        int8_t ep[4] = {pol, pol, pol, (int8_t)(-pol)};
        for (int i = 0; i < 4; i++) {
            int b = g_ofdm_pilot_idx[i];
            int64_t yr = rx->fft_re[b], yi = rx->fft_im[b];
            int64_t hr = rx->h_re[b], hi = rx->h_im[b];
            pr[i] = yr * hr + yi * hi;
            pi[i] = yi * hr - yr * hi;
        }
        float ca, sa;
        header_rotation(pr, pi, ep, &ca, &sa);

        float zr[48], zi[48], zabs = 0.0f;
        for (int i = 0; i < 48; i++) {
            int b = g_ofdm_data_idx_48[i];
            float yr = (float)rx->fft_re[b], yi = (float)rx->fft_im[b];
            float hr = (float)rx->h_re[b], hi = (float)rx->h_im[b];
            float er = yr * hr + yi * hi;
            float ei = yi * hr - yr * hi;
            zr[i] = er * ca - ei * sa;
            zi[i] = er * sa + ei * ca;
            if (s == 0) {
                re_e += zr[i] * zr[i];
                im_e += zi[i] * zi[i];
            }
            zabs += fabsf(zi[i]);
        }
        if (s == 0 && !force_ht && im_e <= re_e * 1.5f) {
            return 0; /* Legacy 802.11a BPSK */
        }
        float inv_sc = zabs > 1.0f ? (4.5f * 48.0f / zabs) : 1.0f;
        for (int k = 0; k < 48; k++) {
            llr96[s * 48 + k] = to_llr4_f(zi[d48[k]], inv_sc);
        }
    }

    uint8_t bits[48];
    uint64_t dec[48];
    ofdm_viterbi_decode_r12(llr96, 48u, dec, bits, 1);
    return parse_htsig(rx, bits, md);
}

/* 64-tap complex cross-correlation sum_{k=0..63} a[k] * conj(ltf[k]) using NEON vmlal_s16. */
static inline void ltf_dot64(const int16_t *ar, const int16_t *ai,
                             const int16_t *lr, const int16_t *li,
                             int64_t *out_r, int64_t *out_i)
{
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    int32x4_t cr0 = vdupq_n_s32(0), cr1 = vdupq_n_s32(0);
    int32x4_t ci0 = vdupq_n_s32(0), ci1 = vdupq_n_s32(0);
    for (size_t k = 0; k < 64u; k += 8u) {
        int16x8_t a_r = vld1q_s16(ar + k);
        int16x8_t a_i = vld1q_s16(ai + k);
        int16x8_t l_r = vld1q_s16(lr + k);
        int16x8_t l_i = vld1q_s16(li + k);
        cr0 = vmlal_s16(cr0, vget_low_s16(a_r), vget_low_s16(l_r));
        cr0 = vmlal_s16(cr0, vget_low_s16(a_i), vget_low_s16(l_i));
        cr1 = vmlal_high_s16(cr1, a_r, l_r);
        cr1 = vmlal_high_s16(cr1, a_i, l_i);
        ci0 = vmlal_s16(ci0, vget_low_s16(a_i), vget_low_s16(l_r));
        ci0 = vmlsl_s16(ci0, vget_low_s16(a_r), vget_low_s16(l_i));
        ci1 = vmlal_high_s16(ci1, a_i, l_r);
        ci1 = vmlsl_high_s16(ci1, a_r, l_i);
    }
    *out_r = (int64_t)vaddvq_s32(vaddq_s32(cr0, cr1));
    *out_i = (int64_t)vaddvq_s32(vaddq_s32(ci0, ci1));
#else
    int64_t cr = 0, ci = 0;
    for (size_t k = 0; k < 64u; k++) {
        int64_t a_r = ar[k], a_i = ai[k], b_r = lr[k], b_i = li[k];
        cr += a_r * b_r + a_i * b_i;
        ci += a_i * b_r - a_r * b_i;
    }
    *out_r = cr;
    *out_i = ci;
#endif
}

/* Joint normalized L-LTF1 + L-LTF2 matched-filter search over [lo, hi).
 * Uses O(1) prefix energy sum + squared metric at every sample + exact fine window (+/-3).
 * The peak is one sample wide (52 of 64 carriers): with a step of 2 a peak that falls between two tries is missed and the frame is lost. */
static int find_ltf12_norm(const int16_t *re, const int16_t *im, size_t n,
                           size_t lo, size_t hi,
                           const int16_t *ltf_re, const int16_t *ltf_im,
                           const int64_t *psum, float inv_ltf_e,
                           size_t *out_ltf1, float *out_corr)
{
    if (hi + 128u > n) hi = (n > 128u) ? (n - 128u) : 0u;
    if (hi <= lo) return -1;

    float best_sq = 0.0f;
    size_t coarse_pos = lo;
    for (size_t pos = lo; pos < hi; pos++) {
        int64_t e1 = psum[pos + 64u] - psum[pos];
        int64_t e2 = psum[pos + 128u] - psum[pos + 64u];
        if (e1 <= 0 || e2 <= 0) continue;
        int64_t c1r, c1i, c2r, c2i;
        ltf_dot64(re + pos, im + pos, ltf_re, ltf_im, &c1r, &c1i);
        ltf_dot64(re + pos + 64u, im + pos + 64u, ltf_re, ltf_im, &c2r, &c2i);
        float s1 = ((float)c1r * (float)c1r + (float)c1i * (float)c1i) / (float)e1;
        float s2 = ((float)c2r * (float)c2r + (float)c2i * (float)c2i) / (float)e2;
        float m_sq = s1 + s2;
        if (m_sq > best_sq) {
            best_sq = m_sq;
            coarse_pos = pos;
        }
    }

    size_t f_lo = (coarse_pos > lo + 3u) ? (coarse_pos - 3u) : lo;
    size_t f_hi = coarse_pos + 4u;
    if (f_hi > hi) f_hi = hi;

    float best = 0.0f;
    size_t best_pos = coarse_pos;
    for (size_t pos = f_lo; pos < f_hi; pos++) {
        int64_t e1 = psum[pos + 64u] - psum[pos];
        int64_t e2 = psum[pos + 128u] - psum[pos + 64u];
        if (e1 <= 0 || e2 <= 0) continue;
        int64_t c1r, c1i, c2r, c2i;
        ltf_dot64(re + pos, im + pos, ltf_re, ltf_im, &c1r, &c1i);
        ltf_dot64(re + pos + 64u, im + pos + 64u, ltf_re, ltf_im, &c2r, &c2i);
        float m1 = sqrtf((float)c1r * (float)c1r + (float)c1i * (float)c1i) /
                   sqrtf((float)e1) * inv_ltf_e;
        float m2 = sqrtf((float)c2r * (float)c2r + (float)c2i * (float)c2i) /
                   sqrtf((float)e2) * inv_ltf_e;
        float m = 0.5f * (m1 + m2);
        if (m > best) {
            best = m;
            best_pos = pos;
        }
    }
    *out_ltf1 = best_pos;
    *out_corr = best;
    return 0;
}

/* May the L-LTF channel be averaged with the HT-LTF one? A transmitter with two chains delays the second by 200 ns in the
 * legacy part and by 400 ns in the HT part, so the two channels differ by more than a common phase. Compares what is left
 * after that phase with what the noise explains: sigma2 a tone in the HT-LTF, half of it in the mean of the two L-LTFs. */
static int ltf_same_channel(const int16_t lr[64], const int16_t li[64], const int16_t hr[64], const int16_t hi[64],
                            int16_t ur, int16_t ui, double sigma2)
{
    double left = 0.0, all = 0.0;
    int n = 0;
    for (int k = 0; k < 64; k++) {
        const int32_t hv = g_ofdm_htltf_freq[k];
        if (!hv || !g_ofdm_lltf_freq[k]) continue;
        const double dr = (double)(hr[k] * hv) - ((double)lr[k] * ur - (double)li[k] * ui) / 32767.0;
        const double di = (double)(hi[k] * hv) - ((double)lr[k] * ui + (double)li[k] * ur) / 32767.0;
        left += dr * dr + di * di;
        all += (double)hr[k] * hr[k] + (double)hi[k] * hi[k];
        n++;
    }
    return left <= 2.0 * 1.5 * sigma2 * n + 0.01 * all;
}

/* Linear least-squares fit y(x) = a + b * (x - x_mean) for n points x = 0..n-1. */
static void fit_linear_f(const float *y, size_t n, float *out_mean, float *out_slope)
{
    if (n == 0) { *out_mean = 0.0f; *out_slope = 0.0f; return; }
    float xm = 0.5f * (float)(n - 1u);
    float ym = 0.0f;
    for (size_t i = 0; i < n; i++) ym += y[i];
    ym /= (float)n;
    float num = 0.0f, den = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float dx = (float)i - xm;
        num += dx * (y[i] - ym);
        den += dx * dx;
    }
    *out_mean = ym;
    *out_slope = (den > 1e-6f) ? (num / den) : 0.0f;
}

/* pil_th0 -> pil_th0_sm. The pilots give the phase where their weight lies, which changes from symbol to symbol; the line
 * of the slopes takes it to the centre tone. */
static void smooth_phase(ofdm_rx_t *rx, size_t actual_syms, int qam, float th1_a, float th1_b, float mid_m)
{
    static const float k_pi = (float)M_PI;
    static const float k_2pi = (float)(2.0 * M_PI);
    for (size_t m = 0; m < actual_syms; m++) {
        const float th0 = rx->pil_th0[m] - slope_at(rx, m, th1_a, th1_b, mid_m) * rx->pil_k[m];
        float d = m > 0 ? th0 - rx->pil_th0[m - 1u] : 0.0f;
        while (d > k_pi) d -= k_2pi;
        while (d < -k_pi) d += k_2pi;
        rx->pil_th0[m] = m > 0 ? rx->pil_th0[m - 1u] + d : th0;
    }
    /* Pilot CPE smoothing. 16-QAM (MCS3/MCS4) uses a burst-wide linear least-squares trend:
     * on long real-RF 16-QAM packets the 4-pilot phase estimate is noisy and a 5-symbol
     * moving average leaves enough per-symbol jitter to lose FCS. QPSK/legacy keeps the
     * proven 5-symbol centered MA (exact on linear drift and robust to pilot outliers). */
    if (!qam) {
        if (actual_syms <= 2u) {
            for (size_t m = 0; m < actual_syms; m++) rx->pil_th0_sm[m] = rx->pil_th0[m];
        } else if (actual_syms < 5u) {
            float ym = 0.0f, sl = 0.0f;
            fit_linear_f(rx->pil_th0, actual_syms, &ym, &sl);
            float xm = 0.5f * (float)(actual_syms - 1u);
            for (size_t m = 0; m < actual_syms; m++) {
                rx->pil_th0_sm[m] = ym + sl * ((float)m - xm);
            }
        } else {
            float l_ym = 0.0f, l_sl = 0.0f;
            fit_linear_f(rx->pil_th0, 5u, &l_ym, &l_sl);
            rx->pil_th0_sm[0] = l_ym + l_sl * (-2.0f);
            rx->pil_th0_sm[1] = l_ym + l_sl * (-1.0f);
            for (size_t m = 2u; m + 2u < actual_syms; m++) {
                rx->pil_th0_sm[m] = 0.2f * (rx->pil_th0[m - 2u] + rx->pil_th0[m - 1u] +
                                            rx->pil_th0[m] + rx->pil_th0[m + 1u] +
                                            rx->pil_th0[m + 2u]);
            }
            float r_ym = 0.0f, r_sl = 0.0f;
            fit_linear_f(rx->pil_th0 + (actual_syms - 5u), 5u, &r_ym, &r_sl);
            rx->pil_th0_sm[actual_syms - 2u] = r_ym + r_sl * 1.0f;
            rx->pil_th0_sm[actual_syms - 1u] = r_ym + r_sl * 2.0f;
        }
    } else if (actual_syms <= 2u) {
        for (size_t m = 0; m < actual_syms; m++) rx->pil_th0_sm[m] = rx->pil_th0[m];
    } else {
        float c_ym = 0.0f, c_sl = 0.0f;
        fit_linear_f(rx->pil_th0, actual_syms, &c_ym, &c_sl);
        float c_xm = 0.5f * (float)(actual_syms - 1u);
        for (size_t m = 0; m < actual_syms; m++) {
            rx->pil_th0_sm[m] = c_ym + c_sl * ((float)m - c_xm);
        }
    }
}

/* The slope over the tones grows from the training symbol on, one symbol before the data, by what the clocks differ:
 * th1(m) = th1_a + th1_b * (m - mid) = th1_b * (m + 1). What the pilots show has a constant on top, the error of the channel
 * estimate at four tones. It is fitted too, against the noise of two training symbols, and left out: it is wrong for all
 * the other tones. */
static void fit_slope(const ofdm_rx_t *rx, size_t actual_syms, float *th1_a, float *th1_b, float *mid_m)
{
    /* Clocks 100 ppm apart; the standard allows 40. */
    const float most = 100e-6f * (float)OFDM_SYM_N * OFDM_SHIFT_RAD;
    const float n = (float)actual_syms, s1 = 0.5f * n * (n + 1.0f), s2 = s1 * (2.0f * n + 1.0f) / 3.0f;
    float sy = 0.0f, sxy = 0.0f;
    for (size_t m = 0; m < actual_syms; m++) {
        sy += rx->pil_th1[m];
        sxy += (float)(m + 1u) * rx->pil_th1[m];
    }
    const float den = (n + 2.0f) * s2 - s1 * s1;
    const float grow = den > 0.0f ? ((n + 2.0f) * sxy - s1 * sy) / den : 0.0f;
    *th1_b = fminf(most, fmaxf(-most, grow));
    *mid_m = 0.5f * (n - 1.0f);
    *th1_a = *th1_b * (*mid_m + 1.0f);
}

static inline void compute_sfo_lut(int16_t sfo_re[56], int16_t sfo_im[56],
                                   const int8_t k_arr[56], size_t n_tones,
                                   float th1, const int16_t *cos_lut, const int16_t *sin_lut)
{
    const float rad_to_lut = (float)OFDM_TRIG_LUT_N / (float)(2.0 * M_PI);
    for (size_t i = 0; i < 56u; i++) {
        if (i < n_tones) {
            float ang = -th1 * (float)k_arr[i];
            int32_t lidx = (int32_t)lrintf(ang * rad_to_lut) & (int32_t)(OFDM_TRIG_LUT_N - 1u);
            sfo_re[i] = cos_lut[lidx];
            sfo_im[i] = sin_lut[lidx];
        } else {
            sfo_re[i] = 32767;
            sfo_im[i] = 0;
        }
    }
}

/* Above this SNR (power ratio, 27 dB) the errors are no longer those of the noise seen in the training symbols. */
#define SOFT_SNR_MAX 500.0

/* The points of a constellation, on one axis and in units of half the distance between neighbours, are the odd numbers up to
 * this one. BPSK leaves the other axis empty. */
static inline int highest_level(unsigned bpsc)
{
    return bpsc == 6u ? 7 : bpsc == 4u ? 3 : 1;
}

/* Mean power of the points in the same units */
static inline int point_power(unsigned bpsc)
{
    return bpsc == 6u ? 42 : bpsc == 4u ? 10 : (int)bpsc;
}

/* Soft-bit steps from one unit of those to the next, on a carrier of mean power. The soft bits hold +-7: a fixed scale that
 * suits the mean carrier rounds the carriers in the notches of an echo to zero, although at a high SNR they still carry good
 * bits. So a step is worth at most 1/0.3 of a unit of log-likelihood, which is 4*snr/k2 times the level.
 * snr: of the mean carrier. */
static double level_steps(const ofdm_rx_t *rx, unsigned bpsc, double snr)
{
    /* The distortion of a compressed power amplifier does not show in the training symbols. */
    if (bpsc >= 4u && rx->last_pa_compressed) return 3.0;
    const double fixed = bpsc == 2u ? 3.5355339059327378 : 5.0;
    const double from_noise = 0.3 * 4.0 * fmin(snr, SOFT_SNR_MAX) / point_power(bpsc);
    return fmax(fixed, from_noise);
}

/* Nearest point on one axis; z in those units */
static inline int nearest_level(double z, int highest)
{
    int v = 2 * (int)(fabs(z) * 0.5) + 1;
    if (v > highest) v = highest;
    return z < 0.0 ? -v : v;
}

static void compute_hdd_from_derotated(ofdm_rx_t *rx, size_t actual_syms,
                                       size_t n_data_tones,
                                       int16_t h_cur_re[56], int16_t h_cur_im[56],
                                       unsigned bpsc)
{
    int32_t h_acc_re[56] __attribute__((aligned(16)));
    int32_t h_acc_im[56] __attribute__((aligned(16)));
    memset(h_acc_re, 0, sizeof(h_acc_re));
    memset(h_acc_im, 0, sizeof(h_acc_im));

    if (bpsc != 2u) {
        /* 2-iteration joint 52-tone DD-CPE + exact LS channel update from the nearest points s, k2 = E[|s|^2]:
         *   H_new[i] = (4*k2*H_init[i] + sum(Y*conj(s)) * sqrt(k2)) / (4*k2 + sum(|s|^2))
         * The estimate from the training symbols counts as 4 data symbols. */
        const int top = highest_level(bpsc);
        const int64_t k2 = point_power(bpsc);
        const double k = sqrt((double)k2);
        const int64_t k_q15 = llrint(k * 32768.0);
        const int16_t *sin_lut = ofdm_tbl_sin_q15();
        const int16_t *cos_lut = ofdm_tbl_cos_q15();
        const float rad_to_lut = (float)OFDM_TRIG_LUT_N / (float)(2.0 * M_PI);

        int16_t h_init_re[56], h_init_im[56];
        memcpy(h_init_re, h_cur_re, sizeof(h_init_re));
        memcpy(h_init_im, h_cur_im, sizeof(h_init_im));

        for (int it = 0; it < 2; it++) {
            double to_units[56];
            for (size_t i = 0; i < n_data_tones; i++) {
                double h2 = (double)h_cur_re[i] * h_cur_re[i] +
                            (double)h_cur_im[i] * h_cur_im[i];
                to_units[i] = h2 > 0.0 ? k / h2 : 0.0;
            }
            /* 1) Refine per-symbol CPE using all 52 data tones (13x less noise than 4 pilots). */
            for (size_t m = 0; m < actual_syms; m++) {
                double c_re = 0.0, c_im = 0.0;
                for (size_t i = 0; i < n_data_tones; i++) {
                    int16_t yr = rx->sym_re[m][i], yi = rx->sym_im[m][i];
                    int64_t hr = h_cur_re[i], hi = h_cur_im[i];
                    double zr = (double)((int64_t)yr * hr + (int64_t)yi * hi);
                    double zi = (double)((int64_t)yi * hr - (int64_t)yr * hi);
                    const double sr = nearest_level(zr * to_units[i], top);
                    const double si = bpsc == 1u ? 0.0 : nearest_level(zi * to_units[i], top);
                    c_re += zr * sr + zi * si;
                    c_im += zi * sr - zr * si;
                }
                if (c_re * c_re + c_im * c_im > 1.0) {
                    float dph = ofdm_atan2f((float)c_im, (float)c_re);
                    int32_t cidx = (int32_t)lrintf(-dph * rad_to_lut) &
                                   (int32_t)(OFDM_TRIG_LUT_N - 1u);
                    int16_t c0 = cos_lut[cidx];
                    int16_t s0 = sin_lut[cidx];
                    for (size_t i = 0; i < n_data_tones; i++) {
                        int16_t yr = rx->sym_re[m][i], yi = rx->sym_im[m][i];
                        rx->sym_re[m][i] = q15_sat((int32_t)q15_mul(yr, c0) - (int32_t)q15_mul(yi, s0));
                        rx->sym_im[m][i] = q15_sat((int32_t)q15_mul(yr, s0) + (int32_t)q15_mul(yi, c0));
                    }
                }
            }
            /* 2) Exact LS per-tone channel update using sum(sr^2 + si^2). */
            int64_t acc_r[56], acc_i[56], x2_acc[56];
            memset(acc_r, 0, sizeof(acc_r));
            memset(acc_i, 0, sizeof(acc_i));
            memset(x2_acc, 0, sizeof(x2_acc));
            for (size_t m = 0; m < actual_syms; m++) {
                for (size_t i = 0; i < n_data_tones; i++) {
                    int16_t yr = rx->sym_re[m][i], yi = rx->sym_im[m][i];
                    int64_t hr = h_cur_re[i], hi = h_cur_im[i];
                    double zr = (double)((int64_t)yr * hr + (int64_t)yi * hi);
                    double zi = (double)((int64_t)yi * hr - (int64_t)yr * hi);
                    const int32_t sr = nearest_level(zr * to_units[i], top);
                    const int32_t si = bpsc == 1u ? 0 : nearest_level(zi * to_units[i], top);
                    acc_r[i] += (int64_t)sr * yr + (int64_t)si * yi;
                    acc_i[i] += (int64_t)sr * yi - (int64_t)si * yr;
                    x2_acc[i] += (int64_t)(sr * sr + si * si);
                }
            }
            for (size_t i = 0; i < n_data_tones; i++) {
                int64_t ddr = (acc_r[i] * k_q15 + 16384LL) >> 15;
                int64_t ddi = (acc_i[i] * k_q15 + 16384LL) >> 15;
                int64_t denom = 4 * k2 + x2_acc[i];
                int64_t nr = ((int64_t)h_init_re[i] * 4 * k2 + ddr) / denom;
                int64_t ni = ((int64_t)h_init_im[i] * 4 * k2 + ddi) / denom;
                h_cur_re[i] = q15_sat((int32_t)nr);
                h_cur_im[i] = q15_sat((int32_t)ni);
            }
        }
        return;
    }

    for (size_t m = 0; m < actual_syms; m++) {
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
        const int32x4_t z32 = vdupq_n_s32(0);
        for (size_t i = 0; i < 56u; i += 8u) {
            int16x8_t yr = vld1q_s16(rx->sym_re[m] + i);
            int16x8_t yi = vld1q_s16(rx->sym_im[m] + i);
            int16x8_t hr = vld1q_s16(h_cur_re + i);
            int16x8_t hi = vld1q_s16(h_cur_im + i);
            /* Exact 32-bit signs of Y * conj(H): zero Q15 underflow on weak/medium signals. */
            int32x4_t zr0 = vmlal_s16(vmull_s16(vget_low_s16(yr), vget_low_s16(hr)),
                                      vget_low_s16(yi), vget_low_s16(hi));
            int32x4_t zr1 = vmlal_high_s16(vmull_high_s16(yr, hr), yi, hi);
            int32x4_t zi0 = vmlsl_s16(vmull_s16(vget_low_s16(yi), vget_low_s16(hr)),
                                      vget_low_s16(yr), vget_low_s16(hi));
            int32x4_t zi1 = vmlsl_high_s16(vmull_high_s16(yi, hr), yr, hi);
            uint16x8_t mr = vcombine_u16(vmovn_u32(vcgeq_s32(zr0, z32)),
                                         vmovn_u32(vcgeq_s32(zr1, z32)));
            uint16x8_t mi = vcombine_u16(vmovn_u32(vcgeq_s32(zi0, z32)),
                                         vmovn_u32(vcgeq_s32(zi1, z32)));
            /* sr * yr + si * yi  and  sr * yi - si * yr in exact int32 (zero multiply). */
            int16x8_t syr = vbslq_s16(mr, yr, vqnegq_s16(yr));
            int16x8_t syi = vbslq_s16(mi, yi, vqnegq_s16(yi));
            int16x8_t syi_r = vbslq_s16(mr, yi, vqnegq_s16(yi));
            int16x8_t syr_i = vbslq_s16(mi, yr, vqnegq_s16(yr));
            int32x4_t ar0 = vaddq_s32(vmovl_s16(vget_low_s16(syr)), vmovl_s16(vget_low_s16(syi)));
            int32x4_t ar1 = vaddq_s32(vmovl_high_s16(syr), vmovl_high_s16(syi));
            int32x4_t ai0 = vsubq_s32(vmovl_s16(vget_low_s16(syi_r)), vmovl_s16(vget_low_s16(syr_i)));
            int32x4_t ai1 = vsubq_s32(vmovl_high_s16(syi_r), vmovl_high_s16(syr_i));
            vst1q_s32(h_acc_re + i,      vaddq_s32(vld1q_s32(h_acc_re + i),      ar0));
            vst1q_s32(h_acc_re + i + 4u, vaddq_s32(vld1q_s32(h_acc_re + i + 4u), ar1));
            vst1q_s32(h_acc_im + i,      vaddq_s32(vld1q_s32(h_acc_im + i),      ai0));
            vst1q_s32(h_acc_im + i + 4u, vaddq_s32(vld1q_s32(h_acc_im + i + 4u), ai1));
        }
#else
        for (size_t i = 0; i < n_data_tones; i++) {
            int16_t yr = rx->sym_re[m][i], yi = rx->sym_im[m][i];
            int64_t hr = h_cur_re[i], hi = h_cur_im[i];
            int64_t zr = (int64_t)yr * hr + (int64_t)yi * hi;
            int64_t zi = (int64_t)yi * hr - (int64_t)yr * hi;
            int32_t syr = (zr >= 0) ? yr : -yr;
            int32_t syi = (zi >= 0) ? yi : -yi;
            int32_t syi_r = (zr >= 0) ? yi : -yi;
            int32_t syr_i = (zi >= 0) ? yr : -yr;
            h_acc_re[i] += syr + syi;
            h_acc_im[i] += syi_r - syr_i;
        }
#endif
    }

    /* Scale DD accumulator by 1/sqrt(2) (23170/32768) before blending with 4*H_init anchor. */
    const int64_t denom = (int64_t)(4u + actual_syms);
    for (size_t i = 0; i < n_data_tones; i++) {
        int64_t ddr = ((int64_t)h_acc_re[i] * 23170LL + 16384LL) >> 15;
        int64_t ddi = ((int64_t)h_acc_im[i] * 23170LL + 16384LL) >> 15;
        int32_t nr = (int32_t)(((int64_t)h_cur_re[i] * 4LL + ddr) / denom);
        int32_t ni = (int32_t)(((int64_t)h_cur_im[i] * 4LL + ddi) / denom);
        h_cur_re[i] = q15_sat(nr);
        h_cur_im[i] = q15_sat(ni);
    }
}

/* Max-log soft bits of one axis of 64-QAM. w: the received value, bnd: two units, where the inner points part (|x| = 2). */
static inline void llr64(double w, double bnd, int8_t out[3])
{
    const double a = fabs(w), over1 = fmax(0.0, a - bnd), over2 = fmax(0.0, a - 2.0 * bnd), over3 = fmax(0.0, a - 3.0 * bnd);
    const double sign = a + over1 + over2 + over3;
    const double l[3] = {w < 0.0 ? -sign : sign, 2.0 * bnd - a + fmax(0.0, bnd - a) - over3, bnd - fabs(a - 2.0 * bnd)};
    for (int b = 0; b < 3; b++) out[b] = (int8_t)floor(fmin(7.0, fmax(-7.0, l[b])) + 0.5);
}

#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
/* The same for eight tones, with w and bnd in eighths */
static inline void llr64_vec8(int16x8_t w, int16x8_t bnd, int8x8_t out[3])
{
    const int16x8_t z = vdupq_n_s16(0), n7 = vdupq_n_s16(-7), p7 = vdupq_n_s16(7);
    const int16x8_t a = vqabsq_s16(w), b2 = vqaddq_s16(bnd, bnd), b3 = vqaddq_s16(b2, bnd);
    const int16x8_t over1 = vmaxq_s16(z, vqsubq_s16(a, bnd)), over2 = vmaxq_s16(z, vqsubq_s16(a, b2));
    const int16x8_t over3 = vmaxq_s16(z, vqsubq_s16(a, b3));
    const int16x8_t sign = vqaddq_s16(vqaddq_s16(a, over1), vqaddq_s16(over2, over3));
    const int16x8_t l[3] = {
        vbslq_s16(vcltq_s16(w, z), vnegq_s16(sign), sign),
        vqsubq_s16(vqaddq_s16(vqsubq_s16(b2, a), vmaxq_s16(z, vqsubq_s16(bnd, a))), over3),
        vqsubq_s16(bnd, vqabsq_s16(vqsubq_s16(a, b2))),
    };
    for (int b = 0; b < 3; b++) out[b] = vmovn_s16(vminq_s16(vmaxq_s16(vrshrq_n_s16(l[b], 3), n7), p7));
}
#endif

/* The soft bits of one symbol, tone by tone, to the order of the code. LDPC frames are not interleaved. */
static inline void store_llrs(int8_t *out, const int8_t *sym_raw, const data_mode_t *md)
{
    if (!md->ldpc && md->bpsc == 6u) {
        const uint16_t *deint = ofdm_tbl_deint_312();
        for (size_t k = 0; k < md->n_cbps; k++) out[k] = sym_raw[deint[k]];
    } else if (!md->ldpc) {
        const uint8_t *deint = md->deint;
        for (size_t k = 0; k < md->n_cbps; k++) out[k] = sym_raw[deint[k]];
    } else if (md->bpsc == 1u) {
        for (size_t k = 0; k < md->n_cbps; k++) out[k] = sym_raw[2u * k]; /* the imaginary parts carry nothing */
    } else {
        memcpy(out, sym_raw, md->n_cbps);
    }
}

/* Dynamic H pre-scale + vectorized Q15 1-tap equalizer + 4-bit LLR + deinterleave.
 * When apply_cpe_sfo_inplace==1, CPE/SFO derotation is applied and stored back into sym_re/im
 * so an optional retry-only H_dd pass reuses already-derotated symbols with zero trig cost. */
static size_t eq_llr_deint_pass(ofdm_rx_t *rx, size_t actual_syms,
                                const data_mode_t *md,
                                const int16_t h_cur_re[56], const int16_t h_cur_im[56],
                                const int8_t k_arr[56],
                                float th1_a, float th1_b, float mid_m, int skip_sfo,
                                int apply_cpe_sfo_inplace, double snr)
{
    const size_t n_data_tones = md->n_tones, n_cbps = md->n_cbps;
    const int qam = md->bpsc >= 4u, qam64 = md->bpsc == 6u;
    double h2_sum = 0.0;
    int16_t h_max = 1;
    for (size_t i = 0; i < n_data_tones; i++) {
        int16_t hr = h_cur_re[i], hi = h_cur_im[i];
        h2_sum += (double)hr * hr + (double)hi * hi;
        int16_t ar = hr < 0 ? (int16_t)(-hr) : hr;
        int16_t ai = hi < 0 ? (int16_t)(-hi) : hi;
        if (ar > h_max) h_max = ar;
        if (ai > h_max) h_max = ai;
    }
    double h2_mean = h2_sum / (double)n_data_tones;
    if (h2_mean < 1.0) h2_mean = 1.0;

    int sh_h = 0;
    while (sh_h < 10 && ((int32_t)h_max << (sh_h + 1)) <= 16384) sh_h++;
    if (h_max > 16384) sh_h = -1;

    int16_t h_sc_re[56] __attribute__((aligned(16)));
    int16_t h_sc_im[56] __attribute__((aligned(16)));
    for (size_t i = 0; i < n_data_tones; i++) {
        if (sh_h >= 0) {
            h_sc_re[i] = (int16_t)((uint16_t)h_cur_re[i] << sh_h);
            h_sc_im[i] = (int16_t)((uint16_t)h_cur_im[i] << sh_h);
        } else {
            h_sc_re[i] = (int16_t)(h_cur_re[i] >> (-sh_h));
            h_sc_im[i] = (int16_t)(h_cur_im[i] >> (-sh_h));
        }
    }
    for (size_t i = n_data_tones; i < 56u; i++) {
        h_sc_re[i] = 0;
        h_sc_im[i] = 0;
    }

    /* QPSK: dynamic Q15 gain. 16-QAM: single Q31 gain = steps*sqrt(10) * 2^31 / mean|H_sc|^2,
     * so widening 32-bit E = Y*conj(H_sc) maps directly to the soft metric
     * (b0 = Re, b1 = 2*steps - |Re|, b2 = Im, b3 = 2*steps - |Im|) with 1/sqrt(10) baked in. 64-QAM keeps three more
     * bits until the end: its outer boundaries are multiples of this one, and so would be the rounding error. */
    const double steps = level_steps(rx, md->bpsc, snr);
    const double gain = steps * sqrt((double)point_power(md->bpsc));
    int32_t gain_q15 = 1;
    int rshift = 0;
    int32_t gain31 = 1;
    int32_t bnd31 = 1;
    double h2_scaled = h2_mean * ldexp(1.0, sh_h);
    if (!(h2_scaled > 1.0)) h2_scaled = 1.0;
    if (!qam) {
        double m_gain = gain * 32768.0 / h2_scaled;
        while (m_gain >= 1.0 && rshift > -15) { m_gain *= 0.5; rshift--; }
        while (m_gain < 0.5 && rshift < 15)   { m_gain *= 2.0; rshift++; }
        int32_t g_tmp = (int32_t)lrint(m_gain * 32768.0);
        if (g_tmp > 32767) g_tmp = 32767;
        if (g_tmp < 1) g_tmp = 1;
        gain_q15 = (int16_t)g_tmp;
    } else {
        const double finer = qam64 ? 8.0 : 1.0;
        double gd = finer * gain * 2147483648.0 / h2_scaled;
        int64_t gq = (int64_t)llrint(gd);
        if (gq > 2147483647LL) gq = 2147483647LL;
        if (gq < 1) gq = 1;
        gain31 = (int32_t)gq;
        double h2_scaled2 = h2_mean * ldexp(1.0, 2.0 * sh_h);
        if (!(h2_scaled2 > 1.0)) h2_scaled2 = 1.0;
        int64_t bq = (int64_t)llrint(finer * (2.0 * steps) * 2147483648.0 / h2_scaled2);
        if (bq > 2147483647LL) bq = 2147483647LL;
        if (bq < 1) bq = 1;
        bnd31 = (int32_t)bq;
    }

    const int16_t *sin_lut = ofdm_tbl_sin_q15();
    const int16_t *cos_lut = ofdm_tbl_cos_q15();
    const float rad_to_lut = (float)OFDM_TRIG_LUT_N / (float)(2.0 * M_PI);
    int16_t sfo_re[56] __attribute__((aligned(16)));
    int16_t sfo_im[56] __attribute__((aligned(16)));
    float last_th1 = 1e9f;

    size_t llr_pos = 0;
    for (size_t m = 0; m < actual_syms; m++) {
        int16_t c0 = 32767, s0 = 0;
        if (apply_cpe_sfo_inplace) {
            const float th1_m = slope_at(rx, m, th1_a, th1_b, mid_m);
            if (!skip_sfo && (m == 0 || fabsf(th1_m - last_th1) * 28.0f > 0.02f)) {
                compute_sfo_lut(sfo_re, sfo_im, k_arr, n_data_tones, th1_m, cos_lut, sin_lut);
                last_th1 = th1_m;
            }
            int32_t cidx = (int32_t)lrintf(-rx->pil_th0_sm[m] * rad_to_lut) &
                           (int32_t)(OFDM_TRIG_LUT_N - 1u);
            c0 = cos_lut[cidx];
            s0 = sin_lut[cidx];
        }

        int8_t sym_raw[336] __attribute__((aligned(16)));
        if (!qam) { /* BPSK takes the real parts of what QPSK would be */
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
            const int16x8_t vc0 = vdupq_n_s16(c0);
            const int16x8_t vs0 = vdupq_n_s16(s0);
            const int16x8_t z16 = vdupq_n_s16(0);
            const int16x8_t vgain = vdupq_n_s16(gain_q15);
            const int16x8_t vn7 = vdupq_n_s16(-7);
            const int16x8_t vp7 = vdupq_n_s16(7);
            const int16x8_t vsh = vdupq_n_s16((int16_t)(-rshift));

            for (size_t i = 0; i < 56u; i += 8u) {
                int16x8_t yr = vld1q_s16(rx->sym_re[m] + i);
                int16x8_t yi = vld1q_s16(rx->sym_im[m] + i);
                if (apply_cpe_sfo_inplace) {
                    int16x8_t tr, ti;
                    cmul_q15_vec8(yr, yi, vc0, vs0, &tr, &ti);
                    yr = tr;
                    yi = ti;
                    if (!skip_sfo) {
                        cmul_q15_vec8(yr, yi, vld1q_s16(sfo_re + i), vld1q_s16(sfo_im + i), &tr, &ti);
                        yr = tr;
                        yi = ti;
                    }
                    vst1q_s16(rx->sym_re[m] + i, yr);
                    vst1q_s16(rx->sym_im[m] + i, yi);
                }
                int16x8_t hr = vld1q_s16(h_sc_re + i);
                int16x8_t hi = vld1q_s16(h_sc_im + i);
                /* Y_rot * conj(H_sc) = (yr*hr + yi*hi) + j*(yi*hr - yr*hi) */
                int16x8_t er = vqrdmlahq_s16(vqrdmlahq_s16(z16, yr, hr), yi, hi);
                int16x8_t ei = vqrdmlshq_s16(vqrdmlahq_s16(z16, yi, hr), yr, hi);
                er = vqrdmulhq_s16(er, vgain);
                ei = vqrdmulhq_s16(ei, vgain);
                if (rshift >= 0) {
                    er = vrshlq_s16(er, vsh);
                    ei = vrshlq_s16(ei, vsh);
                } else {
                    er = vqshlq_s16(er, vsh);
                    ei = vqshlq_s16(ei, vsh);
                }
                er = vminq_s16(vmaxq_s16(er, vn7), vp7);
                ei = vminq_s16(vmaxq_s16(ei, vn7), vp7);
                int8x8x2_t pair;
                pair.val[0] = vmovn_s16(er);
                pair.val[1] = vmovn_s16(ei);
                vst2_s8(sym_raw + i * 2u, pair);
            }
#else
            for (size_t i = 0; i < n_data_tones; i++) {
                int16_t yr = rx->sym_re[m][i], yi = rx->sym_im[m][i];
                if (apply_cpe_sfo_inplace) {
                    int16_t tr = q15_sat((int32_t)q15_mul(yr, c0) - (int32_t)q15_mul(yi, s0));
                    int16_t ti = q15_sat((int32_t)q15_mul(yr, s0) + (int32_t)q15_mul(yi, c0));
                    yr = tr;
                    yi = ti;
                    if (!skip_sfo) {
                        tr = q15_sat((int32_t)q15_mul(yr, sfo_re[i]) - (int32_t)q15_mul(yi, sfo_im[i]));
                        ti = q15_sat((int32_t)q15_mul(yr, sfo_im[i]) + (int32_t)q15_mul(yi, sfo_re[i]));
                        yr = tr;
                        yi = ti;
                    }
                    rx->sym_re[m][i] = yr;
                    rx->sym_im[m][i] = yi;
                }
                int16_t hr = h_sc_re[i], hi = h_sc_im[i];
                int16_t er = q15_sat((int32_t)q15_mul(yr, hr) + (int32_t)q15_mul(yi, hi));
                int16_t ei = q15_sat((int32_t)q15_mul(yi, hr) - (int32_t)q15_mul(yr, hi));
                int32_t lr = ((int32_t)er * (int32_t)gain_q15 + 16384) >> 15;
                int32_t li = ((int32_t)ei * (int32_t)gain_q15 + 16384) >> 15;
                if (rshift > 0) {
                    int32_t rnd = 1 << (rshift - 1);
                    lr = (lr + rnd) >> rshift;
                    li = (li + rnd) >> rshift;
                } else if (rshift < 0) {
                    lr = (int32_t)((uint32_t)lr << (-rshift));
                    li = (int32_t)((uint32_t)li << (-rshift));
                }
                if (lr > 7) lr = 7;
                else if (lr < -7) lr = -7;
                if (li > 7) li = 7;
                else if (li < -7) li = -7;
                sym_raw[i * 2u]      = (int8_t)lr;
                sym_raw[i * 2u + 1u] = (int8_t)li;
            }
#endif
        } else {
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
            const int16x8_t vc0 = vdupq_n_s16(c0);
            const int16x8_t vs0 = vdupq_n_s16(s0);
            const int32x4_t vg31 = vdupq_n_s32(gain31);
            const int32x4_t vb31 = vdupq_n_s32(bnd31);
            const int32x4_t vneg7 = vdupq_n_s32(-7);
            const int32x4_t v7 = vdupq_n_s32(7);

            for (size_t i = 0; i < 56u; i += 8u) {
                int16x8_t yr = vld1q_s16(rx->sym_re[m] + i);
                int16x8_t yi = vld1q_s16(rx->sym_im[m] + i);
                if (apply_cpe_sfo_inplace) {
                    int16x8_t tr, ti;
                    cmul_q15_vec8(yr, yi, vc0, vs0, &tr, &ti);
                    yr = tr;
                    yi = ti;
                    if (!skip_sfo) {
                        cmul_q15_vec8(yr, yi, vld1q_s16(sfo_re + i), vld1q_s16(sfo_im + i), &tr, &ti);
                        yr = tr;
                        yi = ti;
                    }
                    vst1q_s16(rx->sym_re[m] + i, yr);
                    vst1q_s16(rx->sym_im[m] + i, yi);
                }
                int16x8_t hr = vld1q_s16(h_sc_re + i);
                int16x8_t hi = vld1q_s16(h_sc_im + i);
                /* Exact 16x16 -> 32-bit widening matched filter: zero Q15 underflow. */
                int32x4_t er_lo = vmlal_s16(vmull_s16(vget_low_s16(yr), vget_low_s16(hr)),
                                            vget_low_s16(yi), vget_low_s16(hi));
                int32x4_t er_hi = vmlal_high_s16(vmull_high_s16(yr, hr), yi, hi);
                int32x4_t ei_lo = vmlsl_s16(vmull_s16(vget_low_s16(yi), vget_low_s16(hr)),
                                            vget_low_s16(yr), vget_low_s16(hi));
                int32x4_t ei_hi = vmlsl_high_s16(vmull_high_s16(yi, hr), yr, hi);
                /* Rounding doubling-high 32-bit gain: w = gain * E / mean|H_sc|^2. */
                int32x4_t wr_lo = vqrdmulhq_s32(er_lo, vg31);
                int32x4_t wr_hi = vqrdmulhq_s32(er_hi, vg31);
                int32x4_t wi_lo = vqrdmulhq_s32(ei_lo, vg31);
                int32x4_t wi_hi = vqrdmulhq_s32(ei_hi, vg31);
                /* Per-tone 16-QAM inner/outer boundary 2*steps*|H|^2/mean|H|^2. */
                int32x4_t hh_lo = vmlal_s16(vmull_s16(vget_low_s16(hr), vget_low_s16(hr)),
                                            vget_low_s16(hi), vget_low_s16(hi));
                int32x4_t hh_hi = vmlal_high_s16(vmull_high_s16(hr, hr), hi, hi);
                int32x4_t bd_lo = vqrdmulhq_s32(hh_lo, vb31);
                int32x4_t bd_hi = vqrdmulhq_s32(hh_hi, vb31);
                if (qam64) {
                    const int16x8_t bnd = vqmovn_high_s32(vqmovn_s32(bd_lo), bd_hi);
                    int8x8_t bi[3], bq[3];
                    llr64_vec8(vqmovn_high_s32(vqmovn_s32(wr_lo), wr_hi), bnd, bi);
                    llr64_vec8(vqmovn_high_s32(vqmovn_s32(wi_lo), wi_hi), bnd, bq);
                    int8x16x3_t six;
                    for (int b = 0; b < 3; b++) six.val[b] = vcombine_s8(vzip1_s8(bi[b], bq[b]), vzip2_s8(bi[b], bq[b]));
                    vst3q_s8(sym_raw + 6u * i, six);
                    continue;
                }
                /* Exact max-log 16-QAM Gray LLRs:
                 *   l_msb = (|w| <= bnd) ? w : (2*w - sign(w)*bnd)
                 *   l_lsb = bnd - |w|
                 * Zero tbl / uminv stalls. */
                int32x4_t z32 = vdupq_n_s32(0);
                int32x4_t awr_lo = vabsq_s32(wr_lo), awr_hi = vabsq_s32(wr_hi);
                int32x4_t awi_lo = vabsq_s32(wi_lo), awi_hi = vabsq_s32(wi_hi);
                int32x4_t sbr_lo = vbslq_s32(vcgeq_s32(wr_lo, z32), bd_lo, vnegq_s32(bd_lo));
                int32x4_t sbr_hi = vbslq_s32(vcgeq_s32(wr_hi, z32), bd_hi, vnegq_s32(bd_hi));
                int32x4_t sbi_lo = vbslq_s32(vcgeq_s32(wi_lo, z32), bd_lo, vnegq_s32(bd_lo));
                int32x4_t sbi_hi = vbslq_s32(vcgeq_s32(wi_hi, z32), bd_hi, vnegq_s32(bd_hi));
                int32x4_t m0_lo = vbslq_s32(vcgtq_s32(awr_lo, bd_lo),
                    vsubq_s32(vshlq_n_s32(wr_lo, 1), sbr_lo), wr_lo);
                int32x4_t m0_hi = vbslq_s32(vcgtq_s32(awr_hi, bd_hi),
                    vsubq_s32(vshlq_n_s32(wr_hi, 1), sbr_hi), wr_hi);
                int32x4_t m2_lo = vbslq_s32(vcgtq_s32(awi_lo, bd_lo),
                    vsubq_s32(vshlq_n_s32(wi_lo, 1), sbi_lo), wi_lo);
                int32x4_t m2_hi = vbslq_s32(vcgtq_s32(awi_hi, bd_hi),
                    vsubq_s32(vshlq_n_s32(wi_hi, 1), sbi_hi), wi_hi);
                int32x4_t l0_lo = vminq_s32(vmaxq_s32(m0_lo, vneg7), v7);
                int32x4_t l0_hi = vminq_s32(vmaxq_s32(m0_hi, vneg7), v7);
                int32x4_t l1_lo = vminq_s32(vmaxq_s32(vsubq_s32(bd_lo, awr_lo), vneg7), v7);
                int32x4_t l1_hi = vminq_s32(vmaxq_s32(vsubq_s32(bd_hi, awr_hi), vneg7), v7);
                int32x4_t l2_lo = vminq_s32(vmaxq_s32(m2_lo, vneg7), v7);
                int32x4_t l2_hi = vminq_s32(vmaxq_s32(m2_hi, vneg7), v7);
                int32x4_t l3_lo = vminq_s32(vmaxq_s32(vsubq_s32(bd_lo, awi_lo), vneg7), v7);
                int32x4_t l3_hi = vminq_s32(vmaxq_s32(vsubq_s32(bd_hi, awi_hi), vneg7), v7);
                int16x8_t l0 = vcombine_s16(vmovn_s32(l0_lo), vmovn_s32(l0_hi));
                int16x8_t l1 = vcombine_s16(vmovn_s32(l1_lo), vmovn_s32(l1_hi));
                int16x8_t l2 = vcombine_s16(vmovn_s32(l2_lo), vmovn_s32(l2_hi));
                int16x8_t l3 = vcombine_s16(vmovn_s32(l3_lo), vmovn_s32(l3_hi));
                int8x8_t b0 = vmovn_s16(l0), b1 = vmovn_s16(l1);
                int8x8_t b2 = vmovn_s16(l2), b3 = vmovn_s16(l3);
                int8x8x2_t a01 = vzip_s8(b0, b1);
                int8x8x2_t a23 = vzip_s8(b2, b3);
                int16x4x2_t c0v = vzip_s16(vreinterpret_s16_s8(a01.val[0]),
                                           vreinterpret_s16_s8(a23.val[0]));
                int16x4x2_t c1v = vzip_s16(vreinterpret_s16_s8(a01.val[1]),
                                           vreinterpret_s16_s8(a23.val[1]));
                vst1_s8(sym_raw + 4u * (i + 0u), vreinterpret_s8_s16(c0v.val[0]));
                vst1_s8(sym_raw + 4u * (i + 2u), vreinterpret_s8_s16(c0v.val[1]));
                vst1_s8(sym_raw + 4u * (i + 4u), vreinterpret_s8_s16(c1v.val[0]));
                vst1_s8(sym_raw + 4u * (i + 6u), vreinterpret_s8_s16(c1v.val[1]));
            }
#else
            for (size_t i = 0; i < n_data_tones; i++) {
                int16_t yr = rx->sym_re[m][i], yi = rx->sym_im[m][i];
                if (apply_cpe_sfo_inplace) {
                    int16_t tr = q15_sat((int32_t)q15_mul(yr, c0) - (int32_t)q15_mul(yi, s0));
                    int16_t ti = q15_sat((int32_t)q15_mul(yr, s0) + (int32_t)q15_mul(yi, c0));
                    yr = tr;
                    yi = ti;
                    if (!skip_sfo) {
                        tr = q15_sat((int32_t)q15_mul(yr, sfo_re[i]) - (int32_t)q15_mul(yi, sfo_im[i]));
                        ti = q15_sat((int32_t)q15_mul(yr, sfo_im[i]) + (int32_t)q15_mul(yi, sfo_re[i]));
                        yr = tr;
                        yi = ti;
                    }
                    rx->sym_re[m][i] = yr;
                    rx->sym_im[m][i] = yi;
                }
                int32_t hr = h_sc_re[i], hi = h_sc_im[i];
                int32_t er = (int32_t)yr * hr + (int32_t)yi * hi;
                int32_t ei = (int32_t)yi * hr - (int32_t)yr * hi;
                int64_t wr = ((int64_t)er * gain31 + (1LL << 30)) >> 31;
                int64_t wi = ((int64_t)ei * gain31 + (1LL << 30)) >> 31;
                int32_t hh = hr * hr + hi * hi;
                int64_t bnd = ((int64_t)hh * bnd31 + (1LL << 30)) >> 31;
                if (qam64) {
                    llr64((double)wr * 0.125, (double)bnd * 0.125, sym_raw + 6u * i);
                    llr64((double)wi * 0.125, (double)bnd * 0.125, sym_raw + 6u * i + 3u);
                    continue;
                }
                int64_t awr = (wr < 0) ? -wr : wr;
                int64_t awi = (wi < 0) ? -wi : wi;
                int64_t l0 = (awr <= bnd) ? wr : (2 * wr - (wr >= 0 ? bnd : -bnd));
                int64_t l1 = bnd - awr;
                int64_t l2 = (awi <= bnd) ? wi : (2 * wi - (wi >= 0 ? bnd : -bnd));
                int64_t l3 = bnd - awi;
                if (l0 > 7) l0 = 7; else if (l0 < -7) l0 = -7;
                if (l1 > 7) l1 = 7; else if (l1 < -7) l1 = -7;
                if (l2 > 7) l2 = 7; else if (l2 < -7) l2 = -7;
                if (l3 > 7) l3 = 7; else if (l3 < -7) l3 = -7;
                sym_raw[4u * i + 0u] = (int8_t)l0;
                sym_raw[4u * i + 1u] = (int8_t)l1;
                sym_raw[4u * i + 2u] = (int8_t)l2;
                sym_raw[4u * i + 3u] = (int8_t)l3;
            }
#endif
        }
        store_llrs(rx->llrs + llr_pos, sym_raw, md);
        llr_pos += n_cbps;
    }
    return llr_pos;
}

/* Scales the channel to the level of the data symbols (rx->sym_*): the training symbols may be louder or quieter. */
static void match_gain(const ofdm_rx_t *rx, size_t actual_syms, size_t n_data_tones,
                       int16_t h_cur_re[56], int16_t h_cur_im[56])
{
    /* Linear OFDM: preserve exact per-tone multipath notches using a single burst-wide
     * SNR-debiased scalar gain ratio across all data tones and symbols. */
    double sum_y2 = 0.0, sum_h2 = 0.0;
    for (size_t i = 0; i < n_data_tones; i++) {
        double hr = (double)h_cur_re[i], hi = (double)h_cur_im[i];
        sum_h2 += hr * hr + hi * hi;
        for (size_t m = 0; m < actual_syms; m++) {
            double yr = (double)rx->sym_re[m][i];
            double yi = (double)rx->sym_im[m][i];
            sum_y2 += yr * yr + yi * yi;
        }
    }
    if (sum_h2 > 1.0 && sum_y2 > 1.0) {
        double inv_snr = 0.0;
        if (rx->last_snr_db_x10 > 0) {
            inv_snr = pow(10.0, -((double)rx->last_snr_db_x10 * 0.1) * 0.1);
            if (inv_snr > 0.5) inv_snr = 0.5;
        }
        double g_global = sqrt((sum_y2 / ((double)actual_syms * (1.0 + inv_snr))) / sum_h2);
        if (g_global < 0.65) g_global = 0.65;
        if (g_global > 1.50) g_global = 1.50;
        if (fabs(g_global - 1.0) > 0.01) {
            float gf = (float)g_global;
            for (size_t i = 0; i < n_data_tones; i++) {
                h_cur_re[i] = q15_sat((int32_t)lrintf((float)h_cur_re[i] * gf));
                h_cur_im[i] = q15_sat((int32_t)lrintf((float)h_cur_im[i] * gf));
            }
        }
    }
}

/* Limit per code word. A good one takes 2 to 5; in fading a few come out between 12 and 20, more than that is seldom of
 * use. A word that does not come out ends the frame, so a lost frame pays the limit once per attempt. */
#define LDPC_ITERATIONS 20u

enum { PAYLOAD_NONE = 0, PAYLOAD_BAD = 1, PAYLOAD_GOOD = 2 };

/* Rates 2/3 and 5/6: soft zeros where the sender left coded bits out. Fills need values. */
static void depuncture(const int8_t *in, size_t n_in, unsigned rate, int8_t *out, size_t need)
{
    static const uint8_t sent_23[4] = {1, 1, 1, 0}, sent_56[10] = {1, 1, 1, 0, 0, 1, 1, 0, 0, 1};
    const uint8_t *sent = rate == OFDM_RATE_23 ? sent_23 : sent_56;
    const size_t period = rate == OFDM_RATE_23 ? sizeof(sent_23) : sizeof(sent_56);
    for (size_t i = 0, k = 0, p = 0; i < need; i++) {
        out[i] = sent[p] && k < n_in ? in[k] : 0;
        k += sent[p];
        if (++p == period) p = 0;
    }
}

/* rx->llrs -> rx->psdu for an LDPC frame; as ofdm_descramble_and_pack. */
static int decode_ldpc(ofdm_rx_t *rx, size_t llr_pos, const data_mode_t *md, uint8_t *seed)
{
    _Static_assert((int)OFDM_RATE_12 == (int)OFDM_LDPC_R12 && (int)OFDM_RATE_23 == (int)OFDM_LDPC_R23 &&
                   (int)OFDM_RATE_34 == (int)OFDM_LDPC_R34 && (int)OFDM_RATE_56 == (int)OFDM_LDPC_R56, "one numbering");
    if (llr_pos < md->plan.n_avbits) memset(rx->llrs + llr_pos, 0, md->plan.n_avbits - llr_pos);
    const int rc = ofdm_ldpc_decode(&md->plan, rx->llrs, md->plan.n_avbits, rx->info_bits, sizeof(rx->info_bits), LDPC_ITERATIONS, NULL);
    if (rc < 0) return -1;
    if (rc == 0) return ofdm_descramble_packed(rx->info_bits, md->psdu_len, rx->psdu, seed);
    memset(rx->psdu, 0, md->psdu_len); /* a code word kept errors: nothing that follows was decoded, and the checksum fails */
    return 0;
}

/* rx->llrs -> rx->psdu. NONE: no SERVICE field came out; BAD: the checksum is wrong. */
static int decode_payload(ofdm_rx_t *rx, size_t llr_pos, const data_mode_t *md, uint8_t *seed)
{
    const uint64_t t_vit = ofdm_now_ns();
    int rc;
    if (md->ldpc) {
        rc = decode_ldpc(rx, llr_pos, md, seed);
    } else if (md->rate == OFDM_RATE_12) {
        const size_t need = md->info_bits * 2u;
        if (llr_pos < need) memset(rx->llrs + llr_pos, 0, need - llr_pos);
        rc = ofdm_viterbi_decode_r12_ex(rx->llrs, md->info_bits, rx->vit_dec, rx->info_bits, 1);
    } else if (md->rate != OFDM_RATE_34) {
        depuncture(rx->llrs, llr_pos, md->rate, rx->depunc_llrs, md->info_bits * 2u);
        rc = ofdm_viterbi_decode_r12_ex(rx->depunc_llrs, md->info_bits, rx->vit_dec, rx->info_bits, 1);
    } else {
        rc = ofdm_viterbi_decode_r34_ex(rx->llrs, llr_pos, md->info_bits, rx->vit_dec, rx->info_bits);
    }
    if (rc == 0 && !md->ldpc) rc = ofdm_descramble_and_pack(rx->info_bits, md->psdu_len, rx->psdu, seed);
    rx->stats.ns_viterbi += ofdm_now_ns() - t_vit;
    if (rc != 0) return PAYLOAD_NONE;
    return ofdm_check_fcs32(rx->psdu, md->psdu_len) ? PAYLOAD_GOOD : PAYLOAD_BAD;
}

/* The same after a better channel estimate. Keeps the result of the first attempt unless this one has a good checksum. */
static int decode_payload_again(ofdm_rx_t *rx, size_t llr_pos, const data_mode_t *md, int first, uint8_t *seed)
{
    if (first != PAYLOAD_NONE) memcpy(rx->psdu_bak, rx->psdu, md->psdu_len);
    uint8_t seed2 = 0;
    const int second = decode_payload(rx, llr_pos, md, &seed2);
    if (second == PAYLOAD_GOOD || first == PAYLOAD_NONE) {
        *seed = seed2;
        return second;
    }
    memcpy(rx->psdu, rx->psdu_bak, md->psdu_len);
    return first;
}

/* Fills meta and the counters of a frame whose payload came out */
static int finish_frame(ofdm_rx_t *rx, const data_mode_t *md, int result, uint8_t seed, ofdm_pkt_meta_t *meta)
{
    if (result == PAYLOAD_NONE) {
        rx->stats.service_bad++;
        return -1;
    }
    meta->phy = md->is_ht ? OFDM_DET_HT10 : OFDM_DET_11A10;
    meta->mcs_or_rate = md->mcs_or_rate;
    meta->psdu_len = md->psdu_len;
    meta->scrambler_seed = seed;
    if (md->is_ht) rx->stats.pkts_ht10++; else rx->stats.pkts_11a10++;
    rx->stats.pkts_decoded++;
    return 0;
}

/* May the primary's second attempt run? CPU-load guard: skipped, and counted, under queue pressure. */
static int hdd_wanted(ofdm_rx_t *rx)
{
    if (!(rx->defer_hdd == 0 || (rx->defer_hdd == 2 && rx->last_snr_db_x10 >= ofdm_clean_snr_x10(rx->last_htsig_mcs)))) return 0;
    if (rx->retry_budget_disabled || rx->hdd_budget_disabled) {
        rx->stats.hdd_skipped++;
        return 0;
    }
    return 1;
}

/* STBC: two transmit chains send one stream over pairs of symbols (IEEE 802.11-2016 table 19-18):
 *   first chain   s0,  s1        r0 = h1 s0 - h2 s1*
 *   second chain -s1*, s0*       r1 = h1 s1 + h2 s0*
 * One receiving antenna is enough. The receiver forms conj(h1) r0 + h2 conj(r1) and conj(h1) r1 - h2 conj(r0), which are
 * s0 and s1 times |h1|^2 + |h2|^2. Summed over the antennas, each over its noise power, and divided by the root of the
 * whole gain, they look like the symbols of a single stream through a real channel with the same noise on every tone. */

/* What the combination needs of the channel, per antenna */
typedef struct {
    int16_t h1_re[56], h1_im[56], h2_re[56], h2_im[56];
    int16_t c1_re[56], c1_im[56], c2_re[56], c2_im[56]; /* the same over the root of the gain, Q14 */
    double  weight;  /* lowest noise power of all antennas over this one's: 1 or less */
} stbc_ant_t;

/* h -> c, and the channel of the combined symbols in h_eff. Returns the shift that brings those symbols to a good size. */
static int stbc_weights(stbc_ant_t *ant, uint8_t n_ants, size_t n_tones, int16_t h_eff[56])
{
    double root[56] = {0.0}, top = 1.0;
    for (size_t i = 0; i < n_tones; i++) {
        double g = 0.0;
        for (uint8_t a = 0; a < n_ants; a++) {
            const stbc_ant_t *t = &ant[a];
            g += t->weight * ((double)t->h1_re[i] * t->h1_re[i] + (double)t->h1_im[i] * t->h1_im[i] +
                              (double)t->h2_re[i] * t->h2_re[i] + (double)t->h2_im[i] * t->h2_im[i]);
        }
        root[i] = sqrt(g);
        if (root[i] > top) top = root[i];
    }
    int sh = 0;
    while (sh < 8 && top * (double)(2 << sh) <= 8192.0) sh++;
    for (size_t i = 0; i < 56u; i++) {
        h_eff[i] = (int16_t)fmin(lrint(root[i] * (double)(1 << sh)), 32767.0);
        for (uint8_t a = 0; a < n_ants; a++) {
            stbc_ant_t *t = &ant[a];
            const double q = root[i] > 0.0 ? 16384.0 * t->weight / root[i] : 0.0;
            t->c1_re[i] = (int16_t)lrint(t->h1_re[i] * q);
            t->c1_im[i] = (int16_t)lrint(t->h1_im[i] * q);
            t->c2_re[i] = (int16_t)lrint(t->h2_re[i] * q);
            t->c2_im[i] = (int16_t)lrint(t->h2_im[i] * q);
        }
    }
    return sh;
}

/* Turns the tones of one symbol by (c0 + j s0) and, unless skipped, tone i by (sfo_re + j sfo_im)[i] */
static void derotate_tones(int16_t re[56], int16_t im[56], int16_t c0, int16_t s0,
                           const int16_t sfo_re[56], const int16_t sfo_im[56], int skip_sfo)
{
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    for (size_t i = 0; i < 56u; i += 8u) {
        int16x8_t r, q;
        cmul_q15_vec8(vld1q_s16(re + i), vld1q_s16(im + i), vdupq_n_s16(c0), vdupq_n_s16(s0), &r, &q);
        if (!skip_sfo) {
            int16x8_t r2, q2;
            cmul_q15_vec8(r, q, vld1q_s16(sfo_re + i), vld1q_s16(sfo_im + i), &r2, &q2);
            r = r2;
            q = q2;
        }
        vst1q_s16(re + i, r);
        vst1q_s16(im + i, q);
    }
#else
    for (size_t i = 0; i < 56u; i++) {
        int16_t r = q15_sat((int32_t)q15_mul(re[i], c0) - (int32_t)q15_mul(im[i], s0));
        int16_t q = q15_sat((int32_t)q15_mul(re[i], s0) + (int32_t)q15_mul(im[i], c0));
        if (!skip_sfo) {
            const int16_t r2 = q15_sat((int32_t)q15_mul(r, sfo_re[i]) - (int32_t)q15_mul(q, sfo_im[i]));
            q = q15_sat((int32_t)q15_mul(r, sfo_im[i]) + (int32_t)q15_mul(q, sfo_re[i]));
            r = r2;
        }
        re[i] = r;
        im[i] = q;
    }
#endif
}

/* Pairs of rx->mrc_fft_* -> rx->sym_*. Tones stay below 2^13 and the squares of an antenna's c sum to 2^28 at most, so the
 * sums over four antennas fit 32 bits. */
static void stbc_combine(ofdm_rx_t *rx, size_t n_syms, const stbc_ant_t *ant, uint8_t n_ants, int sh)
{
#if defined(__ARM_NEON) && defined(__aarch64__)
    const int32x4_t down = vdupq_n_s32(sh - 14);
#define STBC_SUM(lo, hi, op, x, y) do {                                        \
    lo = vml##op##_s16(lo, vget_low_s16(x), vget_low_s16(y));                  \
    hi = vml##op##_high_s16(hi, x, y);                                         \
} while (0)
#define STBC_OUT(lo, hi) vqmovn_high_s32(vqmovn_s32(vrshlq_s32(lo, down)), vrshlq_s32(hi, down))
    for (size_t m = 0; m + 2u <= n_syms; m += 2u) {
        for (size_t i = 0; i < 56u; i += 8u) {
            int32x4_t r0l = vdupq_n_s32(0), r0h = r0l, i0l = r0l, i0h = r0l;
            int32x4_t r1l = r0l, r1h = r0l, i1l = r0l, i1h = r0l;
            for (uint8_t a = 0; a < n_ants; a++) {
                const int16x8_t ar = vld1q_s16(rx->mrc_fft_re[a][m] + i), ai = vld1q_s16(rx->mrc_fft_im[a][m] + i);
                const int16x8_t br = vld1q_s16(rx->mrc_fft_re[a][m + 1u] + i), bi = vld1q_s16(rx->mrc_fft_im[a][m + 1u] + i);
                const int16x8_t pr = vld1q_s16(ant[a].c1_re + i), pi = vld1q_s16(ant[a].c1_im + i);
                const int16x8_t qr = vld1q_s16(ant[a].c2_re + i), qi = vld1q_s16(ant[a].c2_im + i);
                STBC_SUM(r0l, r0h, al, pr, ar); STBC_SUM(r0l, r0h, al, pi, ai);
                STBC_SUM(r0l, r0h, al, qr, br); STBC_SUM(r0l, r0h, al, qi, bi);
                STBC_SUM(i0l, i0h, al, pr, ai); STBC_SUM(i0l, i0h, sl, pi, ar);
                STBC_SUM(i0l, i0h, al, qi, br); STBC_SUM(i0l, i0h, sl, qr, bi);
                STBC_SUM(r1l, r1h, al, pr, br); STBC_SUM(r1l, r1h, al, pi, bi);
                STBC_SUM(r1l, r1h, sl, qr, ar); STBC_SUM(r1l, r1h, sl, qi, ai);
                STBC_SUM(i1l, i1h, al, pr, bi); STBC_SUM(i1l, i1h, sl, pi, br);
                STBC_SUM(i1l, i1h, sl, qi, ar); STBC_SUM(i1l, i1h, al, qr, ai);
            }
            vst1q_s16(rx->sym_re[m] + i, STBC_OUT(r0l, r0h));
            vst1q_s16(rx->sym_im[m] + i, STBC_OUT(i0l, i0h));
            vst1q_s16(rx->sym_re[m + 1u] + i, STBC_OUT(r1l, r1h));
            vst1q_s16(rx->sym_im[m + 1u] + i, STBC_OUT(i1l, i1h));
        }
    }
#undef STBC_SUM
#undef STBC_OUT
#else
    const int64_t half = 1LL << (13 - sh);
    for (size_t m = 0; m + 2u <= n_syms; m += 2u) {
        for (size_t i = 0; i < 56u; i++) {
            int64_t r0 = half, i0 = half, r1 = half, i1 = half;
            for (uint8_t a = 0; a < n_ants; a++) {
                const int32_t ar = rx->mrc_fft_re[a][m][i], ai = rx->mrc_fft_im[a][m][i];
                const int32_t br = rx->mrc_fft_re[a][m + 1u][i], bi = rx->mrc_fft_im[a][m + 1u][i];
                const int32_t pr = ant[a].c1_re[i], pi = ant[a].c1_im[i], qr = ant[a].c2_re[i], qi = ant[a].c2_im[i];
                r0 += (int64_t)pr * ar + (int64_t)pi * ai + (int64_t)qr * br + (int64_t)qi * bi;
                i0 += (int64_t)pr * ai - (int64_t)pi * ar + (int64_t)qi * br - (int64_t)qr * bi;
                r1 += (int64_t)pr * br + (int64_t)pi * bi - (int64_t)qr * ar - (int64_t)qi * ai;
                i1 += (int64_t)pr * bi - (int64_t)pi * br - (int64_t)qi * ar + (int64_t)qr * ai;
            }
            rx->sym_re[m][i] = q15_sat((int32_t)(r0 >> (14 - sh)));
            rx->sym_im[m][i] = q15_sat((int32_t)(i0 >> (14 - sh)));
            rx->sym_re[m + 1u][i] = q15_sat((int32_t)(r1 >> (14 - sh)));
            rx->sym_im[m + 1u][i] = q15_sat((int32_t)(i1 >> (14 - sh)));
        }
    }
#endif
}

/* Channel from the decisions on the combined symbols. The estimate from the training symbols counts as two data symbols,
 * which is how much noise it carries. */
static void stbc_refine(const ofdm_rx_t *rx, size_t n_syms, const data_mode_t *md, stbc_ant_t *ant, uint8_t n_ants,
                        const int16_t h_eff[56])
{
    const int top = highest_level(md->bpsc), one_axis = md->bpsc == 1u;
    const double k2 = point_power(md->bpsc), k = sqrt(k2);
    for (size_t i = 0; i < md->n_tones; i++) {
        if (h_eff[i] <= 0) continue;
        const double unit = k / (double)h_eff[i];
        double power = 2.0 * k2, sum[OFDM_MRC_MAX_ANTS][4];
        for (uint8_t a = 0; a < n_ants; a++) {
            sum[a][0] = 2.0 * k * ant[a].h1_re[i];
            sum[a][1] = 2.0 * k * ant[a].h1_im[i];
            sum[a][2] = 2.0 * k * ant[a].h2_re[i];
            sum[a][3] = 2.0 * k * ant[a].h2_im[i];
        }
        for (size_t m = 0; m + 2u <= n_syms; m += 2u) {
            const int pr = nearest_level(rx->sym_re[m][i] * unit, top);
            const int pi = one_axis ? 0 : nearest_level(rx->sym_im[m][i] * unit, top);
            const int qr = nearest_level(rx->sym_re[m + 1u][i] * unit, top);
            const int qi = one_axis ? 0 : nearest_level(rx->sym_im[m + 1u][i] * unit, top);
            power += (double)(pr * pr + pi * pi + qr * qr + qi * qi);
            for (uint8_t a = 0; a < n_ants; a++) {
                const int32_t ar = rx->mrc_fft_re[a][m][i], ai = rx->mrc_fft_im[a][m][i];
                const int32_t br = rx->mrc_fft_re[a][m + 1u][i], bi = rx->mrc_fft_im[a][m + 1u][i];
                sum[a][0] += ar * pr + ai * pi + br * qr + bi * qi; /* r0 s0* + r1 s1* */
                sum[a][1] += ai * pr - ar * pi + bi * qr - br * qi;
                sum[a][2] += br * pr - bi * pi - ar * qr + ai * qi; /* r1 s0 - r0 s1 */
                sum[a][3] += br * pi + bi * pr - ar * qi - ai * qr;
            }
        }
        for (uint8_t a = 0; a < n_ants; a++) {
            ant[a].h1_re[i] = q15_sat((int32_t)lrint(sum[a][0] * k / power));
            ant[a].h1_im[i] = q15_sat((int32_t)lrint(sum[a][1] * k / power));
            ant[a].h2_re[i] = q15_sat((int32_t)lrint(sum[a][2] * k / power));
            ant[a].h2_im[i] = q15_sat((int32_t)lrint(sum[a][3] * k / power));
        }
    }
}

/* Data field of an STBC frame, from one antenna or several with common timing and phase. ltf: FFT window of the first of the
 * two HT-LTFs. Returns 0, -1 when nothing came out, -2 when the capture ends before the frame. */
static int demod_stbc(ofdm_rx_t *rx, const ofdm_mrc_sig_t *sigs, size_t n, const double *sigma2, size_t ltf,
                      data_mode_t *md, ofdm_pkt_meta_t *meta, uint64_t t_start)
{
    const uint8_t n_ants = sigs->n_ants;
    const size_t data = ltf + 2u * OFDM_SYM_N + window_start(md) - (OFDM_CP_N - 2u); /* FFT window of the first data symbol */
    if (mode_sizes(md) != 0 || data + md->n_syms * md->sym_n > n + window_start(md) + OFDM_CP_N) {
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -2;
    }

    /* The first HT-LTF carries h1 + h2, the second h2 - h1. The legacy part went out with other delays between the chains:
     * its channel is of no use here. */
    stbc_ant_t ant[OFDM_MRC_MAX_ANTS];
    float pilot_re[OFDM_MRC_MAX_ANTS][2][4], pilot_im[OFDM_MRC_MAX_ANTS][2][4]; /* channel over the noise power */
    double low = sigma2[0], gain = 0.0;
    memset(ant, 0, sizeof(ant));
    for (uint8_t a = 1; a < n_ants; a++) if (sigma2[a] < low) low = sigma2[a];
    for (uint8_t a = 0; a < n_ants; a++) {
        stbc_ant_t *t = &ant[a];
        int16_t xr[64], xi[64], yr[64], yi[64];
        fft_symbol_scaled_buf(sigs->re[a] + ltf, sigs->im[a] + ltf, xr, xi);
        fft_symbol_scaled_buf(sigs->re[a] + ltf + OFDM_SYM_N, sigs->im[a] + ltf + OFDM_SYM_N, yr, yi);
        t->weight = low / sigma2[a];
        for (size_t i = 0; i < md->n_tones; i++) {
            const int b = md->tones[i], v = g_ofdm_htltf_freq[b];
            t->h1_re[i] = (int16_t)(v * (xr[b] - yr[b]) / 2);
            t->h1_im[i] = (int16_t)(v * (xi[b] - yi[b]) / 2);
            t->h2_re[i] = (int16_t)(v * (xr[b] + yr[b]) / 2);
            t->h2_im[i] = (int16_t)(v * (xi[b] + yi[b]) / 2);
            gain += ((double)t->h1_re[i] * t->h1_re[i] + (double)t->h1_im[i] * t->h1_im[i] +
                     (double)t->h2_re[i] * t->h2_re[i] + (double)t->h2_im[i] * t->h2_im[i]) / sigma2[a];
        }
        for (int i = 0; i < 4; i++) {
            const int b = g_ofdm_pilot_idx[i];
            const float w = 0.5f * (float)g_ofdm_htltf_freq[b] * (float)t->weight;
            pilot_re[a][0][i] = w * (float)(xr[b] - yr[b]);
            pilot_im[a][0][i] = w * (float)(xi[b] - yi[b]);
            pilot_re[a][1][i] = w * (float)(xr[b] + yr[b]);
            pilot_im[a][1][i] = w * (float)(xi[b] + yi[b]);
        }
    }
    const double snr = gain / (double)md->n_tones;
    rx->last_snr_db_x10 = (int32_t)lrint(100.0 * log10(snr + 1e-9));
    meta->snr_db_x10 = rx->last_snr_db_x10;

    /* The pilots are not in pairs: each chain sends its own signs, and the channels add. */
    static const int8_t ones[4] = {1, 1, 1, 1};
    window_track_t win = {0, 0.0f};
    size_t syms = 0;
    for (; syms < md->n_syms; syms++) {
        const size_t m = syms, off = data + m * md->sym_n + (size_t)win.shift;
        if (off + 64u > n) break;
        float pr[4] = {0.0f}, pi[4] = {0.0f};
        const float pol = (float)g_ofdm_pilot_pol[(3u + m) % 127u];
        for (uint8_t a = 0; a < n_ants; a++) {
            fft_symbol_scaled_buf(sigs->re[a] + off, sigs->im[a] + off, rx->fft_re, rx->fft_im);
            for (size_t i = 0; i < 56u; i++) {
                const int b = i < md->n_tones ? md->tones[i] : 0;
                rx->mrc_fft_re[a][m][i] = i < md->n_tones ? rx->fft_re[b] : 0;
                rx->mrc_fft_im[a][m][i] = i < md->n_tones ? rx->fft_im[b] : 0;
            }
            for (size_t i = 0; i < 4u; i++) {
                const int b = g_ofdm_pilot_idx[i];
                const float s1 = pol * (float)g_ofdm_stbc_psi[0][(m + i) & 3u], s2 = pol * (float)g_ofdm_stbc_psi[1][(m + i) & 3u];
                const float hr = s1 * pilot_re[a][0][i] + s2 * pilot_re[a][1][i];
                const float hi = s1 * pilot_im[a][0][i] + s2 * pilot_im[a][1][i];
                const float yr = (float)rx->fft_re[b], yi = (float)rx->fft_im[b];
                pr[i] += yr * hr + yi * hi;
                pi[i] += yi * hr - yr * hi;
            }
        }
        int64_t zr[4], zi[4];
        for (int i = 0; i < 4; i++) {
            zr[i] = (int64_t)pr[i];
            zi[i] = (int64_t)pi[i];
        }
        float th0 = 0.0f, th1 = 0.0f, kb = 0.0f;
        track_pilots_f(zr, zi, ones, &th0, &th1, &kb);
        rx->pil_th0[m] = th0;
        rx->pil_k[m] = kb;
        rx->pil_th1[m] = window_follow(rx, &win, m, th1);
    }
    syms &= ~(size_t)1u;

    const int qam = md->bpsc >= 4u;
    float th1_a, th1_b, mid_m;
    fit_slope(rx, syms, &th1_a, &th1_b, &mid_m);
    smooth_phase(rx, syms, qam, th1_a, th1_b, mid_m);
    const int skip_sfo = (fabsf(th1_a) < 0.0005f && fabsf(th1_b * (float)syms) < 0.0005f);
    const int16_t *sin_lut = ofdm_tbl_sin_q15();
    const int16_t *cos_lut = ofdm_tbl_cos_q15();
    const float rad_to_lut = (float)OFDM_TRIG_LUT_N / (float)(2.0 * M_PI);
    int16_t sfo_re[56], sfo_im[56];
    int8_t k_arr[56] = {0};
    float last_th1 = 1e9f;
    for (size_t i = 0; i < md->n_tones; i++) k_arr[i] = (int8_t)(md->tones[i] <= 31 ? md->tones[i] : md->tones[i] - 64);
    for (size_t m = 0; m < syms; m++) {
        const float th1 = slope_at(rx, m, th1_a, th1_b, mid_m);
        if (!skip_sfo && fabsf(th1 - last_th1) * 28.0f > 0.02f) {
            compute_sfo_lut(sfo_re, sfo_im, k_arr, md->n_tones, th1, cos_lut, sin_lut);
            last_th1 = th1;
        }
        const int32_t at = (int32_t)lrintf(-rx->pil_th0_sm[m] * rad_to_lut) & (int32_t)(OFDM_TRIG_LUT_N - 1u);
        for (uint8_t a = 0; a < n_ants; a++) {
            derotate_tones(rx->mrc_fft_re[a][m], rx->mrc_fft_im[a][m], cos_lut[at], sin_lut[at], sfo_re, sfo_im, skip_sfo);
        }
    }

    int16_t h_eff[56];
    int sh = stbc_weights(ant, n_ants, md->n_tones, h_eff);
    stbc_combine(rx, syms, ant, n_ants, sh);
    int16_t h_im[56] = {0};
    if (qam && syms >= 8u) match_gain(rx, syms, md->n_tones, h_eff, h_im);
    size_t llr_pos = eq_llr_deint_pass(rx, syms, md, h_eff, h_im, k_arr, 0.0f, 0.0f, 0.0f, 1, 0, snr);
    rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
    uint8_t seed = 0;
    int result = decode_payload(rx, llr_pos, md, &seed);
    /* Above that SNR a bad frame is not the fault of the channel estimate, as in the other two paths */
    if (result != PAYLOAD_GOOD && syms >= 8u && (n_ants == 1u || rx->last_snr_db_x10 < ofdm_clean_snr_x10(md->mcs_or_rate)) && hdd_wanted(rx)) {
        rx->stats.hdd_retries++;
        const uint64_t t = ofdm_now_ns();
        stbc_refine(rx, syms, md, ant, n_ants, h_eff);
        sh = stbc_weights(ant, n_ants, md->n_tones, h_eff);
        stbc_combine(rx, syms, ant, n_ants, sh);
        llr_pos = eq_llr_deint_pass(rx, syms, md, h_eff, h_im, k_arr, 0.0f, 0.0f, 0.0f, 1, 0, snr);
        rx->stats.ns_fft_eq += ofdm_now_ns() - t;
        result = decode_payload_again(rx, llr_pos, md, result, &seed);
    }
    return finish_frame(rx, md, result, seed, meta);
}

int ofdm_sync_and_demod(ofdm_rx_t *rx, size_t n_10m, ofdm_pkt_meta_t *meta)
{
    if (!rx || n_10m < 560u) return -1;
    rx->last_sync_valid = 0;
    rx->last_snr_db_x10 = 0;
    const uint64_t t_start = ofdm_now_ns();
    memset(meta, 0, sizeof(*meta));

    const int16_t *ltf_re = ofdm_tbl_lltf_td_re_s16();
    const int16_t *ltf_im = ofdm_tbl_lltf_td_im_s16();

    /* 1. Coarse Schmidl-Cox delay-16 autocorrelation over L-STF (first 340 samples). */
    size_t search_end = n_10m > 340u ? 340u : n_10m;
    size_t search_start = 16u;
    if (rx->sync_hint > 176u) { /* the L-STF ends 32 samples before that symbol */
        search_start = rx->sync_hint - 160u;
        if (rx->sync_hint < search_end) search_end = rx->sync_hint;
    }
    float best_metric = 0.0f;
    size_t stf_pos = 0;
    float cfo_coarse_rad = 0.0f;

    for (size_t i = search_start; i + 48u < search_end; i += 4) {
        int64_t rr = 0, ri = 0, pwr = 0;
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
        int32x4_t acc_r = vdupq_n_s32(0), acc_i = vdupq_n_s32(0), acc_p = vdupq_n_s32(0);
        for (size_t k = 0; k < 48u; k += 8u) {
            int16x8_t ar = vld1q_s16(rx->sig_re + i + k);
            int16x8_t ai = vld1q_s16(rx->sig_im + i + k);
            int16x8_t br = vld1q_s16(rx->sig_re + i + k - 16u);
            int16x8_t bi = vld1q_s16(rx->sig_im + i + k - 16u);
            acc_r = vmlal_s16(acc_r, vget_low_s16(ar), vget_low_s16(br));
            acc_r = vmlal_s16(acc_r, vget_low_s16(ai), vget_low_s16(bi));
            acc_r = vmlal_high_s16(acc_r, ar, br);
            acc_r = vmlal_high_s16(acc_r, ai, bi);
            acc_i = vmlal_s16(acc_i, vget_low_s16(ai), vget_low_s16(br));
            acc_i = vmlsl_s16(acc_i, vget_low_s16(ar), vget_low_s16(bi));
            acc_i = vmlal_high_s16(acc_i, ai, br);
            acc_i = vmlsl_high_s16(acc_i, ar, bi);
            acc_p = vmlal_s16(acc_p, vget_low_s16(ar), vget_low_s16(ar));
            acc_p = vmlal_s16(acc_p, vget_low_s16(ai), vget_low_s16(ai));
            acc_p = vmlal_high_s16(acc_p, ar, ar);
            acc_p = vmlal_high_s16(acc_p, ai, ai);
        }
        rr = (int64_t)vaddvq_s32(acc_r);
        ri = (int64_t)vaddvq_s32(acc_i);
        pwr = (int64_t)vaddvq_s32(acc_p);
#else
        for (size_t k = 0; k < 48u; k++) {
            int64_t ar = rx->sig_re[i + k],       ai = rx->sig_im[i + k];
            int64_t br = rx->sig_re[i + k - 16u], bi = rx->sig_im[i + k - 16u];
            rr += ar * br + ai * bi;
            ri += ai * br - ar * bi;
            pwr += ar * ar + ai * ai;
        }
#endif
        if (pwr > 10000) {
            float fr = (float)rr, fi = (float)ri, fp = (float)pwr;
            float norm_m2 = (fr * fr + fi * fi) / (fp * fp);
            if (norm_m2 > 0.28f && norm_m2 > best_metric) {
                best_metric = norm_m2;
                stf_pos = i;
                cfo_coarse_rad = ofdm_atan2f(fi, fr) * (1.0f / 16.0f);
            }
        }
    }
    if (best_metric == 0.0f) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* 2. Joint L-LTF1+L-LTF2 timing with +/-625 kHz STF CFO alias disambiguation. */
    size_t ltf_lo = (stf_pos > 48u) ? (stf_pos - 48u) : 0u;
    size_t ltf_hi = stf_pos + 240u;
    if (rx->sync_hint > 4u) {
        ltf_lo = rx->sync_hint - 4u;
        ltf_hi = rx->sync_hint + 5u;
    }
    size_t pre_n = n_10m > 560u ? 560u : n_10m;
    if (ltf_hi + 128u > pre_n) ltf_hi = (pre_n > 128u) ? (pre_n - 128u) : 0u;
    if (ltf_hi <= ltf_lo) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* Precompute 1D prefix energy sum over pre_n (rotation preserves |x|^2!). */
    int64_t psum[561];
    psum[0] = 0;
    for (size_t k = 0; k < pre_n; k++) {
        int64_t xr = rx->sig_re[k], xi = rx->sig_im[k];
        psum[k + 1u] = psum[k] + xr * xr + xi * xi;
    }
    float ltf_e2 = 0.0f;
    for (size_t k = 0; k < 64u; k++) {
        ltf_e2 += (float)ltf_re[k] * (float)ltf_re[k] + (float)ltf_im[k] * (float)ltf_im[k];
    }
    float inv_ltf_e = (ltf_e2 > 1e-6f) ? (1.0f / sqrtf(ltf_e2)) : 0.0f;

    int16_t tmp_re[560], tmp_im[560];
    int16_t best_tmp_re[560], best_tmp_im[560];

    static const int kAliases[3] = { 0, -1, 1 };
    float best_corr = 0.0f;
    float best_cfo_rad = cfo_coarse_rad;
    int32_t best_inc_coarse_q22 = 0;
    size_t t_ltf1 = 0;

    for (int ai = 0; ai < 3; ai++) {
        float cfo_try = cfo_coarse_rad + (float)kAliases[ai] * (float)(2.0 * M_PI / 16.0);
        int32_t inc_try_q22 = (int32_t)lrintf(cfo_try * (float)(1 << 22) / (float)(2.0 * M_PI));
        ofdm_nco_derotate_q15(rx->sig_re, rx->sig_im, tmp_re, tmp_im, pre_n, 0, inc_try_q22);

        size_t cand_ltf1 = 0;
        float cand_corr = 0.0f;
        if (find_ltf12_norm(tmp_re, tmp_im, pre_n, ltf_lo, ltf_hi,
                            ltf_re, ltf_im, psum, inv_ltf_e,
                            &cand_ltf1, &cand_corr) == 0 &&
            cand_corr > best_corr) {
            best_corr = cand_corr;
            best_cfo_rad = cfo_try;
            best_inc_coarse_q22 = inc_try_q22;
            t_ltf1 = cand_ltf1;
            memcpy(best_tmp_re, tmp_re, pre_n * sizeof(int16_t));
            memcpy(best_tmp_im, tmp_im, pre_n * sizeof(int16_t));
        }
        if (ai == 0 && best_corr >= 0.55f) break;
    }

    if (best_corr < 0.35f || t_ltf1 + 128u + 80u >= n_10m) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* 3. Fine CFO estimation between L-LTF1 and L-LTF2 on the saved rotated preamble buffer,
     * then apply combined (coarse + fine) CFO derotation ONCE across the full burst. */
    int64_t fr = 0, fi = 0;
    for (size_t k = 0; k < 64u; k++) {
        int64_t ar = best_tmp_re[t_ltf1 + 64u + k], ai = best_tmp_im[t_ltf1 + 64u + k];
        int64_t br = best_tmp_re[t_ltf1 + k],       bi = best_tmp_im[t_ltf1 + k];
        fr += ar * br + ai * bi;
        fi += ai * br - ar * bi;
    }
    float cfo_fine_rad = ofdm_atan2f((float)fi, (float)fr) * (1.0f / 64.0f);
    int32_t inc_fine_q22 = (int32_t)lrintf(cfo_fine_rad * (float)(1 << 22) / (float)(2.0 * M_PI));
    int32_t inc_total_q22 = best_inc_coarse_q22 + inc_fine_q22;
    ofdm_nco_derotate_q15(rx->sig_re, rx->sig_im, rx->sig_re, rx->sig_im,
                          n_10m, 0, inc_total_q22);

    meta->cfo_hz = (int32_t)lrintf((best_cfo_rad + cfo_fine_rad) *
                                   (float)OFDM_SAMPLE_RATE_10M / (float)(2.0 * M_PI));
    rx->last_sync_valid = 1;
    rx->last_t_ltf1 = t_ltf1;
    rx->last_sync_n = n_10m;
    rx->last_inc_total_q22 = inc_total_q22;
    rx->last_cfo_hz = meta->cfo_hz;

    /* 4. Channel estimation from averaged L-LTF1 + L-LTF2 (52 tones), 2-sample early CP. */
    const size_t cp_off = OFDM_CP_N - 2u;
    const size_t t_ltf_win = (t_ltf1 >= 2u) ? (t_ltf1 - 2u) : t_ltf1;
    const size_t lsig_sym_start = t_ltf1 + 128u;
    int16_t y1r[64], y1i[64];
    fft_symbol_scaled(rx, t_ltf_win);
    memcpy(y1r, rx->fft_re, sizeof(y1r));
    memcpy(y1i, rx->fft_im, sizeof(y1i));
    fft_symbol_scaled(rx, t_ltf_win + 64u);
    memset(rx->h_re, 0, sizeof(rx->h_re));
    memset(rx->h_im, 0, sizeof(rx->h_im));
    double n_acc_ltf = 0.0;
    for (int k = 0; k < 64; k++) {
        int8_t lv = g_ofdm_lltf_freq[k];
        if (!lv) continue;
        int32_t ar = ((int32_t)y1r[k] + (int32_t)rx->fft_re[k]) >> 1;
        int32_t ai = ((int32_t)y1i[k] + (int32_t)rx->fft_im[k]) >> 1;
        rx->h_re[k] = (int16_t)(ar * lv);
        rx->h_im[k] = (int16_t)(ai * lv);
        int32_t dr = (int32_t)y1r[k] - (int32_t)rx->fft_re[k];
        int32_t di = (int32_t)y1i[k] - (int32_t)rx->fft_im[k];
        n_acc_ltf += (double)dr * dr + (double)di * di;
    }
    double sigma2_est = n_acc_ltf / (2.0 * 52.0);
    if (!(sigma2_est > 1e-3)) sigma2_est = 1e-3;

    /* 5. Decode L-SIG */
    uint8_t lsig_rate = 0;
    uint16_t lsig_len = 0;
    if (decode_lsig(rx, lsig_sym_start + cp_off, g_ofdm_pilot_pol[0],
                    &lsig_rate, &lsig_len) != 0) {
        rx->stats.lsig_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }
    rx->stats.lsig_ok++;
    note_frame_end(rx, lsig_sym_start, lsig_rate, lsig_len);

    /* 6. Detect HT-MF 10 MHz vs Legacy 802.11a 10 MHz */
    data_mode_t md = legacy_mode(lsig_rate, lsig_len);
    size_t data_sym_start = lsig_sym_start + OFDM_SYM_N;
    size_t pilot_base = 1u;

    if (rx->cfg.phy_mode != OFDM_PHY_11A10 &&
        lsig_sym_start + OFDM_SYM_N * 4u <= n_10m) {
        int hr = check_and_decode_htsig(rx,
                                        lsig_sym_start + OFDM_SYM_N + cp_off,
                                        lsig_sym_start + OFDM_SYM_N * 2u + cp_off,
                                        rx->cfg.phy_mode == OFDM_PHY_HT10, &md);
        if (hr == 1) {
            rx->stats.htsig_ok++;
            note_ht_end(rx, lsig_sym_start, &md);
            if (rx->header_only) return -1;
            size_t ht_ltf_off = lsig_sym_start + OFDM_SYM_N * 4u + cp_off;
            if (ht_ltf_off + 64u > n_10m) {
                rx->stats.sync_fail++;
                rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
                return -1;
            }
            if (md.stbc) {
                const ofdm_mrc_sig_t one = {.re = {rx->sig_re}, .im = {rx->sig_im}, .n = {n_10m}, .n_ants = 1u};
                const int rc = demod_stbc(rx, &one, n_10m, &sigma2_est, ht_ltf_off, &md, meta, t_start);
                if (rc == -2) rx->stats.sync_fail++;
                return rc == 0 ? 0 : -1;
            }
            fft_symbol_scaled(rx, ht_ltf_off);

            /* Phase-align L-LTF to HT-LTF1 before 3-symbol averaging so turn-on CFO drift
             * never creates a phase discontinuity on HT-only edge tones (+/-27, +/-28). */
            int64_t cr = 0, ci = 0;
            for (int k = 0; k < 64; k++) {
                int8_t hv = g_ofdm_htltf_freq[k];
                if (!hv || !g_ofdm_lltf_freq[k]) continue;
                int64_t er = (int64_t)rx->fft_re[k] * hv;
                int64_t ei = (int64_t)rx->fft_im[k] * hv;
                int64_t lr = rx->h_re[k];
                int64_t li = rx->h_im[k];
                cr += er * lr + ei * li;
                ci += ei * lr - er * li;
            }
            float cmag = sqrtf((float)cr * (float)cr + (float)ci * (float)ci);
            int16_t ur = 32767, ui = 0;
            if (cmag > 1e-3f) {
                ur = (int16_t)lrintf(((float)cr / cmag) * 32767.0f);
                ui = (int16_t)lrintf(((float)ci / cmag) * 32767.0f);
            }
            const int same = ltf_same_channel(rx->h_re, rx->h_im, rx->fft_re, rx->fft_im, ur, ui, sigma2_est);
            for (int k = 0; k < 64; k++) {
                int8_t hv = g_ofdm_htltf_freq[k];
                if (!hv) continue;
                int32_t er = (int32_t)rx->fft_re[k] * hv;
                int32_t ei = (int32_t)rx->fft_im[k] * hv;
                if (same && g_ofdm_lltf_freq[k]) {
                    int32_t lr = (int32_t)q15_mul(rx->h_re[k], ur) - (int32_t)q15_mul(rx->h_im[k], ui);
                    int32_t li = (int32_t)q15_mul(rx->h_re[k], ui) + (int32_t)q15_mul(rx->h_im[k], ur);
                    rx->h_re[k] = (int16_t)((lr * 2 + er) / 3);
                    rx->h_im[k] = (int16_t)((li * 2 + ei) / 3);
                } else {
                    rx->h_re[k] = (int16_t)er;
                    rx->h_im[k] = (int16_t)ei;
                }
            }
            data_sym_start = lsig_sym_start + OFDM_SYM_N * 5u;
            pilot_base = 3u;
        } else if (hr < 0) {
            rx->stats.htsig_fail++;
            rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
            return -1;
        }
    }

    if (!md.is_ht && lsig_rate != OFDM_LSIG_RATE_QPSK_34) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    const size_t n_data_tones = md.n_tones;
    const int8_t *data_idx = md.tones;
    const int is_ht = md.is_ht, qam = md.bpsc >= 4u;

    /* Post-equalization SNR estimate from the final channel and L-LTF noise residual. */
    double snr_acc_1 = 0.0;
    for (size_t i = 0; i < n_data_tones; i++) {
        int b = data_idx[i];
        double hr = rx->h_re[b], hi = rx->h_im[b];
        snr_acc_1 += (hr * hr + hi * hi) / sigma2_est;
    }
    double snr_lin_1 = snr_acc_1 / (double)n_data_tones;
    rx->last_snr_db_x10 = (int32_t)lrint(100.0 * log10(snr_lin_1 + 1e-9));

    if (mode_sizes(&md) != 0) {
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }
    const size_t n_syms = md.n_syms;
    if (data_sym_start + n_syms * md.sym_n > n_10m + OFDM_CP_N) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* 7. Pass 1: FFT all data symbols, pack data tones, and extract unwrapped pilot CPE/SFO. */
    size_t actual_syms = 0;
    window_track_t win = {0, 0.0f};
    for (size_t m = 0; m < n_syms; m++) {
        const size_t off = data_sym_start + m * md.sym_n + window_start(&md) + (size_t)win.shift;
        if (off + 64u > n_10m) break;
        fft_symbol_scaled(rx, off);

        for (size_t i = 0; i < n_data_tones; i++) {
            int b = data_idx[i];
            rx->sym_re[m][i] = rx->fft_re[b];
            rx->sym_im[m][i] = rx->fft_im[b];
        }
        for (size_t i = n_data_tones; i < 56u; i++) {
            rx->sym_re[m][i] = 0;
            rx->sym_im[m][i] = 0;
        }

        int8_t p_pol = g_ofdm_pilot_pol[(pilot_base + m) % 127u];
        int8_t ep[4];
        if (is_ht) {
            for (int i = 0; i < 4; i++) ep[i] = (int8_t)(p_pol * g_ofdm_ht_psi[m & 3u][i]);
        } else {
            ep[0] = p_pol; ep[1] = p_pol; ep[2] = p_pol; ep[3] = (int8_t)(-p_pol);
        }

        int64_t pr[4], pi[4];
        for (int i = 0; i < 4; i++) {
            int b = g_ofdm_pilot_idx[i];
            int64_t yr = rx->fft_re[b], yi = rx->fft_im[b];
            int64_t hr = rx->h_re[b], hi = rx->h_im[b];
            pr[i] = yr * hr + yi * hi;
            pi[i] = yi * hr - yr * hi;
        }
        float th0 = 0.0f, th1 = 0.0f, kb = 0.0f;
        track_pilots_f(pr, pi, ep, &th0, &th1, &kb);
        rx->pil_th0[m] = th0;
        rx->pil_k[m] = kb;
        rx->pil_th1[m] = window_follow(rx, &win, m, th1);
        actual_syms++;
    }

    float th1_a, th1_b, mid_m;
    fit_slope(rx, actual_syms, &th1_a, &th1_b, &mid_m);
    smooth_phase(rx, actual_syms, qam, th1_a, th1_b, mid_m);

    /* Pack initial H and subcarrier indices k_arr[0..55]. */
    int16_t h_cur_re[56] __attribute__((aligned(16)));
    int16_t h_cur_im[56] __attribute__((aligned(16)));
    int8_t  k_arr[56];
    for (size_t i = 0; i < n_data_tones; i++) {
        int b = data_idx[i];
        h_cur_re[i] = rx->h_re[b];
        h_cur_im[i] = rx->h_im[b];
        k_arr[i] = (int8_t)(b <= 31 ? b : b - 64);
    }
    for (size_t i = n_data_tones; i < 56u; i++) {
        h_cur_re[i] = 0;
        h_cur_im[i] = 0;
        k_arr[i] = 0;
    }

    const int skip_sfo = (fabsf(th1_a) < 0.0005f && fabsf(th1_b * (float)actual_syms) < 0.0005f);

    /* Per-burst 16-QAM channel amplitude calibration (and phase smoothing on PA-compressed
     * bursts): removes ±40% LTF IMD3 ripple and any LTF-to-DATA gain offset cleanly. */
    if (qam && actual_syms >= 8u) {
        if (rx->last_pa_compressed) {
            /* De-ramp linear delay slope, 5-tap complex MA, re-ramp to scrub LTF phase ripple. */
            float ar_adj = 0.0f, ai_adj = 0.0f;
            for (size_t i = 0; i + 1u < n_data_tones; i++) {
                if (k_arr[i + 1u] - k_arr[i] != 1) continue;
                float r0 = (float)h_cur_re[i], i0 = (float)h_cur_im[i];
                float r1 = (float)h_cur_re[i + 1u], i1 = (float)h_cur_im[i + 1u];
                ar_adj += r1 * r0 + i1 * i0;
                ai_adj += i1 * r0 - r1 * i0;
            }
            float ph_sl = ofdm_atan2f(ai_adj, ar_adj);
            float fr_fl[56], fi_fl[56];
            for (size_t i = 0; i < n_data_tones; i++) {
                float ang = -ph_sl * (float)k_arr[i];
                float ca = cosf(ang), sa = sinf(ang);
                float hr = (float)h_cur_re[i], hi = (float)h_cur_im[i];
                fr_fl[i] = hr * ca - hi * sa;
                fi_fl[i] = hr * sa + hi * ca;
            }
            for (size_t i = 0; i < n_data_tones; i++) {
                size_t lo = (i > 2u) ? (i - 2u) : 0u;
                size_t hi = (i + 3u < n_data_tones) ? (i + 3u) : n_data_tones;
                float sr = 0.0f, si = 0.0f;
                for (size_t j = lo; j < hi; j++) { sr += fr_fl[j]; si += fi_fl[j]; }
                float inv = 1.0f / (float)(hi - lo);
                sr *= inv; si *= inv;
                float ang = ph_sl * (float)k_arr[i];
                float ca = cosf(ang), sa = sinf(ang);
                h_cur_re[i] = q15_sat((int32_t)lrintf(sr * ca - si * sa));
                h_cur_im[i] = q15_sat((int32_t)lrintf(sr * sa + si * ca));
            }
        }
        if (rx->last_pa_compressed) {
            const float debias = 1.05f;
            for (size_t i = 0; i < n_data_tones; i++) {
                double psum = 0.0;
                for (size_t m = 0; m < actual_syms; m++) {
                    double yr = (double)rx->sym_re[m][i];
                    double yi = (double)rx->sym_im[m][i];
                    psum += yr * yr + yi * yi;
                }
                float drms = (float)sqrt(psum / (double)actual_syms) / debias;
                float hr = (float)h_cur_re[i], hi = (float)h_cur_im[i];
                float hmag = sqrtf(hr * hr + hi * hi);
                if (hmag > 1.0f && drms > 1.0f) {
                    float sc = drms / hmag;
                    h_cur_re[i] = q15_sat((int32_t)lrintf(hr * sc));
                    h_cur_im[i] = q15_sat((int32_t)lrintf(hi * sc));
                }
            }
        } else {
            match_gain(rx, actual_syms, n_data_tones, h_cur_re, h_cur_im);
        }
    }

    /* 8. Attempt 1 (fast path): aligned-LTF equalize + CPE/SFO derotate in-place + Viterbi. */
    size_t llr_pos = eq_llr_deint_pass(rx, actual_syms, &md, h_cur_re, h_cur_im, k_arr,
                                       th1_a, th1_b, mid_m, skip_sfo, 1, snr_lin_1);
    rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;

    uint8_t seed = 0;
    int result = decode_payload(rx, llr_pos, &md, &seed);

    /* 9. Attempt 2 (retry-only H_dd): run ONLY when Attempt 1 failed FCS and frame is not a
     * high-SNR clean non-Falcon Wi-Fi frame. Reuses derotated sym_re/im.
     * defer_hdd: 0 = always (single-antenna / standalone), 1 = never (diversity secondary),
     * 2 = adaptive (diversity primary: run H_dd only on high-SNR bursts; weak links go MRC). */
    if (result != PAYLOAD_GOOD && actual_syms >= 8u && hdd_wanted(rx)) {
        rx->stats.hdd_retries++;
        uint64_t t_eq2 = ofdm_now_ns();
        compute_hdd_from_derotated(rx, actual_syms, n_data_tones, h_cur_re, h_cur_im, md.bpsc);
        llr_pos = eq_llr_deint_pass(rx, actual_syms, &md, h_cur_re, h_cur_im, k_arr,
                                    th1_a, th1_b, mid_m, skip_sfo, 0, snr_lin_1);
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_eq2;
        result = decode_payload_again(rx, llr_pos, &md, result, &seed);
    }
    meta->snr_db_x10 = rx->last_snr_db_x10;
    return finish_frame(rx, &md, result, seed, meta);
}

/* ==========================================================================================
 * Retry-only coherent multi-antenna MRC path
 *
 * All Sparrow2 antennas share one LO and sample clock, so the burst timing and CFO are common.
 * The retry path estimates timing/CFO jointly across antennas, estimates each antenna's channel
 * H_a[k] and noise variance sigma_a^2 from the L-LTFs, then combines EVERY subcarrier with
 *     Z[k] = sum_a w_a * (conj(H_a[k]) * Y_a[k]),   w_a ~ 1 / sigma_a^2
 * using exact 32-bit widening multiplies (VMULL/VMLAL S16->S32) and per-antenna Q15 weights.
 * A weak/faded antenna therefore cannot pollute a clean one, while in noise-limited links the
 * combined SNR approaches the sum of both antennas (+3 dB for two equal antennas in AWGN).
 * ========================================================================================== */

static inline void stf_autocorr_at(const int16_t *sr, const int16_t *si, size_t i,
                                   int64_t *rr, int64_t *ri, int64_t *pwr)
{
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    int32x4_t acc_r = vdupq_n_s32(0), acc_i = vdupq_n_s32(0), acc_p = vdupq_n_s32(0);
    for (size_t k = 0; k < 48u; k += 8u) {
        int16x8_t ar = vld1q_s16(sr + i + k);
        int16x8_t ai = vld1q_s16(si + i + k);
        int16x8_t br = vld1q_s16(sr + i + k - 16u);
        int16x8_t bi = vld1q_s16(si + i + k - 16u);
        acc_r = vmlal_s16(acc_r, vget_low_s16(ar), vget_low_s16(br));
        acc_r = vmlal_s16(acc_r, vget_low_s16(ai), vget_low_s16(bi));
        acc_r = vmlal_high_s16(acc_r, ar, br);
        acc_r = vmlal_high_s16(acc_r, ai, bi);
        acc_i = vmlal_s16(acc_i, vget_low_s16(ai), vget_low_s16(br));
        acc_i = vmlsl_s16(acc_i, vget_low_s16(ar), vget_low_s16(bi));
        acc_i = vmlal_high_s16(acc_i, ai, br);
        acc_i = vmlsl_high_s16(acc_i, ar, bi);
        acc_p = vmlal_s16(acc_p, vget_low_s16(ar), vget_low_s16(ar));
        acc_p = vmlal_s16(acc_p, vget_low_s16(ai), vget_low_s16(ai));
        acc_p = vmlal_high_s16(acc_p, ar, ar);
        acc_p = vmlal_high_s16(acc_p, ai, ai);
    }
    *rr = (int64_t)vaddvq_s32(acc_r);
    *ri = (int64_t)vaddvq_s32(acc_i);
    *pwr = (int64_t)vaddvq_s32(acc_p);
#else
    int64_t r = 0, im = 0, p = 0;
    for (size_t k = 0; k < 48u; k++) {
        int64_t ar = sr[i + k], ai = si[i + k];
        int64_t br = sr[i + k - 16u], bi = si[i + k - 16u];
        r += ar * br + ai * bi;
        im += ai * br - ar * bi;
        p += ar * ar + ai * ai;
    }
    *rr = r;
    *ri = im;
    *pwr = p;
#endif
}

/* Joint L-LTF1+L-LTF2 matched-filter timing search across antennas (sum of normalized energies). */
static int find_ltf12_mrc(int16_t *const *re, int16_t *const *im, uint8_t n_ants,
                          const int64_t psum[OFDM_MRC_MAX_ANTS][561],
                          size_t lo, size_t hi,
                          const int16_t *ltf_re, const int16_t *ltf_im,
                          float inv_ltf_e, size_t *out_ltf1, float *out_corr)
{
    if (hi + 128u > 560u) hi = 560u - 128u;
    if (hi <= lo) return -1;

    float best_sq = 0.0f;
    size_t coarse_pos = lo;
    for (size_t pos = lo; pos < hi; pos++) {
        float m_sq = 0.0f;
        for (uint8_t a = 0; a < n_ants; a++) {
            int64_t e1 = psum[a][pos + 64u] - psum[a][pos];
            int64_t e2 = psum[a][pos + 128u] - psum[a][pos + 64u];
            if (e1 <= 0 || e2 <= 0) continue;
            int64_t c1r, c1i, c2r, c2i;
            ltf_dot64(re[a] + pos, im[a] + pos, ltf_re, ltf_im, &c1r, &c1i);
            ltf_dot64(re[a] + pos + 64u, im[a] + pos + 64u, ltf_re, ltf_im, &c2r, &c2i);
            float s1 = ((float)c1r * (float)c1r + (float)c1i * (float)c1i) / (float)e1;
            float s2 = ((float)c2r * (float)c2r + (float)c2i * (float)c2i) / (float)e2;
            m_sq += s1 + s2;
        }
        if (m_sq > best_sq) {
            best_sq = m_sq;
            coarse_pos = pos;
        }
    }

    size_t f_lo = (coarse_pos > lo + 3u) ? (coarse_pos - 3u) : lo;
    size_t f_hi = coarse_pos + 4u;
    if (f_hi > hi) f_hi = hi;

    float best = 0.0f;
    size_t best_pos = coarse_pos;
    for (size_t pos = f_lo; pos < f_hi; pos++) {
        float msum = 0.0f;
        for (uint8_t a = 0; a < n_ants; a++) {
            int64_t e1 = psum[a][pos + 64u] - psum[a][pos];
            int64_t e2 = psum[a][pos + 128u] - psum[a][pos + 64u];
            if (e1 <= 0 || e2 <= 0) continue;
            int64_t c1r, c1i, c2r, c2i;
            ltf_dot64(re[a] + pos, im[a] + pos, ltf_re, ltf_im, &c1r, &c1i);
            ltf_dot64(re[a] + pos + 64u, im[a] + pos + 64u, ltf_re, ltf_im, &c2r, &c2i);
            float m1 = sqrtf((float)c1r * (float)c1r + (float)c1i * (float)c1i) /
                       sqrtf((float)e1) * inv_ltf_e;
            float m2 = sqrtf((float)c2r * (float)c2r + (float)c2i * (float)c2i) /
                       sqrtf((float)e2) * inv_ltf_e;
            msum += 0.5f * (m1 + m2);
        }
        if (msum > best) {
            best = msum;
            best_pos = pos;
        }
    }
    *out_ltf1 = best_pos;
    *out_corr = best;
    return 0;
}

/* Compute per-antenna dynamic H scale + noise-variance (1/sigma^2) Q15 weights.
 * H_sc[a][k] fits int16 with max component <= 8192 so exact 32-bit products never overflow. */
static int mrc_build_weights(const int16_t h_re[OFDM_MRC_MAX_ANTS][64],
                             const int16_t h_im[OFDM_MRC_MAX_ANTS][64],
                             const double sigma2[OFDM_MRC_MAX_ANTS], uint8_t n_ants,
                             const int8_t *tone_idx, size_t n_tones,
                             int16_t hs_re[OFDM_MRC_MAX_ANTS][64],
                             int16_t hs_im[OFDM_MRC_MAX_ANTS][64],
                             int32_t w_q[OFDM_MRC_MAX_ANTS],
                             double *out_mean_p, double *out_tone_p)
{
    double c[OFDM_MRC_MAX_ANTS] = {0};
    int shift[OFDM_MRC_MAX_ANTS] = {0};
    double sumc = 0.0;

    memset(hs_re, 0, OFDM_MRC_MAX_ANTS * 64u * sizeof(int16_t));
    memset(hs_im, 0, OFDM_MRC_MAX_ANTS * 64u * sizeof(int16_t));
    memset(w_q, 0, OFDM_MRC_MAX_ANTS * sizeof(int32_t));

    for (uint8_t a = 0; a < n_ants; a++) {
        int32_t hmax = 0;
        for (int k = 0; k < 64; k++) {
            int32_t ar = h_re[a][k] < 0 ? -(int32_t)h_re[a][k] : (int32_t)h_re[a][k];
            int32_t ai = h_im[a][k] < 0 ? -(int32_t)h_im[a][k] : (int32_t)h_im[a][k];
            if (ar > hmax) hmax = ar;
            if (ai > hmax) hmax = ai;
        }
        if (hmax <= 0 || !(sigma2[a] > 1e-9)) continue;
        int sh = 0;
        if (hmax <= 8192) {
            while (sh < 8 && (hmax << (sh + 1)) <= 8192) sh++;
        } else {
            while (sh > -8 && (hmax >> (-sh)) > 8192) sh--;
        }
        shift[a] = sh;
        for (int k = 0; k < 64; k++) {
            int32_t vr = (sh >= 0) ? ((int32_t)h_re[a][k] * (1 << sh))
                                   : ((int32_t)h_re[a][k] >> (-sh));
            int32_t vi = (sh >= 0) ? ((int32_t)h_im[a][k] * (1 << sh))
                                   : ((int32_t)h_im[a][k] >> (-sh));
            if (vr > 8192) vr = 8192; else if (vr < -8192) vr = -8192;
            if (vi > 8192) vi = 8192; else if (vi < -8192) vi = -8192;
            hs_re[a][k] = (int16_t)vr;
            hs_im[a][k] = (int16_t)vi;
        }
        c[a] = ldexp(1.0, -sh) / sigma2[a];
        sumc += c[a];
    }
    if (!(sumc > 0.0)) return -1;

    int last = -1;
    for (uint8_t a = 0; a < n_ants; a++) if (c[a] > 0.0) last = (int)a;
    int total = 0;
    for (uint8_t a = 0; a < n_ants; a++) {
        if (c[a] <= 0.0) { w_q[a] = 0; continue; }
        if ((int)a == last) {
            int q = 32768 - total;
            if (q > 32767) q = 32767;
            if (q < 0) q = 0;
            w_q[a] = q;
        } else {
            int q = (int)lrint((c[a] / sumc) * 32768.0);
            if (q < 0) q = 0;
            if (q > 32767) q = 32767;
            w_q[a] = q;
            total += q;
        }
    }

    /* Effective combined channel power in the same int32 units as Z_total. */
    double acc = 0.0;
    for (size_t ti = 0; ti < n_tones; ti++) {
        int b = (uint8_t)tone_idx[ti];
        double bin = 0.0;
        for (uint8_t a = 0; a < n_ants; a++) {
            if (w_q[a] == 0) continue;
            int32_t hr = hs_re[a][b], hi = hs_im[a][b];
            bin += ((double)w_q[a] / 32768.0) *
                   (double)(hr * hr + hi * hi) * ldexp(1.0, -shift[a]);
        }
        if (out_tone_p && ti < 64u) out_tone_p[ti] = bin;
        acc += bin;
    }
    double p_eff = acc / (double)n_tones;
    if (!(p_eff > 1e-9)) return -1;
    *out_mean_p = p_eff;
    return 0;
}

/* FFT one symbol on every active antenna and combine Y*conj(H) with exact widening multiplies.
 * When cache_rx != NULL, also caches each active antenna's n_data_tones bins at cache_m so
 * mrc_hdd_refine executes with ZERO extra FFTs. */
static void mrc_combine_symbol_cache(ofdm_rx_t *cache_rx, size_t cache_m,
                                     const int8_t *cache_idx, size_t cache_n_tones,
                                     const ofdm_mrc_sig_t *sigs,
                                     const int16_t hs_re[OFDM_MRC_MAX_ANTS][64],
                                     const int16_t hs_im[OFDM_MRC_MAX_ANTS][64],
                                     const int32_t w_q[OFDM_MRC_MAX_ANTS],
                                     size_t offset, int32_t z_re[64], int32_t z_im[64])
{
    memset(z_re, 0, 64u * sizeof(int32_t));
    memset(z_im, 0, 64u * sizeof(int32_t));
    for (uint8_t a = 0; a < sigs->n_ants; a++) {
        if (w_q[a] == 0) continue;
        int16_t fre[64] __attribute__((aligned(16)));
        int16_t fim[64] __attribute__((aligned(16)));
        fft_symbol_scaled_buf(sigs->re[a] + offset, sigs->im[a] + offset, fre, fim);
        if (cache_rx && cache_idx) {
            for (size_t i = 0; i < cache_n_tones; i++) {
                int b = cache_idx[i];
                cache_rx->mrc_fft_re[a][cache_m][i] = fre[b];
                cache_rx->mrc_fft_im[a][cache_m][i] = fim[b];
            }
        }
#if defined(__ARM_NEON) && defined(__aarch64__)
        const int32_t wq = w_q[a] > 32767 ? 32767 : w_q[a];
        const int32x4_t vw = vdupq_n_s32((int32_t)((uint32_t)wq << 16));
        for (size_t i = 0; i < 64u; i += 8u) {
            int16x8_t yr = vld1q_s16(fre + i);
            int16x8_t yi = vld1q_s16(fim + i);
            int16x8_t hr = vld1q_s16(hs_re[a] + i);
            int16x8_t hi = vld1q_s16(hs_im[a] + i);
            /* Exact 16x16 -> 32-bit widening products: no Q15 underflow on weak tones. */
            int32x4_t pr_lo = vmlal_s16(vmull_s16(vget_low_s16(yr), vget_low_s16(hr)),
                                        vget_low_s16(yi), vget_low_s16(hi));
            int32x4_t pr_hi = vmlal_high_s16(vmull_high_s16(yr, hr), yi, hi);
            int32x4_t pi_lo = vmlsl_s16(vmull_s16(vget_low_s16(yi), vget_low_s16(hr)),
                                        vget_low_s16(yr), vget_low_s16(hi));
            int32x4_t pi_hi = vmlsl_high_s16(vmull_high_s16(yi, hr), yr, hi);
            pr_lo = vqrdmulhq_s32(pr_lo, vw);
            pr_hi = vqrdmulhq_s32(pr_hi, vw);
            pi_lo = vqrdmulhq_s32(pi_lo, vw);
            pi_hi = vqrdmulhq_s32(pi_hi, vw);
            vst1q_s32(z_re + i,      vaddq_s32(vld1q_s32(z_re + i),      pr_lo));
            vst1q_s32(z_re + i + 4u, vaddq_s32(vld1q_s32(z_re + i + 4u), pr_hi));
            vst1q_s32(z_im + i,      vaddq_s32(vld1q_s32(z_im + i),      pi_lo));
            vst1q_s32(z_im + i + 4u, vaddq_s32(vld1q_s32(z_im + i + 4u), pi_hi));
        }
#else
        const int32_t wq = w_q[a];
        for (size_t i = 0; i < 64u; i++) {
            int32_t pr = (int32_t)fre[i] * (int32_t)hs_re[a][i] +
                         (int32_t)fim[i] * (int32_t)hs_im[a][i];
            int32_t pi = (int32_t)fim[i] * (int32_t)hs_re[a][i] -
                         (int32_t)fre[i] * (int32_t)hs_im[a][i];
            z_re[i] += (int32_t)(((int64_t)pr * wq + 16384) >> 15);
            z_im[i] += (int32_t)(((int64_t)pi * wq + 16384) >> 15);
        }
#endif
    }
}

static void mrc_combine_symbol(const ofdm_mrc_sig_t *sigs,
                               const int16_t hs_re[OFDM_MRC_MAX_ANTS][64],
                               const int16_t hs_im[OFDM_MRC_MAX_ANTS][64],
                               const int32_t w_q[OFDM_MRC_MAX_ANTS],
                               size_t offset, int32_t z_re[64], int32_t z_im[64])
{
    mrc_combine_symbol_cache(NULL, 0, NULL, 0, sigs, hs_re, hs_im, w_q, offset, z_re, z_im);
}

static int decode_lsig_mrc(ofdm_rx_t *rx, const ofdm_mrc_sig_t *sigs,
                           const int16_t hs_re[OFDM_MRC_MAX_ANTS][64],
                           const int16_t hs_im[OFDM_MRC_MAX_ANTS][64],
                           const int32_t w_q[OFDM_MRC_MAX_ANTS],
                           size_t sym_off, int8_t pol,
                           uint8_t *out_rate, uint16_t *out_len)
{
    (void)rx;
    const uint8_t *d48 = ofdm_tbl_deint_48();
    int32_t z_re[64], z_im[64];
    mrc_combine_symbol(sigs, hs_re, hs_im, w_q, sym_off, z_re, z_im);

    int64_t pr[4], pi[4];
    int8_t ep[4] = {pol, pol, pol, (int8_t)(-pol)};
    for (int i = 0; i < 4; i++) {
        int b = g_ofdm_pilot_idx[i];
        pr[i] = z_re[b];
        pi[i] = z_im[b];
    }
    float ca, sa;
    header_rotation(pr, pi, ep, &ca, &sa);

    float zr[48], zabs = 0.0f;
    for (int i = 0; i < 48; i++) {
        int b = g_ofdm_data_idx_48[i];
        float er = (float)z_re[b], ei = (float)z_im[b];
        zr[i] = er * ca - ei * sa;
        zabs += fabsf(zr[i]);
    }
    float inv_sc = zabs > 1.0f ? (4.5f * 48.0f / zabs) : 1.0f;
    int8_t llr48[48];
    for (int k = 0; k < 48; k++) llr48[k] = to_llr4_f(zr[d48[k]], inv_sc);
    uint8_t bits[24];
    uint64_t dec[24];
    ofdm_viterbi_decode_r12(llr48, 24u, dec, bits, 1);
    int par = 0;
    for (int i = 0; i <= 17; i++) par ^= bits[i];
    if (par != 0 || bits[4] != 0) return -1;
    uint8_t rate = (uint8_t)(bits[0] | (bits[1] << 1) | (bits[2] << 2) | (bits[3] << 3));
    uint16_t len = 0;
    for (int i = 0; i < 12; i++) len |= (uint16_t)((bits[5 + i] & 1u) << i);
    if (len < 14u || len > OFDM_MAX_PSDU_BYTES) return -1;
    *out_rate = rate;
    *out_len = len;
    return 0;
}

static int check_and_decode_htsig_mrc(ofdm_rx_t *rx, const ofdm_mrc_sig_t *sigs,
                                      const int16_t hs_re[OFDM_MRC_MAX_ANTS][64],
                                      const int16_t hs_im[OFDM_MRC_MAX_ANTS][64],
                                      const int32_t w_q[OFDM_MRC_MAX_ANTS],
                                      size_t sym1_off, size_t sym2_off, int force_ht,
                                      data_mode_t *md)
{
    const uint8_t *d48 = ofdm_tbl_deint_48();
    int8_t llr96[96];
    float re_e = 0.0f, im_e = 0.0f;

    for (int s = 0; s < 2; s++) {
        size_t off = (s == 0) ? sym1_off : sym2_off;
        int8_t pol = g_ofdm_pilot_pol[1 + s];
        int32_t z_re[64], z_im[64];
        mrc_combine_symbol(sigs, hs_re, hs_im, w_q, off, z_re, z_im);
        int64_t pr[4], pi[4];
        int8_t ep[4] = {pol, pol, pol, (int8_t)(-pol)};
        for (int i = 0; i < 4; i++) {
            int b = g_ofdm_pilot_idx[i];
            pr[i] = z_re[b];
            pi[i] = z_im[b];
        }
        float ca, sa;
        header_rotation(pr, pi, ep, &ca, &sa);

        float zr[48], zi[48], zabs = 0.0f;
        for (int i = 0; i < 48; i++) {
            int b = g_ofdm_data_idx_48[i];
            float er = (float)z_re[b], ei = (float)z_im[b];
            zr[i] = er * ca - ei * sa;
            zi[i] = er * sa + ei * ca;
            if (s == 0) {
                re_e += zr[i] * zr[i];
                im_e += zi[i] * zi[i];
            }
            zabs += fabsf(zi[i]);
        }
        if (s == 0 && !force_ht && im_e <= re_e * 1.5f) return 0;
        float inv_sc = zabs > 1.0f ? (4.5f * 48.0f / zabs) : 1.0f;
        for (int k = 0; k < 48; k++) llr96[s * 48 + k] = to_llr4_f(zi[d48[k]], inv_sc);
    }

    uint8_t bits[48];
    uint64_t dec[48];
    ofdm_viterbi_decode_r12(llr96, 48u, dec, bits, 1);
    return parse_htsig(rx, bits, md);
}

/* Common CPE/SFO derotation of the stored int32 MRC symbols -> 4-bit soft LLRs.
 * When store_derotated!=0 the derotated combined symbols are written back for H_dd decisions. */
static size_t mrc_llr_pass(ofdm_rx_t *rx, size_t actual_syms,
                           const data_mode_t *md, const int8_t k_arr[56],
                           float th1_a, float th1_b, float mid_m, int skip_sfo,
                           double mean_p, double snr, int store_derotated)
{
    const size_t n_data_tones = md->n_tones, n_cbps = md->n_cbps;
    const int qam = md->bpsc >= 4u, qam64 = md->bpsc == 6u;
    const int16_t *sin_lut = ofdm_tbl_sin_q15();
    const int16_t *cos_lut = ofdm_tbl_cos_q15();
    const float rad_to_lut = (float)OFDM_TRIG_LUT_N / (float)(2.0 * M_PI);
    int16_t sfo_re[56] __attribute__((aligned(16)));
    int16_t sfo_im[56] __attribute__((aligned(16)));
    float last_th1 = 1e9f;
    const double steps = level_steps(rx, md->bpsc, snr);
    const double g_use = steps * sqrt((double)point_power(md->bpsc)) / mean_p;
    size_t llr_pos = 0;
    for (size_t m = 0; m < actual_syms; m++) {
        const float th1_m = slope_at(rx, m, th1_a, th1_b, mid_m);
        if (!skip_sfo && (m == 0 || fabsf(th1_m - last_th1) * 28.0f > 0.02f)) {
            compute_sfo_lut(sfo_re, sfo_im, k_arr, n_data_tones, th1_m, cos_lut, sin_lut);
            last_th1 = th1_m;
        }
        int32_t cidx = (int32_t)lrintf(-rx->pil_th0_sm[m] * rad_to_lut) &
                       (int32_t)(OFDM_TRIG_LUT_N - 1u);
        int16_t c0 = cos_lut[cidx];
        int16_t s0 = sin_lut[cidx];

        int8_t sym_raw[336];
        for (size_t i = 0; i < n_data_tones; i++) {
            int32_t zr = rx->mrc_re[m][i], zi = rx->mrc_im[m][i];
            int32_t r1 = q15_mul_s32(zr, c0) - q15_mul_s32(zi, s0);
            int32_t i1 = q15_mul_s32(zr, s0) + q15_mul_s32(zi, c0);
            if (!skip_sfo) {
                int32_t r2 = q15_mul_s32(r1, sfo_re[i]) - q15_mul_s32(i1, sfo_im[i]);
                int32_t i2 = q15_mul_s32(r1, sfo_im[i]) + q15_mul_s32(i1, sfo_re[i]);
                r1 = r2;
                i1 = i2;
            }
            if (store_derotated) {
                rx->mrc_re[m][i] = r1;
                rx->mrc_im[m][i] = i1;
            }
            if (!qam) {
                double lr = (double)r1 * g_use;
                double li = (double)i1 * g_use;
                int vr = (int)lrint(lr), vi = (int)lrint(li);
                if (vr > 7) vr = 7; else if (vr < -7) vr = -7;
                if (vi > 7) vi = 7; else if (vi < -7) vi = -7;
                sym_raw[i * 2u] = (int8_t)vr;
                sym_raw[i * 2u + 1u] = (int8_t)vi;
            } else {
                /* Exact max-log per-tone 16-QAM LLRs weighted by p_tone / mean_p. */
                double wr = (double)r1 * g_use;
                double wi = (double)i1 * g_use;
                double p_tone = (i < 56u) ? rx->mrc_tone_p[i] : 0.0;
                double bnd = 2.0 * steps * p_tone / mean_p;
                if (qam64) {
                    llr64(wr, bnd, sym_raw + 6u * i);
                    llr64(wi, bnd, sym_raw + 6u * i + 3u);
                    continue;
                }
                double awr = wr < 0 ? -wr : wr;
                double awi = wi < 0 ? -wi : wi;
                double m0 = (awr <= bnd) ? wr : (2.0 * wr - (wr >= 0.0 ? bnd : -bnd));
                double m2 = (awi <= bnd) ? wi : (2.0 * wi - (wi >= 0.0 ? bnd : -bnd));
                int l0 = (int)lrint(m0), l1 = (int)lrint(bnd - awr);
                int l2 = (int)lrint(m2), l3 = (int)lrint(bnd - awi);
                if (l0 > 7) l0 = 7; else if (l0 < -7) l0 = -7;
                if (l1 > 7) l1 = 7; else if (l1 < -7) l1 = -7;
                if (l2 > 7) l2 = 7; else if (l2 < -7) l2 = -7;
                if (l3 > 7) l3 = 7; else if (l3 < -7) l3 = -7;
                sym_raw[i * 4u + 0u] = (int8_t)l0;
                sym_raw[i * 4u + 1u] = (int8_t)l1;
                sym_raw[i * 4u + 2u] = (int8_t)l2;
                sym_raw[i * 4u + 3u] = (int8_t)l3;
            }
        }
        store_llrs(rx->llrs + llr_pos, sym_raw, md);
        llr_pos += n_cbps;
    }
    return llr_pos;
}

/* Decision-directed per-antenna channel refinement from the combined-symbol decisions.
 * Recomputes H_a (anchor 4:actual_syms, same weighting as the single-antenna H_dd path),
 * rebuilds noise-weighted MRC coefficients and re-combines raw data symbols for attempt 2. */
static int mrc_hdd_refine(ofdm_rx_t *rx, const ofdm_mrc_sig_t *sigs,
                          int16_t h_re_a[OFDM_MRC_MAX_ANTS][64],
                          int16_t h_im_a[OFDM_MRC_MAX_ANTS][64],
                          const double sigma2[OFDM_MRC_MAX_ANTS], uint8_t n_ants,
                          int16_t hs_re[OFDM_MRC_MAX_ANTS][64],
                          int16_t hs_im[OFDM_MRC_MAX_ANTS][64],
                          int32_t w_q[OFDM_MRC_MAX_ANTS], double *mean_p,
                          size_t actual_syms, size_t n_data_tones, const int8_t *data_idx,
                          const int8_t k_arr[56], float th1_a, float th1_b, float mid_m,
                          int skip_sfo, unsigned bpsc)
{
    int64_t acc_re[OFDM_MRC_MAX_ANTS][56];
    int64_t acc_im[OFDM_MRC_MAX_ANTS][56];
    int64_t x2_acc[56];
    memset(acc_re, 0, sizeof(acc_re));
    memset(acc_im, 0, sizeof(acc_im));
    memset(x2_acc, 0, sizeof(x2_acc));
    const int top = highest_level(bpsc);
    const int64_t k2 = point_power(bpsc);
    const double k = sqrt((double)k2);
    const int64_t k_q15 = llrint(k * 32768.0);
    double to_units[56];
    for (size_t i = 0; i < 56u; i++) to_units[i] = rx->mrc_tone_p[i] > 0.0 ? k / rx->mrc_tone_p[i] : 0.0;

    const int16_t *sin_lut = ofdm_tbl_sin_q15();
    const int16_t *cos_lut = ofdm_tbl_cos_q15();
    const float rad_to_lut = (float)OFDM_TRIG_LUT_N / (float)(2.0 * M_PI);
    int16_t sfo_re[56] __attribute__((aligned(16)));
    int16_t sfo_im[56] __attribute__((aligned(16)));
    float last_th1 = 1e9f;
    (void)sigs;
    /* Uses per-antenna FFT data tones cached in rx->mrc_fft_re/im during Pass 1:
     * ZERO extra FFTs in mrc_hdd_refine! */
    for (size_t m = 0; m < actual_syms; m++) {
        const float th1_m = slope_at(rx, m, th1_a, th1_b, mid_m);
        if (!skip_sfo && (m == 0 || fabsf(th1_m - last_th1) * 28.0f > 0.02f)) {
            compute_sfo_lut(sfo_re, sfo_im, k_arr, n_data_tones, th1_m, cos_lut, sin_lut);
            last_th1 = th1_m;
        }
        int32_t cidx = (int32_t)lrintf(-rx->pil_th0_sm[m] * rad_to_lut) &
                       (int32_t)(OFDM_TRIG_LUT_N - 1u);
        int16_t c0 = cos_lut[cidx];
        int16_t s0 = sin_lut[cidx];

        int32_t lev_r[56], lev_i[56];
        for (size_t i = 0; i < n_data_tones; i++) {
            lev_r[i] = nearest_level((double)rx->mrc_re[m][i] * to_units[i], top);
            lev_i[i] = bpsc == 1u ? 0 : nearest_level((double)rx->mrc_im[m][i] * to_units[i], top);
            x2_acc[i] += (int64_t)(lev_r[i] * lev_r[i] + lev_i[i] * lev_i[i]);
        }
        for (uint8_t a = 0; a < n_ants; a++) {
            if (w_q[a] == 0) continue;
            for (size_t i = 0; i < n_data_tones; i++) {
                const int32_t sr = lev_r[i], si = lev_i[i];
                int32_t yr = q15_mul(rx->mrc_fft_re[a][m][i], c0) - q15_mul(rx->mrc_fft_im[a][m][i], s0);
                int32_t yi = q15_mul(rx->mrc_fft_re[a][m][i], s0) + q15_mul(rx->mrc_fft_im[a][m][i], c0);
                if (!skip_sfo) {
                    int32_t tr = q15_mul(yr, sfo_re[i]) - q15_mul(yi, sfo_im[i]);
                    int32_t ti = q15_mul(yr, sfo_im[i]) + q15_mul(yi, sfo_re[i]);
                    yr = tr;
                    yi = ti;
                }
                int64_t syr = (int64_t)sr * yr;
                int64_t syi = (int64_t)si * yi;
                int64_t syr_i = (int64_t)si * yr;
                int64_t syi_r = (int64_t)sr * yi;
                acc_re[a][i] += syr + syi;
                acc_im[a][i] += syi_r - syr_i;
            }
        }
    }

    for (uint8_t a = 0; a < n_ants; a++) {
        if (w_q[a] == 0) continue;
        for (size_t i = 0; i < n_data_tones; i++) {
            int b = data_idx[i];
            /* The estimate from the training symbols counts as 4 data symbols, as in the one-antenna path. */
            const int64_t denom = 4 * k2 + x2_acc[i];
            int64_t nr = ((int64_t)h_re_a[a][b] * 4 * k2 + ((acc_re[a][i] * k_q15 + 16384LL) >> 15)) / denom;
            int64_t ni = ((int64_t)h_im_a[a][b] * 4 * k2 + ((acc_im[a][i] * k_q15 + 16384LL) >> 15)) / denom;
            if (nr > 32767) nr = 32767; else if (nr < -32767) nr = -32767;
            if (ni > 32767) ni = 32767; else if (ni < -32767) ni = -32767;
            h_re_a[a][b] = (int16_t)nr;
            h_im_a[a][b] = (int16_t)ni;
        }
    }

    if (mrc_build_weights(h_re_a, h_im_a, sigma2, n_ants,
                          data_idx, n_data_tones,
                          hs_re, hs_im, w_q, mean_p, rx->mrc_tone_p) != 0) {
        return -1;
    }

    /* Recombine cached per-antenna data-tone FFTs with the refined H and weights (zero FFTs). */
    for (size_t m = 0; m < actual_syms; m++) {
        for (size_t i = 0; i < n_data_tones; i++) {
            int b = data_idx[i];
            int32_t zr = 0, zi = 0;
            for (uint8_t a = 0; a < n_ants; a++) {
                int32_t wq = w_q[a];
                if (wq == 0) continue;
                int32_t yr = rx->mrc_fft_re[a][m][i];
                int32_t yi = rx->mrc_fft_im[a][m][i];
                int32_t hr = hs_re[a][b];
                int32_t hi = hs_im[a][b];
                int32_t pr = yr * hr + yi * hi;
                int32_t pi = yi * hr - yr * hi;
                zr += (int32_t)(((int64_t)pr * wq + 16384) >> 15);
                zi += (int32_t)(((int64_t)pi * wq + 16384) >> 15);
            }
            rx->mrc_re[m][i] = zr;
            rx->mrc_im[m][i] = zi;
        }
    }
    return 0;
}

int ofdm_sync_and_demod_mrc(ofdm_rx_t *rx, const ofdm_mrc_sig_t *sigs,
                            ofdm_pkt_meta_t *meta)
{
    if (!rx || !sigs || !meta || sigs->n_ants < 1u ||
        sigs->n_ants > OFDM_MRC_MAX_ANTS) return -2;
    const uint64_t t_start = ofdm_now_ns();
    memset(meta, 0, sizeof(*meta));

    const uint8_t n_ants = sigs->n_ants;
    size_t n_min = sigs->n[0];
    int16_t *re[OFDM_MRC_MAX_ANTS], *im[OFDM_MRC_MAX_ANTS];
    for (uint8_t a = 0; a < n_ants; a++) {
        re[a] = sigs->re[a];
        im[a] = sigs->im[a];
        if (!re[a] || !im[a] || sigs->n[a] < 560u) return -2;
        if (sigs->n[a] < n_min) n_min = sigs->n[a];
    }
    if (n_min < 560u) return -2;

    size_t t_ltf1 = 0;
    int pre_synced = sigs->pre_synced != 0;
    if (pre_synced) {
        t_ltf1 = sigs->synced_t_ltf1;
        meta->cfo_hz = rx->last_cfo_hz;
    }

    const int16_t *ltf_re = ofdm_tbl_lltf_td_re_s16();
    const int16_t *ltf_im = ofdm_tbl_lltf_td_im_s16();

    if (!pre_synced) {
    /* 1. Coherent Schmidl-Cox STF autocorrelation summed across antennas (shared LO). */
    size_t search_end = n_min > 340u ? 340u : n_min;
    float best_metric = 0.0f;
    size_t stf_pos = 0;
    float cfo_coarse_rad = 0.0f;
    for (size_t i = 16; i + 48u < search_end; i += 4) {
        int64_t rr = 0, ri = 0, pwr = 0;
        for (uint8_t a = 0; a < n_ants; a++) {
            int64_t ar, ai, ap;
            stf_autocorr_at(re[a], im[a], i, &ar, &ai, &ap);
            rr += ar;
            ri += ai;
            pwr += ap;
        }
        if (pwr > 10000) {
            float fr = (float)rr, fi = (float)ri, fp = (float)pwr;
            float norm_m2 = (fr * fr + fi * fi) / (fp * fp);
            if (norm_m2 > 0.28f && norm_m2 > best_metric) {
                best_metric = norm_m2;
                stf_pos = i;
                cfo_coarse_rad = ofdm_atan2f(fi, fr) * (1.0f / 16.0f);
            }
        }
    }
    if (best_metric == 0.0f) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* 2. Joint L-LTF1+L-LTF2 timing with +/-625 kHz STF CFO alias disambiguation. */
    size_t ltf_lo = (stf_pos > 48u) ? (stf_pos - 48u) : 0u;
    size_t ltf_hi = stf_pos + 240u;
    size_t pre_n = n_min > 560u ? 560u : n_min;
    if (ltf_hi + 128u > pre_n) ltf_hi = (pre_n > 128u) ? (pre_n - 128u) : 0u;
    if (ltf_hi <= ltf_lo) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    int64_t psum[OFDM_MRC_MAX_ANTS][561];
    for (uint8_t a = 0; a < n_ants; a++) {
        psum[a][0] = 0;
        for (size_t k = 0; k < pre_n; k++) {
            int64_t xr = re[a][k], xi = im[a][k];
            psum[a][k + 1u] = psum[a][k] + xr * xr + xi * xi;
        }
        for (size_t k = pre_n + 1u; k <= 560u; k++) psum[a][k] = psum[a][pre_n];
    }
    float ltf_e2 = 0.0f;
    for (size_t k = 0; k < 64u; k++) {
        ltf_e2 += (float)ltf_re[k] * (float)ltf_re[k] + (float)ltf_im[k] * (float)ltf_im[k];
    }
    float inv_ltf_e = (ltf_e2 > 1e-6f) ? (1.0f / sqrtf(ltf_e2)) : 0.0f;

    int16_t tmp_re[756], tmp_im[756];
    int16_t best_tmp_re[OFDM_MRC_MAX_ANTS][756];
    int16_t best_tmp_im[OFDM_MRC_MAX_ANTS][756];
    static const int kAliases[3] = { 0, -1, 1 };
    float best_corr = 0.0f;
    float best_cfo_rad = cfo_coarse_rad;
    int32_t best_inc_coarse_q22 = 0;

    for (int ai = 0; ai < 3; ai++) {
        float cfo_try = cfo_coarse_rad + (float)kAliases[ai] * (float)(2.0 * M_PI / 16.0);
        int32_t inc_try_q22 = (int32_t)lrintf(cfo_try * (float)(1 << 22) / (float)(2.0 * M_PI));
        int16_t *tre[OFDM_MRC_MAX_ANTS], *tim[OFDM_MRC_MAX_ANTS];
        for (uint8_t a = 0; a < n_ants; a++) {
            ofdm_nco_derotate_q15(re[a], im[a], tmp_re, tmp_im, pre_n, 0, inc_try_q22);
            memcpy(best_tmp_re[a], tmp_re, pre_n * sizeof(int16_t));
            memcpy(best_tmp_im[a], tmp_im, pre_n * sizeof(int16_t));
            tre[a] = best_tmp_re[a];
            tim[a] = best_tmp_im[a];
        }
        size_t cand_ltf1 = 0;
        float cand_corr = 0.0f;
        if (find_ltf12_mrc(tre, tim, n_ants, psum, ltf_lo, ltf_hi,
                           ltf_re, ltf_im, inv_ltf_e,
                           &cand_ltf1, &cand_corr) == 0 &&
            cand_corr > best_corr) {
            best_corr = cand_corr;
            best_cfo_rad = cfo_try;
            best_inc_coarse_q22 = inc_try_q22;
            t_ltf1 = cand_ltf1;
            for (uint8_t a = 0; a < n_ants; a++) {
                memcpy(best_tmp_re[a], tmp_re, pre_n * sizeof(int16_t));
                memcpy(best_tmp_im[a], tmp_im, pre_n * sizeof(int16_t));
            }
        }
        if (ai == 0 && best_corr >= 0.55f * (float)n_ants) break;
    }

    if (best_corr < 0.35f * (float)n_ants || t_ltf1 + 128u + 80u >= n_min) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* Note: the candidate loop above rotates into tmp; if alias 0 loses to a later alias we
     * must keep that alias's preamble. Recompute the winning alias preamble cleanly. */
    for (uint8_t a = 0; a < n_ants; a++) {
        ofdm_nco_derotate_q15(re[a], im[a], best_tmp_re[a], best_tmp_im[a],
                              pre_n, 0, best_inc_coarse_q22);
    }

    /* 3. Joint fine CFO between L-LTF1 and L-LTF2, then one full-burst derotation. */
    int64_t fr = 0, fi = 0;
    for (uint8_t a = 0; a < n_ants; a++) {
        for (size_t k = 0; k < 64u; k++) {
            int64_t ar = best_tmp_re[a][t_ltf1 + 64u + k], ai = best_tmp_im[a][t_ltf1 + 64u + k];
            int64_t br = best_tmp_re[a][t_ltf1 + k],       bi = best_tmp_im[a][t_ltf1 + k];
            fr += ar * br + ai * bi;
            fi += ai * br - ar * bi;
        }
    }
    float cfo_fine_rad = ofdm_atan2f((float)fi, (float)fr) * (1.0f / 64.0f);
    int32_t inc_fine_q22 = (int32_t)lrintf(cfo_fine_rad * (float)(1 << 22) / (float)(2.0 * M_PI));
    int32_t inc_total_q22 = best_inc_coarse_q22 + inc_fine_q22;
    for (uint8_t a = 0; a < n_ants; a++) {
        ofdm_nco_derotate_q15(re[a], im[a], re[a], im[a], sigs->n[a], 0, inc_total_q22);
    }
    meta->cfo_hz = (int32_t)lrintf((best_cfo_rad + cfo_fine_rad) *
                                   (float)OFDM_SAMPLE_RATE_10M / (float)(2.0 * M_PI));
    } /* !pre_synced */

    /* 4. Per-antenna channel estimation + noise variance from averaged LTF1+LTF2. */
    const size_t cp_off = OFDM_CP_N - 2u;
    const size_t t_ltf_win = (t_ltf1 >= 2u) ? (t_ltf1 - 2u) : t_ltf1;
    const size_t lsig_sym_start = t_ltf1 + 128u;
    int16_t h_re_a[OFDM_MRC_MAX_ANTS][64];
    int16_t h_im_a[OFDM_MRC_MAX_ANTS][64];
    double sigma2[OFDM_MRC_MAX_ANTS];
    int16_t y1r[64], y1i[64], y2r[64], y2i[64];
    for (uint8_t a = 0; a < n_ants; a++) {
        memset(h_re_a[a], 0, sizeof(h_re_a[a]));
        memset(h_im_a[a], 0, sizeof(h_im_a[a]));
        fft_symbol_scaled_buf(re[a] + t_ltf_win, im[a] + t_ltf_win, y1r, y1i);
        fft_symbol_scaled_buf(re[a] + t_ltf_win + 64u, im[a] + t_ltf_win + 64u, y2r, y2i);
        double n_acc = 0.0;
        for (int k = 0; k < 64; k++) {
            int8_t lv = g_ofdm_lltf_freq[k];
            if (!lv) continue;
            int32_t ar = ((int32_t)y1r[k] + (int32_t)y2r[k]) >> 1;
            int32_t ai = ((int32_t)y1i[k] + (int32_t)y2i[k]) >> 1;
            h_re_a[a][k] = (int16_t)(ar * lv);
            h_im_a[a][k] = (int16_t)(ai * lv);
            int32_t dr = ((int32_t)y1r[k] - (int32_t)y2r[k]) * lv;
            int32_t di = ((int32_t)y1i[k] - (int32_t)y2i[k]) * lv;
            n_acc += (double)dr * dr + (double)di * di;
        }
        sigma2[a] = n_acc / (2.0 * 52.0);
        if (!(sigma2[a] > 1e-3)) sigma2[a] = 1e-3;
    }

    int16_t hs_re[OFDM_MRC_MAX_ANTS][64];
    int16_t hs_im[OFDM_MRC_MAX_ANTS][64];
    int32_t w_q[OFDM_MRC_MAX_ANTS];
    double mean_p = 0.0;
    if (mrc_build_weights(h_re_a, h_im_a, sigma2, n_ants,
                          g_ofdm_data_idx_52, 52u,
                          hs_re, hs_im, w_q, &mean_p, rx->mrc_tone_p) != 0) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    /* 5. L-SIG over the MRC-combined symbols. */
    uint8_t lsig_rate = 0;
    uint16_t lsig_len = 0;
    if (decode_lsig_mrc(rx, sigs, hs_re, hs_im, w_q, lsig_sym_start + cp_off,
                        g_ofdm_pilot_pol[0], &lsig_rate, &lsig_len) != 0) {
        rx->stats.lsig_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }
    rx->stats.lsig_ok++;
    note_frame_end(rx, lsig_sym_start, lsig_rate, lsig_len);

    /* 6. HT-MF vs 802.11a detection over the MRC-combined symbols. */
    data_mode_t md = legacy_mode(lsig_rate, lsig_len);
    size_t data_sym_start = lsig_sym_start + OFDM_SYM_N;
    size_t pilot_base = 1u;

    if (rx->cfg.phy_mode != OFDM_PHY_11A10 &&
        lsig_sym_start + OFDM_SYM_N * 4u <= n_min) {
        int hr = check_and_decode_htsig_mrc(rx, sigs, hs_re, hs_im, w_q,
                                            lsig_sym_start + OFDM_SYM_N + cp_off,
                                            lsig_sym_start + OFDM_SYM_N * 2u + cp_off,
                                            rx->cfg.phy_mode == OFDM_PHY_HT10, &md);
        if (hr == 1) {
            rx->stats.htsig_ok++;
            note_ht_end(rx, lsig_sym_start, &md);
            size_t ht_ltf_off = lsig_sym_start + OFDM_SYM_N * 4u + cp_off;
            if (ht_ltf_off + 64u > n_min) {
                rx->stats.sync_fail++;
                rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
                return -1;
            }
            if (md.stbc) return demod_stbc(rx, sigs, n_min, sigma2, ht_ltf_off, &md, meta, t_start);
            /* HT-LTF1 per antenna, phase-aligned to its own L-LTF channel and blended 2:1. */
            int16_t ht_r[64], ht_i[64];
            for (uint8_t a = 0; a < n_ants; a++) {
                fft_symbol_scaled_buf(re[a] + ht_ltf_off, im[a] + ht_ltf_off, ht_r, ht_i);
                int64_t cr = 0, ci = 0;
                for (int k = 0; k < 64; k++) {
                    int8_t hv = g_ofdm_htltf_freq[k];
                    if (!hv || !g_ofdm_lltf_freq[k]) continue;
                    int64_t er = (int64_t)ht_r[k] * hv;
                    int64_t ei = (int64_t)ht_i[k] * hv;
                    int64_t lr = h_re_a[a][k], li = h_im_a[a][k];
                    cr += er * lr + ei * li;
                    ci += ei * lr - er * li;
                }
                float cmag = sqrtf((float)cr * (float)cr + (float)ci * (float)ci);
                int16_t ur = 32767, ui = 0;
                if (cmag > 1e-3f) {
                    ur = (int16_t)lrintf(((float)cr / cmag) * 32767.0f);
                    ui = (int16_t)lrintf(((float)ci / cmag) * 32767.0f);
                }
                const int same = ltf_same_channel(h_re_a[a], h_im_a[a], ht_r, ht_i, ur, ui, sigma2[a]);
                for (int k = 0; k < 64; k++) {
                    int8_t hv = g_ofdm_htltf_freq[k];
                    if (!hv) continue;
                    int32_t er = (int32_t)ht_r[k] * hv;
                    int32_t ei = (int32_t)ht_i[k] * hv;
                    if (same && g_ofdm_lltf_freq[k]) {
                        int32_t lr = (int32_t)q15_mul(h_re_a[a][k], ur) -
                                     (int32_t)q15_mul(h_im_a[a][k], ui);
                        int32_t li = (int32_t)q15_mul(h_re_a[a][k], ui) +
                                     (int32_t)q15_mul(h_im_a[a][k], ur);
                        h_re_a[a][k] = (int16_t)((lr * 2 + er) / 3);
                        h_im_a[a][k] = (int16_t)((li * 2 + ei) / 3);
                    } else {
                        h_re_a[a][k] = (int16_t)er;
                        h_im_a[a][k] = (int16_t)ei;
                    }
                }
            }
            /* Rebuild weights/H_sc from the final 56-tone HT channel. */
            if (mrc_build_weights(h_re_a, h_im_a, sigma2, n_ants,
                                  g_ofdm_data_idx_52, 52u,
                                  hs_re, hs_im, w_q, &mean_p, rx->mrc_tone_p) != 0) {
                rx->stats.sync_fail++;
                rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
                return -1;
            }
            data_sym_start = lsig_sym_start + OFDM_SYM_N * 5u;
            pilot_base = 3u;
        } else if (hr < 0) {
            rx->stats.htsig_fail++;
            rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
            return -1;
        }
    }

    if (!md.is_ht && lsig_rate != OFDM_LSIG_RATE_QPSK_34) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    const size_t n_data_tones = md.n_tones;
    const int8_t *data_idx = md.tones;
    const int is_ht = md.is_ht, qam = md.bpsc >= 4u;
    if (mode_sizes(&md) != 0) {
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -2;
    }
    const size_t n_syms = md.n_syms;
    if (data_sym_start + n_syms * md.sym_n > n_min + OFDM_CP_N) {
        /* Burst is shorter than the decoded L-SIG/HT-SIG length (truncated capture):
         * MRC cannot repair missing samples, so report not-applicable (-2). */
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -2;
    }

    /* 7. Pass 1: MRC-combine every data symbol, store int32 Y*conj(H), track combined pilots. */
    size_t actual_syms = 0;
    int32_t z_re[64], z_im[64];
    window_track_t win = {0, 0.0f};
    for (size_t m = 0; m < n_syms; m++) {
        const size_t off = data_sym_start + m * md.sym_n + window_start(&md) + (size_t)win.shift;
        if (off + 64u > n_min) break;
        mrc_combine_symbol_cache(rx, m, data_idx, n_data_tones,
                                 sigs, hs_re, hs_im, w_q, off, z_re, z_im);

        for (size_t i = 0; i < n_data_tones; i++) {
            int b = data_idx[i];
            rx->mrc_re[m][i] = z_re[b];
            rx->mrc_im[m][i] = z_im[b];
        }
        for (size_t i = n_data_tones; i < 56u; i++) {
            rx->mrc_re[m][i] = 0;
            rx->mrc_im[m][i] = 0;
        }

        int8_t p_pol = g_ofdm_pilot_pol[(pilot_base + m) % 127u];
        int8_t ep[4];
        if (is_ht) {
            for (int i = 0; i < 4; i++) ep[i] = (int8_t)(p_pol * g_ofdm_ht_psi[m & 3u][i]);
        } else {
            ep[0] = p_pol; ep[1] = p_pol; ep[2] = p_pol; ep[3] = (int8_t)(-p_pol);
        }
        int64_t pr[4], pi[4];
        for (int i = 0; i < 4; i++) {
            int b = g_ofdm_pilot_idx[i];
            pr[i] = z_re[b];
            pi[i] = z_im[b];
        }
        float th0 = 0.0f, th1 = 0.0f, kb = 0.0f;
        track_pilots_f(pr, pi, ep, &th0, &th1, &kb);
        rx->pil_th0[m] = th0;
        rx->pil_k[m] = kb;
        rx->pil_th1[m] = window_follow(rx, &win, m, th1);
        actual_syms++;
    }

    if (actual_syms == 0) {
        rx->stats.sync_fail++;
        rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;
        return -1;
    }

    float th1_a, th1_b, mid_m;
    fit_slope(rx, actual_syms, &th1_a, &th1_b, &mid_m);
    smooth_phase(rx, actual_syms, qam, th1_a, th1_b, mid_m);

    int8_t k_arr[56];
    for (size_t i = 0; i < n_data_tones; i++) {
        int b = data_idx[i];
        k_arr[i] = (int8_t)(b <= 31 ? b : b - 64);
    }
    for (size_t i = n_data_tones; i < 56u; i++) k_arr[i] = 0;

    /* Post-combining SNR estimate (mean |H|^2 / sigma^2 summed over antennas) from the
     * L-LTF noise residuals. Used to skip the expensive H_dd Viterbi attempt on clean
     * high-SNR bursts; low-SNR/multipath frames always get attempt 2. */
    double snr_acc = 0.0;
    for (size_t i = 0; i < n_data_tones; i++) {
        int b = data_idx[i];
        for (uint8_t a = 0; a < n_ants; a++) {
            double hr = h_re_a[a][b], hi = h_im_a[a][b];
            snr_acc += (hr * hr + hi * hi) / sigma2[a];
        }
    }
    double snr_lin_est = snr_acc / (double)n_data_tones;
    meta->snr_db_x10 = (int32_t)lrint(100.0 * log10(snr_lin_est + 1e-9));
    /* Measured separation: synthetic 9-12 dB links estimate 13-16 dB; real clean captures
     * estimate 22.7-32.7 dB. 19 dB (more for 64-QAM) keeps H_dd for weak/fading links and drops it on clean RF. */
    const int allow_hdd = meta->snr_db_x10 < ofdm_clean_snr_x10(is_ht ? md.mcs_or_rate : OFDM_MCS_NONE);

    /* 8. Attempt 1: common CPE/SFO derotation of int32 MRC symbols + 4-bit soft LLR. */
    const int skip_sfo = (fabsf(th1_a) < 0.0005f && fabsf(th1_b * (float)actual_syms) < 0.0005f);
    if (qam && actual_syms >= 8u) {
        if (rx->last_pa_compressed) {
            /* Per-tone calibration on PA-compressed 16-QAM bursts. */
            double p_sum = 0.0;
            const double debias = 1.05;
            for (size_t i = 0; i < n_data_tones; i++) {
                double z2 = 0.0;
                for (size_t m = 0; m < actual_syms; m++) {
                    double zr = (double)rx->mrc_re[m][i];
                    double zi = (double)rx->mrc_im[m][i];
                    z2 += zr * zr + zi * zi;
                }
                double drms = sqrt(z2 / (double)actual_syms) / debias;
                if (drms > 1.0) {
                    rx->mrc_tone_p[i] = drms;
                }
                p_sum += rx->mrc_tone_p[i];
            }
            double p_eff = p_sum / (double)n_data_tones;
            if (p_eff > 1.0) mean_p = p_eff;
        } else {
            /* Linear OFDM: single burst-wide SNR-debiased scalar gain ratio. */
            double sum_z2 = 0.0, sum_p2 = 0.0;
            for (size_t i = 0; i < n_data_tones; i++) {
                sum_p2 += rx->mrc_tone_p[i] * rx->mrc_tone_p[i];
                for (size_t m = 0; m < actual_syms; m++) {
                    double zr = (double)rx->mrc_re[m][i];
                    double zi = (double)rx->mrc_im[m][i];
                    sum_z2 += zr * zr + zi * zi;
                }
            }
            if (sum_p2 > 1.0 && sum_z2 > 1.0) {
                double inv_snr = 0.0;
                if (rx->last_snr_db_x10 > 0) {
                    inv_snr = pow(10.0, -((double)rx->last_snr_db_x10 * 0.1) * 0.1);
                    if (inv_snr > 0.5) inv_snr = 0.5;
                }
                double g_global = sqrt((sum_z2 / ((double)actual_syms * (1.0 + inv_snr))) / sum_p2);
                if (g_global < 0.65) g_global = 0.65;
                if (g_global > 1.50) g_global = 1.50;
                if (fabs(g_global - 1.0) > 0.01) {
                    double p_sum = 0.0;
                    for (size_t i = 0; i < n_data_tones; i++) {
                        rx->mrc_tone_p[i] *= g_global;
                        p_sum += rx->mrc_tone_p[i];
                    }
                    double p_eff = p_sum / (double)n_data_tones;
                    if (p_eff > 1.0) mean_p = p_eff;
                }
            }
        }
    }
    size_t llr_pos = mrc_llr_pass(rx, actual_syms, &md, k_arr, th1_a, th1_b, mid_m, skip_sfo, mean_p, snr_lin_est, 1);
    rx->stats.ns_fft_eq += ofdm_now_ns() - t_start;

    uint8_t seed = 0;
    int result = decode_payload(rx, llr_pos, &md, &seed);

    /* 9. Attempt 2 (retry-only): per-antenna decision-directed H_dd from combined decisions. */
    if (result != PAYLOAD_GOOD && allow_hdd && actual_syms >= 8u) {
        if (rx->retry_budget_disabled || rx->hdd_budget_disabled) {
            rx->stats.hdd_skipped++;
        } else {
            rx->stats.hdd_retries++;
            uint64_t t_eq2 = ofdm_now_ns();
            double mean_p2 = 0.0;
            const int hrc = mrc_hdd_refine(rx, sigs, h_re_a, h_im_a, sigma2, n_ants,
                                           hs_re, hs_im, w_q, &mean_p2,
                                           actual_syms, n_data_tones, data_idx, k_arr,
                                           th1_a, th1_b, mid_m, skip_sfo, md.bpsc);
            if (hrc == 0) {
                llr_pos = mrc_llr_pass(rx, actual_syms, &md, k_arr, th1_a, th1_b, mid_m, skip_sfo, mean_p2, snr_lin_est, 0);
            }
            rx->stats.ns_fft_eq += ofdm_now_ns() - t_eq2;
            if (hrc == 0) result = decode_payload_again(rx, llr_pos, &md, result, &seed);
        }
    }
    return finish_frame(rx, &md, result, seed, meta);
}
