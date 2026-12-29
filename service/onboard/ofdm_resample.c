/*
 * ofdm_resample.c — Stage B: Packet-Gated Int8 SDOT Polyphase Resampler (15.36 -> 10.00 MS/s).
 *
 * Ratio: 10.00 / 15.36 = 125 / 192.
 * 125 phases x 8-tap windowed-sinc LPF (fc = 5.40 / 15.36, Blackman window),
 * packed 2 outputs per 16-byte register (4 outputs/iter) using vdotq_s32 (SDOT) + vpaddq_s32.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "ofdm_internal.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int8_t s_poly125[OFDM_POLY_PHASES][OFDM_POLY_STRIDE] __attribute__((aligned(16)));
static pthread_once_t s_poly_once = PTHREAD_ONCE_INIT;

static void build_poly125(void)
{
    const double fc = 5.40 / 15.36; /* normalized to input sample rate; keeps +/-28 HT edges flat */
    const double half = (double)(OFDM_POLY_TAPS - 1) * 0.5;
    for (unsigned p = 0; p < OFDM_POLY_PHASES; p++) {
        double frac = (double)p / (double)OFDM_POLY_PHASES;
        double w[OFDM_POLY_TAPS];
        double sum = 0.0;
        for (unsigned k = 0; k < OFDM_POLY_TAPS; k++) {
            /* Distance from output instant (frac) to input sample k (0..11) */
            double x = (double)k - half - frac;
            double sinc;
            if (fabs(x) < 1e-9) {
                sinc = 2.0 * fc;
            } else {
                double px = 2.0 * M_PI * fc * x;
                sinc = sin(px) / (M_PI * x);
            }
            /* Blackman window centered at half + frac */
            double u = ((double)k - frac) / (double)(OFDM_POLY_TAPS - 1);
            if (u < 0.0) u = 0.0;
            if (u > 1.0) u = 1.0;
            double win = 0.42 - 0.5 * cos(2.0 * M_PI * u) + 0.08 * cos(4.0 * M_PI * u);
            w[k] = sinc * win;
            sum += w[k];
        }
        memset(s_poly125[p], 0, OFDM_POLY_STRIDE);
        int isum = 0;
        int best_k = (int)(OFDM_POLY_TAPS / 2);
        int best_abs = -1;
        for (unsigned k = 0; k < OFDM_POLY_TAPS; k++) {
            double norm = (sum != 0.0) ? (w[k] / sum) * 127.0 : 0.0;
            int iv = (int)lrint(norm);
            if (iv > 127) iv = 127;
            if (iv < -127) iv = -127;
            s_poly125[p][k] = (int8_t)iv;
            isum += iv;
            if (iv < 0 ? -iv > best_abs : iv > best_abs) {
                best_abs = iv < 0 ? -iv : iv;
                best_k = (int)k;
            }
        }
        /* Absorb rounding error into center tap to keep exact unity DC gain */
        int adj = (int)s_poly125[p][best_k] + (127 - isum);
        if (adj > 127) adj = 127;
        if (adj < -127) adj = -127;
        s_poly125[p][best_k] = (int8_t)adj;
    }
}

void ofdm_resample_init(void)
{
    pthread_once(&s_poly_once, build_poly125);
}

static inline int16_t clamp_q15(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return (int16_t)v;
}

/* Converts raw int8 [-128..127] at 15.36 MS/s -> Q15 int16 at 10 MS/s.
 * The 8-tap Blackman windowed-sinc LPF has DC gain 127; using (dot_sum >> 1)
 * keeps peak ~11k (4x Q15 headroom for loud real-RF bursts and subsequent rotation),
 * while fft_symbol_scaled() automatically shifts quiet signals up via (1 << sh). */
size_t ofdm_resample_1536_to_1000(const int8_t *i_raw, const int8_t *q_raw, size_t n_raw,
                                  int16_t *out_re, int16_t *out_im, size_t max_out)
{
    if (!i_raw || !q_raw || !out_re || !out_im || n_raw < OFDM_POLY_TAPS + 2u || max_out == 0) {
        return 0;
    }
    const size_t limit = n_raw - OFDM_POLY_STRIDE;
    if (n_raw <= OFDM_POLY_STRIDE) return 0;

    size_t out_n = 0;
    size_t idx = 0;
    uint32_t phase = 0; /* numerator of frac = phase / 125; step = 192 / 125 = 1 + 67/125 */

#if defined(__ARM_FEATURE_DOTPROD) && defined(__ARM_NEON)
    const int32x4_t zero = vdupq_n_s32(0);
    while (out_n + 4u <= max_out) {
        size_t i0 = idx;     uint32_t p0 = phase;
        uint32_t p1 = p0 + 67u; size_t i1 = i0 + 1u;
        if (p1 >= OFDM_POLY_PHASES) { p1 -= OFDM_POLY_PHASES; i1 += 1u; }
        uint32_t p2 = p1 + 67u; size_t i2 = i1 + 1u;
        if (p2 >= OFDM_POLY_PHASES) { p2 -= OFDM_POLY_PHASES; i2 += 1u; }
        uint32_t p3 = p2 + 67u; size_t i3 = i2 + 1u;
        if (p3 >= OFDM_POLY_PHASES) { p3 -= OFDM_POLY_PHASES; i3 += 1u; }
        if (i3 > limit) break;

        uint32_t p4 = p3 + 67u; size_t i4 = i3 + 1u;
        if (p4 >= OFDM_POLY_PHASES) { p4 -= OFDM_POLY_PHASES; i4 += 1u; }

        int8x16_t h01 = vcombine_s8(vld1_s8(s_poly125[p0]), vld1_s8(s_poly125[p1]));
        int8x16_t h23 = vcombine_s8(vld1_s8(s_poly125[p2]), vld1_s8(s_poly125[p3]));
        int8x16_t vi01 = vcombine_s8(vld1_s8(i_raw + i0), vld1_s8(i_raw + i1));
        int8x16_t vi23 = vcombine_s8(vld1_s8(i_raw + i2), vld1_s8(i_raw + i3));
        int8x16_t vq01 = vcombine_s8(vld1_s8(q_raw + i0), vld1_s8(q_raw + i1));
        int8x16_t vq23 = vcombine_s8(vld1_s8(q_raw + i2), vld1_s8(q_raw + i3));

        int32x4_t ai01 = vdotq_s32(zero, vi01, h01);
        int32x4_t ai23 = vdotq_s32(zero, vi23, h23);
        int32x4_t aq01 = vdotq_s32(zero, vq01, h01);
        int32x4_t aq23 = vdotq_s32(zero, vq23, h23);

        int32x4_t si4 = vshrq_n_s32(vpaddq_s32(ai01, ai23), 1);
        int32x4_t sq4 = vshrq_n_s32(vpaddq_s32(aq01, aq23), 1);

        vst1_s16(out_re + out_n, vqmovn_s32(si4));
        vst1_s16(out_im + out_n, vqmovn_s32(sq4));

        out_n += 4u;
        idx = i4;
        phase = p4;
    }
#endif

    while (idx <= limit && out_n < max_out) {
        const int8_t *h = s_poly125[phase];
        int32_t si = 0, sq = 0;
        for (unsigned k = 0; k < OFDM_POLY_TAPS; k++) {
            int32_t hk = (int32_t)h[k];
            si += (int32_t)i_raw[idx + k] * hk;
            sq += (int32_t)q_raw[idx + k] * hk;
        }
        /* Gain factor ~63.5 (sum=127, >>1) keeps 4x headroom in Q15 even for full-scale bursts. */
        out_re[out_n] = clamp_q15(si >> 1);
        out_im[out_n] = clamp_q15(sq >> 1);
        out_n++;

        phase += 67u;
        idx += 1u;
        if (phase >= OFDM_POLY_PHASES) {
            phase -= OFDM_POLY_PHASES;
            idx += 1u;
        }
    }
    return out_n;
}
