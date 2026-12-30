// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * oipc_onboard_neon_test.c — functions of the onboard decoder that have a NEON and a portable form, each against a plain
 * model written here. Built for the host it checks the portable form, built for AArch64 with dot product the other.
 */
#include "ofdm_squelch.c"

#include "ofdm_fft_eq.c"

#include <stdio.h>

static uint32_t g_seed = 1;

static uint32_t rnd(uint32_t n)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return (uint32_t)(((uint64_t)g_seed * n) >> 32);
}

static int fail(const char *what, long at)
{
    printf("ERROR: %s, case %ld\n", what, at);
    return 1;
}

/* Blocks of every length, any sample values, one antenna alone or among four: the strongest counts, or the one asked for. */
static int test_idle_power(void)
{
    for (long t = 0; t < 20000; t++) {
        int8_t x[4 * 128];
        const size_t n = 1u + rnd(64), ants = rnd(2) ? 4u : 1u;
        const int only = ants == 4u ? (int)rnd(5) - 1 : 0;
        for (size_t a = 0; a < ants; a++) {
            const uint32_t range = 1u + rnd(256);
            const int offset = (int)rnd(257u - range) - 128;
            for (size_t i = 0; i < n; i++) {
                x[2u * (i * ants + a)] = (int8_t)((int)rnd(range) + offset);
                x[2u * (i * ants + a) + 1u] = (int8_t)((int)rnd(range) + offset);
            }
        }
        int64_t want = 0;
        uint32_t want_peak = 0, peak = 0;
        for (size_t k = 0; k < ants; k++) {
            int64_t si = 0, sq = 0, e = 0;
            if (only >= 0 && k != (size_t)only) continue;
            for (size_t i = 0; i < n; i++) {
                const int a = x[2u * (i * ants + k)], b = x[2u * (i * ants + k) + 1u];
                si += a;
                sq += b;
                e += a * a + b * b;
                if ((uint32_t)abs(a) > want_peak) want_peak = (uint32_t)abs(a);
                if ((uint32_t)abs(b) > want_peak) want_peak = (uint32_t)abs(b);
            }
            const int64_t ac = 256 * e / (int64_t)n - 256 * (si * si + sq * sq) / (int64_t)(n * n);
            if (ac > want) want = ac;
        }
        const uint32_t got = coarse_idle_power(x, n, ants == 4u ? FIQ1_FMT_IQ8X4 : FIQ1_FMT_IQ8, only, &peak);
        if (got != (uint32_t)want || peak != want_peak) return fail("idle power", t);
    }
    return 0;
}

static int8_t g_stream[2u * 4096u];
static size_t g_from;  /* first sample that belongs to the burst, less the samples kept before it */
static int g_bursts, g_same;

static void on_burst(const int8_t *i, const int8_t *q, size_t n, uint8_t ant, void *user)
{
    (void)ant; (void)user;
    g_bursts++;
    g_same = n > 160u;
    for (size_t k = 0; k < n && g_same; k++) g_same = i[k] == g_stream[2u * (g_from + k)] && q[k] == g_stream[2u * (g_from + k) + 1u];
}

/* A burst that begins with a call: the samples kept from before it are those of the call before. */
static int test_burst_across_calls(void)
{
    for (size_t at = 0; at <= 192u; at += 64u) {
        const size_t start = 1024u + at;
        for (size_t i = 0; i < 4096u; i++) {
            const int in = i >= start && i < start + 1600u, level = in ? 40 : 2;
            g_stream[2u * i] = (int8_t)((int)rnd(2u * (uint32_t)level + 1u) - level);
            g_stream[2u * i + 1u] = (int8_t)((int)rnd(2u * (uint32_t)level + 1u) - level);
        }
        const ofdm_cfg_t cfg = {.ant_sel = OFDM_ANT_BEST};
        ofdm_rx_t *rx = ofdm_rx_create(&cfg);
        if (!rx) return fail("no memory", 0);
        g_bursts = g_same = 0;
        g_from = start - OFDM_PREROLL_RAW;
        ofdm_squelch_feed_cb(rx, g_stream, 1024u, FIQ1_FMT_IQ8, on_burst, NULL);
        ofdm_squelch_feed_cb(rx, g_stream + 2048u, 3072u, FIQ1_FMT_IQ8, on_burst, NULL);
        ofdm_rx_destroy(rx);
        if (g_bursts != 1 || !g_same) return fail("samples before a burst", (long)at);
    }
    return 0;
}

/* 64-QAM soft bits of eight tones; w and the boundary in eighths. The best metric of each half of the points decides. */
static int test_llr64(void)
{
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
    const int neon = 1;
#else
    const int neon = 0;
#endif
    static const int gray[8] = {0, 1, 3, 2, 6, 7, 5, 4}; /* bits of the points -7, -5 ... 7, first bit highest */
    for (long t = 0; t < 20000; t++) {
        int16_t w[8], bnd[8];
        int8_t got[3][8];
        for (int i = 0; i < 8; i++) {
            bnd[i] = (int16_t)(2u * rnd(200));
            w[i] = (int16_t)((int)rnd(8001) - 4000);
        }
        for (int i = 0; i < 8; i++) {
            int8_t one[3];
            llr64(w[i] * 0.125, bnd[i] * 0.125, one);
            for (int b = 0; b < 3; b++) got[b][i] = one[b];
        }
        for (int pass = 0; pass <= neon; pass++) {
#if defined(__ARM_FEATURE_QRDMX) && defined(__ARM_NEON)
            if (pass) {
                int8x8_t v[3];
                llr64_vec8(vld1q_s16(w), vld1q_s16(bnd), v);
                for (int b = 0; b < 3; b++) vst1_s8(got[b], v[b]);
            }
#endif
            for (int i = 0; i < 8; i++) {
                for (int b = 0; b < 3; b++) {
                    /* A point p costs (w - p u)^2, u half a boundary; the difference of the best two over 4 u */
                    const double u = bnd[i] * 0.0625, y = w[i] * 0.125;
                    double best[2] = {1e30, 1e30};
                    for (int p = 0; p < 8; p++) {
                        const double lev = 2 * p - 7, cost = (lev * lev * u - 2.0 * y * lev) * 0.25;
                        double *slot = &best[(gray[p] >> (2 - b)) & 1];
                        if (cost < *slot) *slot = cost;
                    }
                    const double want = fmin(7.0, fmax(-7.0, floor(best[0] - best[1] + 0.5)));
                    if (got[b][i] != (int8_t)want) return fail(pass ? "64-QAM soft bits, NEON" : "64-QAM soft bits", t);
                }
            }
        }
    }
    printf("64-QAM soft bits: portable%s\n", neon ? " and NEON" : "");
    return 0;
}

/* What is wrong with the channel estimate at the pilots looks like a slope in every symbol; the clocks make one that grows. */
static int test_slope(void)
{
    static ofdm_rx_t rx;
    for (long t = 0; t < 200; t++) {
        const size_t n = 1u + rnd(400);
        const float grow = ((float)rnd(2001) - 1000.0f) * 1e-3f * 40e-6f * 80.0f * OFDM_SHIFT_RAD, wrong = ((float)rnd(2001) - 1000.0f) * 2e-5f;
        for (size_t m = 0; m < n; m++) rx.pil_th1[m] = wrong + grow * (float)(m + 1u);
        float a, b, mid;
        fit_slope(&rx, n, &a, &b, &mid);
        const float first = a - b * mid, last = a + b * ((float)(n - 1u) - mid);
        if (fabsf(first - grow) > 0.0012f || (n >= 100u && fabsf(last - grow * (float)n) > 0.003f)) return fail("slope", t);
    }
    return 0;
}

/* The largest samples the resampler gives: all of one sign, a square wave, and random. */
static int test_autocorr(void)
{
    for (long t = 0; t < 2000; t++) {
        int16_t re[64], im[64];
        const uint32_t range = t % 4 == 3 ? 1u + rnd(9336) : 9336u;
        int64_t want[3] = {0, 0, 0}, earlier = 0, got[3];
        for (int k = 0; k < 64; k++) {
            const int sign_re = t % 4 == 0 ? 1 : t % 4 == 1 ? ((k >> 3) & 1 ? -1 : 1) : (rnd(2) ? 1 : -1), sign_im = rnd(2) ? 1 : -1;
            re[k] = (int16_t)(sign_re * (int)(t % 4 == 3 ? rnd(range) : range - 1u));
            im[k] = (int16_t)(sign_im * (int)(t % 4 == 3 ? rnd(range) : range - 1u));
        }
        for (int k = 16; k < 64; k++) {
            want[0] += (int64_t)re[k] * re[k - 16] + (int64_t)im[k] * im[k - 16];
            want[1] += (int64_t)im[k] * re[k - 16] - (int64_t)re[k] * im[k - 16];
            want[2] += (int64_t)re[k] * re[k] + (int64_t)im[k] * im[k];
            earlier += (int64_t)re[k - 16] * re[k - 16] + (int64_t)im[k - 16] * im[k - 16];
        }
        if (earlier > want[2]) want[2] = earlier;
        stf_autocorr_at(re, im, 16, &got[0], &got[1], &got[2]);
        if (memcmp(want, got, sizeof(want))) return fail("correlation of the short training symbols", t);
    }
    return 0;
}

int main(void)
{
    if (test_autocorr() || test_idle_power() || test_burst_across_calls() || test_llr64() || test_slope()) return 1;
    printf("OK: forms agree\n");
    return 0;
}
