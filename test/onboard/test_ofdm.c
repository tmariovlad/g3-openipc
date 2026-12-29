/*
 * test_ofdm.c — Host ASan/UBSan unit tests for Stages A–E of Falcon's 10 MHz OFDM receiver.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "fiq1.h"
#include "ofdm_internal.h"
#include "ofdm_types.h"
#include <assert.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static uint8_t parity7(uint8_t x)
{
    x ^= (uint8_t)(x >> 4);
    x ^= (uint8_t)(x >> 2);
    x ^= (uint8_t)(x >> 1);
    return (uint8_t)(x & 1u);
}

static void test_fiq1_header(void)
{
    fiq1_hdr_t h;
    fiq1_hdr_init(&h, FIQ1_RATE_SPARROW2, 5745u, 4u, FIQ1_FMT_IQ8X4, 0x0Fu, 20);
    assert(sizeof(h) == 64u);
    assert(fiq1_hdr_validate(&h) == 0);
    assert(fiq1_bytes_per_sample(FIQ1_FMT_IQ8X4) == 8u);
    assert(fiq1_bytes_per_sample(FIQ1_FMT_IQ8) == 2u);
    h.magic ^= 1u;
    assert(fiq1_hdr_validate(&h) != 0);
    fiq1_hdr_init(&h, FIQ1_RATE_SPARROW2, 5745u, 4u, 99u, 0x0Fu, 20);
    assert(fiq1_hdr_validate(&h) != 0);
    printf("[PASS] fiq1 header validation & size\n");
}

static void test_fft64_q15(void)
{
    ofdm_tables_init();
    int16_t re[64], im[64];
    /* Complex tone at bin k = +5 */
    for (int n = 0; n < 64; n++) {
        double a = 2.0 * M_PI * 5.0 * (double)n / 64.0;
        re[n] = (int16_t)lrint(cos(a) * 16000.0);
        im[n] = (int16_t)lrint(sin(a) * 16000.0);
    }
    ofdm_fft64_q15(re, im);
    int peak_k = 0;
    int32_t peak_p = 0;
    int32_t leak_p = 0;
    for (int k = 0; k < 64; k++) {
        int32_t p = (int32_t)re[k] * re[k] + (int32_t)im[k] * im[k];
        if (p > peak_p) { peak_p = p; peak_k = k; }
        if (k != 5) leak_p += p;
    }
    assert(peak_k == 5);
    assert(peak_p > 100 * (leak_p + 1));
    printf("[PASS] fft64 Q15 radix-4 tone isolation (bin 5, leak=%d vs peak=%d)\n", leak_p, peak_p);
}

static void test_resample_1536_to_1000(void)
{
    ofdm_resample_init();
    const size_t n_in = 1536;
    int8_t i_in[1536 + 32], q_in[1536 + 32];
    memset(i_in, 0, sizeof(i_in));
    memset(q_in, 0, sizeof(q_in));
    /* DC test -> unity gain */
    for (size_t n = 0; n < n_in; n++) { i_in[n] = 50; q_in[n] = -30; }
    int16_t out_re[1200], out_im[1200];
    size_t n_out = ofdm_resample_1536_to_1000(i_in, q_in, n_in, out_re, out_im, 1200);
    assert(n_out > 970 && n_out < 1010);
    assert(abs(out_re[500] - 50 * 63) < 150);
    assert(abs(out_im[500] - (-30 * 63)) < 150);
    printf("[PASS] polyphase resampler 15.36->10.00 MS/s ratio (%zu -> %zu) & DC gain\n", n_in, n_out);
}

static void test_viterbi_r12_r34_and_descramble(void)
{
    /* Encode 96 info bits (incl. 16 zero SERVICE + payload + 6 zero tail) */
    uint8_t msg[12] = {0x11, 0x22, 0x33, 0x44, 0xAA, 0x55, 0x0F, 0xF0, 0xDE, 0xAD, 0xBE, 0xEF};
    uint8_t info[16 + 96 + 6];
    memset(info, 0, sizeof(info));
    for (int i = 0; i < 12; i++) {
        for (int b = 0; b < 8; b++) info[16 + i * 8 + b] = (uint8_t)((msg[i] >> b) & 1u);
    }
    /* Scramble with seed 0x5D */
    uint8_t reg = 0x5Du;
    uint8_t scr[16 + 96 + 6];
    for (size_t i = 0; i < sizeof(info); i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        scr[i] = (uint8_t)(info[i] ^ fb);
    }
    for (size_t i = 16 + 96; i < sizeof(info); i++) scr[i] = 0; /* zero tail */

    /* BCC encode K=7 (0x6D, 0x4F) */
    uint8_t enc_reg = 0;
    int8_t llr_r12[sizeof(info) * 2];
    for (size_t i = 0; i < sizeof(info); i++) {
        enc_reg = (uint8_t)(((enc_reg << 1) | scr[i]) & 0x7Fu);
        uint8_t g0 = parity7((uint8_t)(enc_reg & 0x6Du));
        uint8_t g1 = parity7((uint8_t)(enc_reg & 0x4Fu));
        llr_r12[i * 2]     = g0 ? 6 : -6;
        llr_r12[i * 2 + 1] = g1 ? 6 : -6;
    }

    uint64_t dec[sizeof(info)];
    uint8_t out_bits[sizeof(info)];
    ofdm_viterbi_decode_r12(llr_r12, sizeof(info), dec, out_bits, 1);
    assert(memcmp(out_bits, scr, sizeof(info)) == 0);

    /* Puncture to R=3/4 (4 per 6), flip 2 weak LLRs to verify soft error correction */
    int8_t punc[sizeof(info) * 2];
    size_t pi = 0;
    for (size_t i = 0; i + 6 <= sizeof(info) * 2; i += 6) {
        punc[pi++] = llr_r12[i + 0];
        punc[pi++] = llr_r12[i + 1];
        punc[pi++] = llr_r12[i + 2];
        punc[pi++] = llr_r12[i + 5];
    }
    punc[10] = (int8_t)(-punc[10] / 3); /* weak error */
    punc[33] = (int8_t)(-punc[33] / 3);

    int8_t depunc[sizeof(info) * 2 + 16];
    uint8_t out_r34[sizeof(info)];
    ofdm_viterbi_decode_r34(punc, pi, sizeof(info), depunc, dec, out_r34);
    assert(memcmp(out_r34, scr, sizeof(info)) == 0);

    uint8_t packed[12];
    uint8_t seed = 0;
    assert(ofdm_descramble_and_pack(out_r34, 12u, packed, &seed) == 0);
    assert(seed == 0x5Du);
    assert(memcmp(packed, msg, 12u) == 0);
    printf("[PASS] Viterbi R=1/2, R=3/4 soft error correction & LFSR descrambler (seed=0x%02x)\n", seed);
}

/* bit by bit, as the standard describes it */
static uint32_t slow_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n * 8u; i++) {
        const uint32_t bit = (c ^ (uint32_t)(p[i >> 3] >> (i & 7u))) & 1u;
        c = (c >> 1) ^ (bit ? 0xedb88320u : 0u);
    }
    return ~c;
}

static void test_fast_paths_match_the_standard(void)
{
    static uint8_t bits[16 + OFDM_MAX_PSDU_BYTES * 8u], want[OFDM_MAX_PSDU_BYTES], got[OFDM_MAX_PSDU_BYTES + 8u];
    srand(7);
    for (int seed = 0; seed < 128; seed++) {
        const size_t n = seed == 1 ? OFDM_MAX_PSDU_BYTES : 14u + (size_t)(rand() % 2000);
        uint8_t reg = (uint8_t)seed, first = 0;
        for (size_t i = 0; i < n; i++) want[i] = (uint8_t)rand();
        const uint32_t c = slow_crc32(want, n - 4u);
        for (int i = 0; i < 4; i++) want[n - 4u + (size_t)i] = (uint8_t)(c >> (8 * i));
        for (size_t i = 0; i < 16u + n * 8u; i++) {
            const uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
            reg = (uint8_t)(((reg << 1) | fb) & 0x7fu);
            bits[i] = (uint8_t)((i < 16u ? 0u : (want[(i - 16u) >> 3] >> (i & 7u)) & 1u) ^ fb);
        }
        memset(got, 0xa5, sizeof got);
        const int rc = ofdm_descramble_and_pack(bits, n, got, &first);
        assert(rc == (seed ? 0 : -1));
        if (!seed) continue;
        assert(first == seed && memcmp(got, want, n) == 0 && got[n] == 0xa5);
        assert(ofdm_check_fcs32(got, n) == 1);
        got[(size_t)rand() % n] ^= (uint8_t)(1u << (rand() % 8));
        assert(ofdm_check_fcs32(got, n) == 0);
        bits[9] ^= 1u; /* one wrong SERVICE bit is let through, two are not */
        assert(ofdm_descramble_and_pack(bits, n, got, NULL) == 0);
        bits[12] ^= 1u;
        assert(ofdm_descramble_and_pack(bits, n, got, NULL) == -1);
    }
    for (int i = 0; i < 100000; i++) {
        const float a = (float)i * (float)(2.0 * M_PI / 100000.0) - (float)M_PI, r = (float)(1 + i % 5000);
        const float y = r * sinf(a), x = r * cosf(a);
        assert(fabsf(ofdm_atan2f(y, x) - atan2f(y, x)) < 1e-6f);
    }
    assert(ofdm_atan2f(0.0f, 0.0f) == 0.0f);
    printf("[PASS] descrambler, FCS and arctangent agree with the plain versions\n");
}

static void test_deint_208_permutation(void)
{
    ofdm_tables_init();
    const uint8_t *d = ofdm_tbl_deint_208();
    unsigned seen[208] = {0};
    for (int k = 0; k < 208; k++) {
        assert(d[k] < 208);
        assert(seen[d[k]] == 0);
        seen[d[k]] = 1;
    }
    assert(d[0] == 0 && d[1] == 17 && d[13] == 1);
    printf("[PASS] 16-QAM deinterleaver 208-bit permutation (N_col=13, N_row=16, s=2)\n");
}

static void test_ieee80211_fcs32(void)
{
    uint8_t psdu[24 + 64];
    memset(psdu, 0, sizeof(psdu));
    psdu[0] = 0x08;
    psdu[1] = 0x00;
    psdu[2] = 0x40; /* arbitrary SA */
    psdu[10] = 0x02;
    for (size_t i = 24; i < sizeof(psdu) - 4u; i++) psdu[i] = (uint8_t)(i * 3u);
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < sizeof(psdu) - 4u; i++) {
        crc ^= psdu[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    crc = ~crc;
    psdu[sizeof(psdu) - 4u] = (uint8_t)(crc);
    psdu[sizeof(psdu) - 3u] = (uint8_t)(crc >> 8);
    psdu[sizeof(psdu) - 2u] = (uint8_t)(crc >> 16);
    psdu[sizeof(psdu) - 1u] = (uint8_t)(crc >> 24);
    assert(ofdm_check_fcs32(psdu, sizeof(psdu)) == 1);
    psdu[30] ^= 1u;
    assert(ofdm_check_fcs32(psdu, sizeof(psdu)) == 0);
    printf("[PASS] IEEE 802.11 CRC-32 FCS check\n");
}

static void test_squelch_dead_air(void)
{
    ofdm_rx_t *rx = ofdm_rx_create(NULL);
    assert(rx != NULL);
    /* 100k samples of quiet noise should trigger 0 bursts */
    int8_t *noise = (int8_t *)calloc(16384u * 8u, 1);
    assert(noise != NULL);
    for (size_t i = 0; i < 16384u * 8u; i++) noise[i] = (int8_t)((i % 5u) - 2);
    for (int k = 0; k < 6; k++) ofdm_rx_feed(rx, noise, 16384u, FIQ1_FMT_IQ8X4);
    ofdm_rx_flush(rx);
    assert(ofdm_rx_stats(rx)->bursts_detected == 0);
    free(noise);
    ofdm_rx_destroy(rx);
    printf("[PASS] Stage A squelch sleeps through dead air (0 false triggers)\n");
}

static void on_lock_burst(const int8_t *i_raw, const int8_t *q_raw,
                          size_t n_raw, uint8_t ant_used, void *user)
{
    (void)i_raw; (void)q_raw; (void)n_raw;
    *(int *)user = (int)ant_used;
}

static void test_squelch_antenna_lock(void)
{
    ofdm_rx_t *rx = ofdm_rx_create(NULL);
    assert(rx != NULL);
    /* Leading dead air initializes noise floor, then ant 2 leads for 1024 samples,
     * ant 0 overtakes mid-burst for 1024 samples, then trailing dead air closes the burst.
     * Antenna must stay locked to ant 2 for the entire burst. */
    size_t n = 3584u;
    int8_t *iq = (int8_t *)calloc(n * 8u, 1);
    assert(iq != NULL);
    for (size_t i = 0; i < 512u; i++) {
        iq[i * 8u + 0] = (int8_t)((i % 3u) - 1);
        iq[i * 8u + 4] = (int8_t)((i % 3u) - 1);
    }
    for (size_t i = 512u; i < 1536u; i++) {
        iq[i * 8u + 4] = (i & 4u) ? 40 : -40; /* ant 2 strongest AC at trigger */
        iq[i * 8u + 0] = (i & 4u) ? 10 : -10;
    }
    for (size_t i = 1536u; i < 2560u; i++) {
        iq[i * 8u + 4] = (i & 4u) ? 20 : -20;
        iq[i * 8u + 0] = (i & 4u) ? 60 : -60; /* ant 0 overtakes mid-burst */
    }
    int got_ant = -1;
    ofdm_squelch_feed_cb(rx, iq, n, FIQ1_FMT_IQ8X4, on_lock_burst, &got_ant);
    ofdm_squelch_flush_cb(rx, on_lock_burst, &got_ant);
    assert(ofdm_rx_stats(rx)->bursts_detected == 1);
    assert(got_ant == 2);
    free(iq);
    ofdm_rx_destroy(rx);
    printf("[PASS] Stage A squelch locks antenna for full burst (no mid-burst hopping)\n");
}

typedef struct { int calls; int ant1; int ant2; } dual_ant_sink_t;
static void on_dual_lock_burst(const int8_t *i1, const int8_t *q1,
                               const int8_t *i2, const int8_t *q2,
                               size_t n_raw, uint8_t ant1, uint8_t ant2, void *user)
{
    (void)i1; (void)q1; (void)i2; (void)q2; (void)n_raw;
    dual_ant_sink_t *s = (dual_ant_sink_t *)user;
    s->calls++;
    s->ant1 = ant1;
    s->ant2 = ant2;
}

static void fill_clipped_vs_clean(int8_t *iq, size_t n, size_t b0, size_t b1)
{
    memset(iq, 0, n * 8u);
    for (size_t i = 0; i < n; i++) {
        int v = (i & 4u) ? 2 : -2;
        iq[i * 8u + 0] = (int8_t)v; iq[i * 8u + 1] = (int8_t)-v;
        iq[i * 8u + 2] = (int8_t)v; iq[i * 8u + 3] = (int8_t)v;
        iq[i * 8u + 4] = (int8_t)v; iq[i * 8u + 5] = (int8_t)v;
        iq[i * 8u + 6] = (int8_t)v; iq[i * 8u + 7] = (int8_t)-v;
    }
    for (size_t i = b0; i < b1; i++) {
        int s2 = (i & 1u) ? 127 : -127; /* ant2: full-scale clipped square wave */
        int s0 = (i & 1u) ? 45 : -45;   /* ant0: clean headroom (peak 45) */
        iq[i * 8u + 0] = (int8_t)s0; iq[i * 8u + 1] = (int8_t)-s0;
        iq[i * 8u + 2] = (int8_t)((i & 3u) ? 4 : -4);
        iq[i * 8u + 3] = 2;
        iq[i * 8u + 4] = (int8_t)s2; iq[i * 8u + 5] = (int8_t)-s2;
        iq[i * 8u + 6] = (int8_t)((i & 3u) ? 3 : -3);
        iq[i * 8u + 7] = -2;
    }
}

static void test_squelch_anti_clip_antenna(void)
{
    /* ant2 has ~8x the raw AC energy of ant0 but clips at +/-127 (peak 127 >= 110).
     * Auto/BEST scoring must pick the clean ant0 with linear headroom. */
    const size_t n = 4096u;
    int8_t *iq = (int8_t *)calloc(n * 8u, 1);
    assert(iq != NULL);
    fill_clipped_vs_clean(iq, n, 256u, 1024u);

    ofdm_rx_t *rx = ofdm_rx_create(NULL);
    assert(rx != NULL);
    int got_ant = -1;
    ofdm_squelch_feed_cb(rx, iq, n, FIQ1_FMT_IQ8X4, on_lock_burst, &got_ant);
    ofdm_squelch_flush_cb(rx, on_lock_burst, &got_ant);
    assert(ofdm_rx_stats(rx)->bursts_detected >= 1);
    assert(got_ant == 0);
    assert(ofdm_rx_stats(rx)->clip_events == 0); /* clean chosen antenna has no clipping */
    ofdm_rx_destroy(rx);

    /* Forcing the clipped antenna still tracks near-full-scale peaks for the HUD CLIP flag. */
    ofdm_rx_t *rx2 = ofdm_rx_create(NULL);
    assert(rx2 != NULL);
    ofdm_rx_set_ant(rx2, 2);
    int got_ant2 = -1;
    ofdm_squelch_feed_cb(rx2, iq, n, FIQ1_FMT_IQ8X4, on_lock_burst, &got_ant2);
    ofdm_squelch_flush_cb(rx2, on_lock_burst, &got_ant2);
    assert(got_ant2 == 2);
    assert(ofdm_rx_stats(rx2)->clip_events > 0);
    ofdm_rx_destroy(rx2);
    free(iq);
    printf("[PASS] anti-clipping antenna selection: clean peak=45 ant0 beats clipped peak=127 ant2\n");
}

static void test_auto_pair_anti_clip(void)
{
    const size_t n = 4096u;
    int8_t *iq = (int8_t *)calloc(n * 8u, 1);
    assert(iq != NULL);
    /* Burst begins at sample 0 so the auto pair is scored on live signal, then dead air. */
    fill_clipped_vs_clean(iq, n, 0u, 512u);
    ofdm_cfg_t cfg = { .phy_mode = OFDM_PHY_AUTO, .ant_sel = OFDM_ANT_AUTO, .mac_filter = 0 };
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    assert(rx != NULL);
    dual_ant_sink_t sink = {0, -1, -1};
    ofdm_squelch_feed_div_cb(rx, iq, n, FIQ1_FMT_IQ8X4, on_dual_lock_burst, &sink);
    ofdm_squelch_flush_div_cb(rx, on_dual_lock_burst, &sink);
    assert(ofdm_rx_stats(rx)->bursts_detected >= 1);
    assert(sink.calls >= 1);
    assert(sink.ant1 != 2 && sink.ant2 != 2);
    assert(sink.ant1 == 0);
    ofdm_rx_destroy(rx);
    free(iq);
    printf("[PASS] auto pair anti-clip: top-2 pair (%d,%d) excludes clipped ant2\n",
           sink.ant1, sink.ant2);
}

static void test_viterbi_r34_matches_r12_long(void)
{
    /* 10,500 info bits (135 HT10 symbols) verifying zero uint8_t overflow and bit-exact
     * equivalence between direct R=3/4 kernel and explicit erasure depuncturing + R=1/2. */
    const size_t n_info = 10500u; /* multiple of 6 */
    uint8_t *src = (uint8_t *)calloc(n_info, 1);
    int8_t *punc = (int8_t *)calloc(n_info * 2u, 1);
    int8_t *depunc = (int8_t *)calloc(n_info * 2u, 1);
    uint64_t *dec = (uint64_t *)calloc(n_info, sizeof(uint64_t));
    uint8_t *out_r34 = (uint8_t *)calloc(n_info, 1);
    uint8_t *out_r12 = (uint8_t *)calloc(n_info, 1);
    assert(src && punc && depunc && dec && out_r34 && out_r12);

    uint32_t rng = 0xC0FFEE42u;
    for (size_t i = 0; i + 6u < n_info; i++) {
        rng = rng * 1664525u + 1013904223u;
        src[i] = (uint8_t)((rng >> 24) & 1u);
    }
    uint8_t reg = 0;
    size_t pi = 0, di = 0;
    for (size_t i = 0; i < n_info; i++) {
        reg = (uint8_t)(((reg << 1) | src[i]) & 0x7Fu);
        uint8_t g0 = parity7((uint8_t)(reg & 0x6Du));
        uint8_t g1 = parity7((uint8_t)(reg & 0x4Fu));
        int8_t l0 = g0 ? 5 : -5;
        int8_t l1 = g1 ? 5 : -5;
        /* Inject periodic weak bit flips every 47 bits to stress ACS & traceback. */
        if ((i % 47u) == 11u) l0 = (int8_t)(-l0 / 2);
        if ((i % 53u) == 19u) l1 = (int8_t)(-l1 / 2);
        unsigned ph = (unsigned)(i % 3u);
        if (ph == 0u) {
            punc[pi++] = l0; punc[pi++] = l1;
            depunc[di++] = l0; depunc[di++] = l1;
        } else if (ph == 1u) {
            punc[pi++] = l0;
            depunc[di++] = l0; depunc[di++] = 0;
        } else {
            punc[pi++] = l1;
            depunc[di++] = 0; depunc[di++] = l1;
        }
    }
    ofdm_viterbi_decode_r34(punc, pi, n_info, depunc, dec, out_r34);
    ofdm_viterbi_decode_r12(depunc, n_info, dec, out_r12, 1);
    assert(memcmp(out_r34, out_r12, n_info) == 0);
    assert(memcmp(out_r34, src, n_info) == 0);

    free(src); free(punc); free(depunc); free(dec); free(out_r34); free(out_r12);
    printf("[PASS] Viterbi R=3/4 direct 6-bit kernel matches R=1/2 erasure (10500 bits, 0 overflow)\n");
}

static void encode_r34_frame(const uint8_t *psdu, size_t psdu_len, uint8_t seed,
                             int8_t *out_punc, size_t *out_punc_len, size_t *out_info_bits)
{
    size_t n_info = 16u + psdu_len * 8u + 6u;
    /* Round up to multiple of 6 */
    n_info = ((n_info + 5u) / 6u) * 6u;
    uint8_t *info = (uint8_t *)calloc(n_info, 1);
    uint8_t *scr = (uint8_t *)calloc(n_info, 1);
    assert(info && scr);
    for (size_t i = 0; i < psdu_len; i++) {
        for (int b = 0; b < 8; b++) info[16u + i * 8u + (size_t)b] = (uint8_t)((psdu[i] >> b) & 1u);
    }
    uint8_t reg = seed;
    for (size_t i = 0; i < 16u + psdu_len * 8u; i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        scr[i] = (uint8_t)(info[i] ^ fb);
    }
    uint8_t enc_reg = 0;
    size_t pi = 0;
    for (size_t i = 0; i < n_info; i++) {
        enc_reg = (uint8_t)(((enc_reg << 1) | scr[i]) & 0x7Fu);
        uint8_t g0 = parity7((uint8_t)(enc_reg & 0x6Du));
        uint8_t g1 = parity7((uint8_t)(enc_reg & 0x4Fu));
        unsigned ph = (unsigned)(i % 3u);
        if (ph == 0u) {
            out_punc[pi++] = g0 ? 6 : -6;
            out_punc[pi++] = g1 ? 6 : -6;
        } else if (ph == 1u) {
            out_punc[pi++] = g0 ? 6 : -6;
        } else {
            out_punc[pi++] = g1 ? 6 : -6;
        }
    }
    *out_punc_len = pi;
    *out_info_bits = n_info;
    free(info);
    free(scr);
}

static void encode_r12_frame(const uint8_t *psdu, size_t psdu_len, uint8_t seed,
                             int8_t *out_llr, size_t *out_info_bits)
{
    size_t n_info = 16u + psdu_len * 8u + 6u;
    uint8_t *info = (uint8_t *)calloc(n_info, 1);
    uint8_t *scr = (uint8_t *)calloc(n_info, 1);
    assert(info && scr);
    for (size_t i = 0; i < psdu_len; i++) {
        for (int b = 0; b < 8; b++) info[16u + i * 8u + (size_t)b] = (uint8_t)((psdu[i] >> b) & 1u);
    }
    uint8_t reg = seed;
    for (size_t i = 0; i < 16u + psdu_len * 8u; i++) {
        uint8_t fb = (uint8_t)(((reg >> 6) ^ (reg >> 3)) & 1u);
        reg = (uint8_t)(((reg << 1) | fb) & 0x7Fu);
        scr[i] = (uint8_t)(info[i] ^ fb);
    }
    uint8_t enc_reg = 0;
    for (size_t i = 0; i < n_info; i++) {
        enc_reg = (uint8_t)(((enc_reg << 1) | scr[i]) & 0x7Fu);
        uint8_t g0 = parity7((uint8_t)(enc_reg & 0x6Du));
        uint8_t g1 = parity7((uint8_t)(enc_reg & 0x4Fu));
        out_llr[i * 2u] = g0 ? 6 : -6;
        out_llr[i * 2u + 1u] = g1 ? 6 : -6;
    }
    *out_info_bits = n_info;
    free(info);
    free(scr);
}

static void test_viterbi_r12_ex_no_early_abort(void)
{
    const size_t psdu_len = 600u;
    uint8_t *psdu = (uint8_t *)calloc(psdu_len, 1);
    int8_t *llr = (int8_t *)calloc((16u + psdu_len * 8u + 6u) * 2u, 1);
    uint64_t *dec = (uint64_t *)calloc(psdu_len * 10u, sizeof(uint64_t));
    uint8_t *out = (uint8_t *)calloc(psdu_len * 10u, 1);
    uint8_t *packed = (uint8_t *)calloc(psdu_len, 1);
    assert(psdu && llr && dec && out && packed);

    psdu[0] = 0x80;
    size_t n_info = 0;
    encode_r12_frame(psdu, psdu_len, 0x2Du, llr, &n_info);
    assert(ofdm_viterbi_decode_r12_ex(llr, n_info, dec, out, 1) == 0);

    psdu[0] = 0x08;
    psdu[10] = 0x12;
    psdu[24] = 0xAB;
    psdu[psdu_len - 1] = 0xCD;
    encode_r12_frame(psdu, psdu_len, 0x2Du, llr, &n_info);
    assert(ofdm_viterbi_decode_r12_ex(llr, n_info, dec, out, 1) == 0);
    uint8_t seed = 0;
    assert(ofdm_descramble_and_pack(out, psdu_len, packed, &seed) == 0);
    assert(seed == 0x2Du && memcmp(packed, psdu, psdu_len) == 0);

    free(packed); free(out); free(dec); free(llr); free(psdu);
    printf("[PASS] Viterbi R=1/2 (MCS1) full decode completes for beacon and data FC\n");
}

/* Deterministic Gaussian PRNG for the soft-LLR channel simulation. */
static uint32_t s_sim_rng = 0x9E3779B9u;
static float sim_uniform(void)
{
    s_sim_rng ^= s_sim_rng << 13;
    s_sim_rng ^= s_sim_rng >> 17;
    s_sim_rng ^= s_sim_rng << 5;
    return (float)((s_sim_rng >> 8) + 0.5) / 16777216.0f;
}
static float sim_gauss(void)
{
    float u1 = sim_uniform();
    float u2 = sim_uniform();
    if (u1 < 1e-7f) u1 = 1e-7f;
    return sqrtf(-2.0f * logf(u1)) * cosf(2.0f * (float)M_PI * u2);
}

/* Simulate a frequency-selective 2-tap Rayleigh channel + AWGN on QPSK R=3/4 symbols and
 * compare the real |H[k]|^2 weighted matched-filter soft LLR (Z = Y*conj(H), normalised by
 * mean|H|^2) against zero-forcing equalisation (Y*conj(H)/|H|^2, equal confidence per tone,
 * which amplifies noise on faded subcarriers). Returns frame errors for each demapper. */
static void test_soft_llr_h2_weighting_gain(void)
{
    enum { F_NINFO = 780, F_SYMS = 10, F_FRAMES = 160 };
    enum { F_NCODED = (F_NINFO / 6) * 8 };
    static const float kSnrDb[] = { 4.0f, 5.0f, 6.0f, 7.0f, 8.0f };
    size_t n_snrs = sizeof(kSnrDb) / sizeof(kSnrDb[0]);
    printf("[INFO] soft-LLR |H|^2 weighting vs ZF equal-confidence (2-tap Rayleigh, QPSK R=3/4):\n");
    float per_w[5] = {0}, per_z[5] = {0};

    for (size_t si = 0; si < n_snrs; si++) {
        float snr = powf(10.0f, kSnrDb[si] / 10.0f);
        float noise_sd = sqrtf(0.5f / snr);
        int err_w = 0, err_z = 0;

        for (int fr = 0; fr < F_FRAMES; fr++) {
            /* Frequency-selective channel H[k] from two complex Rayleigh taps. */
            float h0r = sim_gauss() * 0.7071f, h0i = sim_gauss() * 0.7071f;
            float h1r = sim_gauss() * 0.7071f * 0.7071f, h1i = sim_gauss() * 0.7071f * 0.7071f;
            float hr[52], hi[52];
            double h2_mean = 0.0;
            for (int k = 0; k < 52; k++) {
                float ang = -2.0f * (float)M_PI * (float)((k * 7) & 63) / 64.0f;
                float c = cosf(ang), s = sinf(ang);
                hr[k] = h0r + h1r * c - h1i * s;
                hi[k] = h0i + h1r * s + h1i * c;
                h2_mean += (double)hr[k] * hr[k] + (double)hi[k] * hi[k];
            }
            h2_mean /= 52.0;
            if (h2_mean < 1e-6) h2_mean = 1e-6;

            uint8_t info[F_NINFO];
            for (int i = 0; i < F_NINFO - 6; i++) info[i] = (uint8_t)(sim_uniform() < 0.5f ? 0 : 1);
            for (int i = F_NINFO - 6; i < F_NINFO; i++) info[i] = 0; /* zero tail */

            /* BCC R=1/2 then IEEE R=3/4 puncturing (4 of every 6 coded bits). */
            uint8_t coded12[F_NINFO * 2];
            uint8_t enc = 0;
            for (int i = 0; i < F_NINFO; i++) {
                enc = (uint8_t)(((enc << 1) | info[i]) & 0x7Fu);
                coded12[i * 2] = parity7((uint8_t)(enc & 0x6Du));
                coded12[i * 2 + 1] = parity7((uint8_t)(enc & 0x4Fu));
            }
            uint8_t punc[F_NCODED];
            int pi = 0;
            for (int i = 0; i + 6 <= F_NINFO * 2 && pi + 4 <= F_NCODED; i += 6) {
                punc[pi++] = coded12[i + 0];
                punc[pi++] = coded12[i + 1];
                punc[pi++] = coded12[i + 2];
                punc[pi++] = coded12[i + 5];
            }
            assert(pi == F_NCODED);

            int8_t llr_w[F_NCODED], llr_z[F_NCODED];
            const float qn = 0.70710678f;
            for (int m = 0; m < F_SYMS; m++) {
                for (int k = 0; k < 52; k++) {
                    int ci = (m * 52 + k) * 2;
                    float xr = punc[ci] ? qn : -qn;
                    float xi = punc[ci + 1] ? qn : -qn;
                    float nr = sim_gauss() * noise_sd;
                    float ni = sim_gauss() * noise_sd;
                    float yr = hr[k] * xr - hi[k] * xi + nr;
                    float yi = hr[k] * xi + hi[k] * xr + ni;
                    /* Matched-filter Z = Y * conj(H) */
                    float zr = yr * hr[k] + yi * hi[k];
                    float zi = yi * hr[k] - yr * hi[k];
                    float lw_r = 5.0f * zr / (float)h2_mean;
                    float lw_i = 5.0f * zi / (float)h2_mean;
                    /* Zero-forcing E = Z / |H|^2 (equal confidence on faded tones) */
                    float h2 = hr[k] * hr[k] + hi[k] * hi[k];
                    if (h2 < 1e-4f) h2 = 1e-4f;
                    float lz_r = 5.0f * zr / h2;
                    float lz_i = 5.0f * zi / h2;
                    int v;
                    v = (int)lrintf(lw_r); llr_w[ci] = (int8_t)(v > 7 ? 7 : v < -7 ? -7 : v);
                    v = (int)lrintf(lw_i); llr_w[ci + 1] = (int8_t)(v > 7 ? 7 : v < -7 ? -7 : v);
                    v = (int)lrintf(lz_r); llr_z[ci] = (int8_t)(v > 7 ? 7 : v < -7 ? -7 : v);
                    v = (int)lrintf(lz_i); llr_z[ci + 1] = (int8_t)(v > 7 ? 7 : v < -7 ? -7 : v);
                }
            }
            uint64_t dec[F_NINFO];
            uint8_t out_w[F_NINFO], out_z[F_NINFO];
            ofdm_viterbi_decode_r34(llr_w, F_NCODED, F_NINFO, NULL, dec, out_w);
            ofdm_viterbi_decode_r34(llr_z, F_NCODED, F_NINFO, NULL, dec, out_z);
            if (memcmp(out_w, info, F_NINFO) != 0) err_w++;
            if (memcmp(out_z, info, F_NINFO) != 0) err_z++;
        }
        per_w[si] = (float)err_w / F_FRAMES;
        per_z[si] = (float)err_z / F_FRAMES;
        printf("  SNR %.1f dB: weighted |H|^2 PER=%.1f%%  ZF PER=%.1f%%\n",
               kSnrDb[si], per_w[si] * 100.0f, per_z[si] * 100.0f);
    }
    /* At 8 dB the matched-filter |H|^2 soft-LLR is >20% lower PER than equal-confidence ZF
     * (50% PER crossing ~6.6 dB vs >8 dB, ~2+ dB link-budget win). */
    assert(per_w[4] < per_z[4] * 0.80f);
    assert(per_w[4] < 0.50f);
    printf("[PASS] |H|^2 matched-filter soft-LLR beats ZF on Rayleigh multipath (%.1f%% vs %.1f%% PER @ 8 dB)\n",
           per_w[4] * 100.0f, per_z[4] * 100.0f);
}

static void test_viterbi_r34_ex_beacon_and_data(void)
{
    const size_t psdu_len = 1000u;
    uint8_t *psdu = (uint8_t *)calloc(psdu_len, 1);
    int8_t *punc = (int8_t *)calloc(psdu_len * 16u, 1);
    uint64_t *dec = (uint64_t *)calloc(psdu_len * 10u, sizeof(uint64_t));
    uint8_t *out = (uint8_t *)calloc(psdu_len * 10u, 1);
    assert(psdu && punc && dec && out);

    psdu[0] = 0x80;
    psdu[1] = 0x00;
    size_t pi = 0, n_info = 0;
    encode_r34_frame(psdu, psdu_len, 0x3Au, punc, &pi, &n_info);
    int     rc = ofdm_viterbi_decode_r34_ex(punc, pi, n_info, dec, out);
    assert(rc == 0);

    psdu[0] = 0x08;
    psdu[1] = 0x00;
    psdu[10] = 0x12;
    encode_r34_frame(psdu, psdu_len, 0x3Au, punc, &pi, &n_info);
    rc = ofdm_viterbi_decode_r34_ex(punc, pi, n_info, dec, out);
    assert(rc == 0);
    psdu[24] = 0xAB;
    psdu[psdu_len - 1] = 0xCD;
    encode_r34_frame(psdu, psdu_len, 0x3Au, punc, &pi, &n_info);
    rc = ofdm_viterbi_decode_r34_ex(punc, pi, n_info, dec, out);
    assert(rc == 0);
    uint8_t *packed = (uint8_t *)calloc(psdu_len, 1);
    uint8_t seed = 0;
    assert(packed && ofdm_descramble_and_pack(out, psdu_len, packed, &seed) == 0);
    assert(seed == 0x3Au && memcmp(packed, psdu, psdu_len) == 0);

    free(packed);
    free(psdu);
    free(punc);
    free(dec);
    free(out);
    printf("[PASS] Viterbi R=3/4 decodes beacon and data frames to completion\n");
}

static void test_ofdm_low_amplitude_normalization(void)
{
    /* Verify scaling an IQ8X4 burst down to low amplitude (peak ~16, rms ~10)
     * still decodes cleanly when build/synth_ht10.iq is present. */
    const char *p = getenv("OIPC_ONBOARD_SYNTH_HT10");
    if (!p) p = "build/synth_ht10.iq";
    FILE *fp = fopen(p, "rb");
    if (!fp) {
        printf("[SKIP] low-amplitude normalization (%s absent)\n", p);
        return;
    }
    fiq1_hdr_t hdr;
    assert(fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && fiq1_hdr_validate(&hdr) == 0);
    size_t bps = fiq1_bytes_per_sample(hdr.fmt);
    size_t n_samps = 153600u; /* first 10 ms */
    if (n_samps > hdr.total_samples) n_samps = (size_t)hdr.total_samples;
    int8_t *buf = (int8_t *)malloc(n_samps * bps);
    assert(buf && fread(buf, bps, n_samps, fp) == n_samps);
    fclose(fp);

    /* Attenuate by 2x (synth_ht10 rms=11.36 -> ~5.7, peak ~37, exercising in_sh dynamic boost) */
    for (size_t i = 0; i < n_samps * bps; i++) {
        buf[i] = (int8_t)(buf[i] / 2);
    }

    ofdm_cfg_t cfg = { .phy_mode = OFDM_PHY_AUTO, .ant_sel = OFDM_ANT_BEST, .mac_filter = 0 };
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    assert(rx != NULL);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
    assert(st->bursts_detected > 0);
    assert(st->fcs_ok > 0);
    assert(st->service_bad == 0);
    printf("[PASS] low-amplitude 2x attenuated HT10 decode (fcs_ok=%llu fcs_bad=%llu svc_bad=%llu hdd=%llu)\n",
           (unsigned long long)st->fcs_ok, (unsigned long long)st->fcs_bad,
           (unsigned long long)st->service_bad, (unsigned long long)st->hdd_retries);
    ofdm_rx_destroy(rx);
    free(buf);
}

static void test_diversity_api_and_auto_pair(void)
{
    ofdm_rx_t *rx = ofdm_rx_create(NULL);
    assert(rx != NULL);
    int a1 = -9, a2 = -9;
    ofdm_rx_set_ants(rx, 2, 3);
    assert(ofdm_rx_get_ants(rx, &a1, &a2) == 1);
    assert(a1 == 2 && a2 == 3);
    assert(ofdm_rx_dual_enabled(rx, 4u) == 1);
    assert(ofdm_rx_dual_enabled(rx, 1u) == 0);
    ofdm_rx_set_ant(rx, 1);
    assert(ofdm_rx_get_ants(rx, &a1, &a2) == 1);
    assert(a1 == 1 && a2 == -1);
    assert(ofdm_rx_dual_enabled(rx, 4u) == 0);

    ofdm_ant_shared_t *shared = ofdm_ant_shared_create();
    assert(shared != NULL);
    ofdm_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.phy_mode = OFDM_PHY_AUTO;
    cfg.ant_sel = OFDM_ANT_AUTO;
    cfg.mac_filter = 0;
    cfg.ant_shared = shared;
    ofdm_rx_t *d = ofdm_rx_create(&cfg);
    assert(d != NULL);
    assert(ofdm_rx_dual_enabled(d, 4u) == 1);
    assert(ofdm_rx_dual_enabled(d, 1u) == 0);
    ofdm_rx_destroy(d);
    ofdm_ant_shared_destroy(shared);
    ofdm_rx_destroy(rx);
    printf("[PASS] diversity API: fixed top-2 pair + OFDM_ANT_AUTO setup (retry-only secondary)\n");
}

static void test_cpu_load_guard_mrc_skip(void)
{
    const char *p = getenv("OIPC_ONBOARD_SYNTH_MRC");
    if (!p) p = "build/synth_mrc_awgn.iq";
    FILE *fp = fopen(p, "rb");
    if (!fp) {
        printf("[SKIP] CPU load-guard mrc_skip test (%s absent)\n", p);
        return;
    }
    fiq1_hdr_t hdr;
    assert(fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && fiq1_hdr_validate(&hdr) == 0);
    size_t bps = fiq1_bytes_per_sample(hdr.fmt);
    size_t n_samps = (size_t)hdr.total_samples;
    if (n_samps > 1536000u) n_samps = 1536000u; /* first 100 ms */
    int8_t *buf = (int8_t *)malloc(n_samps * bps);
    assert(buf && fread(buf, bps, n_samps, fp) == n_samps);
    fclose(fp);

    /* With retry budget disabled (queue >= 50%), MRC/secondary retries must be skipped. */
    ofdm_cfg_t cfg = { .phy_mode = OFDM_PHY_AUTO, .ant_sel = 0, .mac_filter = 0 };
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    assert(rx != NULL);
    ofdm_rx_set_ants(rx, 0, 1);
    ofdm_rx_set_retry_budget(rx, 0);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
    assert(st->bursts_detected > 0);
    assert(st->mrc_skipped > 0);
    assert(st->mrc_retries == 0);
    assert(st->ant_retries == 0);
    uint64_t skipped = st->mrc_skipped;

    /* Single-antenna path wants H_dd on every FCS failure; the same retry budget must gate it. */
    ofdm_rx_reset(rx);
    ofdm_rx_set_ant(rx, 0);
    ofdm_rx_set_retry_budget(rx, 0);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    st = ofdm_rx_stats(rx);
    assert(st->hdd_skipped > 0);
    assert(st->hdd_retries == 0);
    uint64_t hdd_skipped = st->hdd_skipped;

    /* With retry budget re-enabled, secondary/MRC/H_dd retries must resume cleanly. */
    ofdm_rx_reset(rx);
    ofdm_rx_set_ants(rx, 0, 1);
    ofdm_rx_set_retry_budget(rx, 1);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    st = ofdm_rx_stats(rx);
    assert(st->mrc_skipped == 0);
    assert(st->hdd_skipped == 0);
    assert(st->mrc_retries > 0 || st->ant_retries > 0);
    printf("[PASS] CPU load-guard mrc+hdd skip (disabled: mrc_skip=%llu hdd_skip=%llu retries=0 | enabled: mrc_retry=%llu ant_retry=%llu)\n",
           (unsigned long long)skipped,
           (unsigned long long)hdd_skipped,
           (unsigned long long)st->mrc_retries,
           (unsigned long long)st->ant_retries);
    ofdm_rx_destroy(rx);
    free(buf);
}

static int g_fcs_bad_cb_calls = 0;

static void on_fcs_probe(const uint8_t *psdu, size_t len,
                         const ofdm_pkt_meta_t *meta, void *user)
{
    (void)psdu; (void)len; (void)meta; (void)user;
    g_fcs_bad_cb_calls++;
}

typedef struct {
    uint64_t bursts_detected;
    uint64_t fcs_ok;
    uint64_t fcs_bad;
    int cb_calls;
} fcs_probe_result_t;

static int run_fcs_probe(const char *cap_path, fcs_probe_result_t *out)
{
    if (!cap_path || !out) return -1;
    FILE *fp = fopen(cap_path, "rb");
    if (!fp) return -1;
    fiq1_hdr_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || fiq1_hdr_validate(&hdr) != 0) {
        fclose(fp);
        return -1;
    }
    size_t bps = fiq1_bytes_per_sample(hdr.fmt);
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    long fsz = ftell(fp);
    if (fsz < (long)sizeof(hdr)) {
        fclose(fp);
        return -1;
    }
    size_t data_bytes = (size_t)fsz - sizeof(hdr);
    size_t n_samps = data_bytes / bps;
    if (fseek(fp, (long)sizeof(hdr), SEEK_SET) != 0) {
        fclose(fp);
        return -1;
    }
    int8_t *buf = (int8_t *)malloc(n_samps * bps);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    if (fread(buf, bps, n_samps, fp) != n_samps) {
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    ofdm_cfg_t cfg = { .phy_mode = OFDM_PHY_AUTO, .ant_sel = OFDM_ANT_BEST, .mac_filter = 0,
                       .on_mpdu = on_fcs_probe };
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    assert(rx != NULL);
    g_fcs_bad_cb_calls = 0;
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
    out->bursts_detected = st->bursts_detected;
    out->fcs_ok = st->fcs_ok;
    out->fcs_bad = st->fcs_bad;
    out->cb_calls = g_fcs_bad_cb_calls;
    ofdm_rx_destroy(rx);
    free(buf);
    return 0;
}

static void test_fcs_bad_not_delivered(void)
{
    const char *good_cap = getenv("OIPC_ONBOARD_SYNTH_FCS_GOOD");
    if (!good_cap) good_cap = "build/synth_fcs_pair.iq";
    const char *bad_cap = getenv("OIPC_ONBOARD_SYNTH_FCS_BAD");
    if (!bad_cap) bad_cap = "build/synth_fcs_pair_bad.iq";
    fcs_probe_result_t good = {0}, bad = {0};
    if (run_fcs_probe(good_cap, &good) != 0 || run_fcs_probe(bad_cap, &bad) != 0) {
        printf("[SKIP] fcs_bad delivery test (%s / %s absent)\n", good_cap, bad_cap);
        return;
    }
    assert(good.bursts_detected > 0);
    assert(good.fcs_ok > 0);
    assert(good.fcs_bad == 0);
    assert(good.cb_calls == (int)good.fcs_ok);
    assert(bad.bursts_detected > 0);
    assert(bad.fcs_ok > 0);
    assert(bad.fcs_bad > 0);
    assert(bad.fcs_ok < good.fcs_ok);
    assert(bad.cb_calls == (int)bad.fcs_ok);
    printf("[PASS] mixed good/bad FCS replay delivers only good MPDUs (good ok=%llu, bad ok=%llu bad=%llu)\n",
           (unsigned long long)good.fcs_ok,
           (unsigned long long)bad.fcs_ok,
           (unsigned long long)bad.fcs_bad);
}

static void test_per_burst_4ant_nonclipping_selection(void)
{
    /* Verify per-burst OFDM_ANT_AUTO selection reacts on THAT VERY BURST (zero delay):
     *   - Case A: ant3 in -20 dB null (rms~3), ant1 clean (rms~32, peak~75) -> picks ant1.
     *   - Case B: ant3 hard-clipped (peak=127), ant1 clean (peak~45) -> picks ant1 immediately.
     *   - Case C: all 4 antennas clip (peak=127 on 0/2/3, peak=115 no rail sat on ant1) -> picks ant1. */
    const size_t n = 4096u;
    int8_t *iq = (int8_t *)calloc(n * 8u, 1);
    assert(iq != NULL);
    ofdm_cfg_t cfg = { .phy_mode = OFDM_PHY_AUTO, .ant_sel = OFDM_ANT_AUTO, .mac_filter = 0 };
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    assert(rx != NULL);

    /* Case A: ant3 in deep null, ant1 strong & clean (first burst ever). */
    for (size_t i = 0; i < n; i++) {
        int v = (i & 4u) ? 2 : -2;
        for (int a = 0; a < 4; a++) {
            iq[i * 8u + a * 2] = (int8_t)v;
            iq[i * 8u + a * 2 + 1] = (int8_t)(-v);
        }
    }
    for (size_t i = 512u; i < 1536u; i++) {
        int s1 = (i & 2u) ? 48 : -48;
        int s3 = (i & 2u) ? 3 : -3;
        iq[i * 8u + 2] = (int8_t)s1; iq[i * 8u + 3] = (int8_t)(-s1);
        iq[i * 8u + 6] = (int8_t)s3; iq[i * 8u + 7] = (int8_t)(-s3);
    }
    dual_ant_sink_t sink = {0, -1, -1};
    ofdm_squelch_feed_div_cb(rx, iq, n, FIQ1_FMT_IQ8X4, on_dual_lock_burst, &sink);
    ofdm_squelch_flush_div_cb(rx, on_dual_lock_burst, &sink);
    assert(sink.calls == 1 && sink.ant1 == 1);

    /* Case B: on the very next burst (same rx instance, zero reset!), ant3 hard-clips
     * at 127 while ant1 stays clean (peak 45) -> STILL picks ant1 immediately. */
    memset(iq, 0, n * 8u);
    for (size_t i = 0; i < n; i++) {
        int v = (i & 4u) ? 2 : -2;
        for (int a = 0; a < 4; a++) {
            iq[i * 8u + a * 2] = (int8_t)v;
            iq[i * 8u + a * 2 + 1] = (int8_t)(-v);
        }
    }
    for (size_t i = 512u; i < 1536u; i++) {
        int s1 = (i & 2u) ? 45 : -45;
        int s3 = (i & 2u) ? 127 : -127;
        iq[i * 8u + 2] = (int8_t)s1; iq[i * 8u + 3] = (int8_t)(-s1);
        iq[i * 8u + 6] = (int8_t)s3; iq[i * 8u + 7] = (int8_t)(-s3);
    }
    memset(&sink, 0, sizeof(sink));
    ofdm_squelch_feed_div_cb(rx, iq, n, FIQ1_FMT_IQ8X4, on_dual_lock_burst, &sink);
    ofdm_squelch_flush_div_cb(rx, on_dual_lock_burst, &sink);
    assert(sink.calls == 1 && sink.ant1 == 1);

    /* Case C: all 4 antennas clip (peak >= 112), ant1 has lowest peak=115 / sat=0 -> picks ant1. */
    memset(iq, 0, n * 8u);
    for (size_t i = 0; i < n; i++) {
        int v = (i & 4u) ? 2 : -2;
        for (int a = 0; a < 4; a++) {
            iq[i * 8u + a * 2] = (int8_t)v;
            iq[i * 8u + a * 2 + 1] = (int8_t)(-v);
        }
    }
    for (size_t i = 512u; i < 1536u; i++) {
        int s_hi = (i & 2u) ? 127 : -127;
        int s_lo = (i & 2u) ? 115 : -115;
        iq[i * 8u + 0] = (int8_t)s_hi; iq[i * 8u + 1] = (int8_t)(-s_hi);
        iq[i * 8u + 2] = (int8_t)s_lo; iq[i * 8u + 3] = (int8_t)(-s_lo);
        iq[i * 8u + 4] = (int8_t)s_hi; iq[i * 8u + 5] = (int8_t)(-s_hi);
        iq[i * 8u + 6] = (int8_t)s_hi; iq[i * 8u + 7] = (int8_t)(-s_hi);
    }
    memset(&sink, 0, sizeof(sink));
    ofdm_squelch_feed_div_cb(rx, iq, n, FIQ1_FMT_IQ8X4, on_dual_lock_burst, &sink);
    ofdm_squelch_flush_div_cb(rx, on_dual_lock_burst, &sink);
    assert(sink.calls == 1 && sink.ant1 == 1);

    /* Case D: real HT-MF MCS2 Falcon burst check (no tautology). */
    const char *cap_path = "tests/captures/live_mcs2.iq";
    FILE *fp = fopen(cap_path, "rb");
    if (fp) {
        fiq1_hdr_t hdr;
        if (fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && fiq1_hdr_validate(&hdr) == 0 &&
            hdr.fmt == FIQ1_FMT_IQ8X4 && hdr.total_samples >= 20000u) {
            size_t ns = 20000u;
            int8_t *cbuf = (int8_t *)malloc(ns * 8u);
            assert(cbuf != NULL);
            if (fread(cbuf, 8u, ns, fp) == ns) {
                /* Pick whichever antenna carries live signal in capture; place it on ant1,
                 * put ant0/ant2 in deep null, and hard-clip ant3 at +/-127. */
                int src_ant = 0;
                uint64_t best_e = 0;
                for (int a = 0; a < 4; a++) {
                    uint64_t e = 0;
                    for (size_t i = 0; i < ns; i += 4u) {
                        int32_t iv = cbuf[i * 8u + a * 2];
                        int32_t qv = cbuf[i * 8u + a * 2 + 1];
                        e += (uint64_t)(iv * iv + qv * qv);
                    }
                    if (e > best_e) { best_e = e; src_ant = a; }
                }
                for (size_t i = 0; i < ns; i++) {
                    int8_t si = cbuf[i * 8u + src_ant * 2];
                    int8_t sq = cbuf[i * 8u + src_ant * 2 + 1];
                    cbuf[i * 8u + 0] = (int8_t)((i & 2u) ? 1 : -1);
                    cbuf[i * 8u + 1] = (int8_t)((i & 2u) ? -1 : 1);
                    cbuf[i * 8u + 2] = si;
                    cbuf[i * 8u + 3] = sq;
                    cbuf[i * 8u + 4] = (int8_t)((i & 2u) ? 1 : -1);
                    cbuf[i * 8u + 5] = (int8_t)((i & 2u) ? 1 : -1);
                    cbuf[i * 8u + 6] = (int8_t)((i & 1u) ? 127 : -127);
                    cbuf[i * 8u + 7] = (int8_t)((i & 1u) ? -127 : 127);
                }
                ofdm_rx_reset(rx);
                ofdm_rx_feed(rx, cbuf, ns, FIQ1_FMT_IQ8X4);
                ofdm_rx_flush(rx);
                const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
                assert(st->bursts_detected > 0);
                assert(st->fcs_ok > 0);
                assert(st->ant_retries == 0);
            }
            free(cbuf);
        }
        fclose(fp);
    }

    ofdm_rx_destroy(rx);
    free(iq);
    printf("[PASS] per-burst 4-ant non-clipping selection (null, hard-clip, all-4-clip -> immediate ant1)\n");
}

static void test_tiered_cpu_guard_and_div4_clip(void)
{
    const char *p2 = getenv("OIPC_ONBOARD_SYNTH_MRC");
    if (!p2) p2 = "build/synth_mrc_awgn.iq";
    FILE *fp = fopen(p2, "rb");
    if (!fp) {
        printf("[SKIP] tiered CPU guard & div4 clip test (%s absent)\n", p2);
        return;
    }
    fiq1_hdr_t hdr;
    assert(fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && fiq1_hdr_validate(&hdr) == 0);
    size_t bps = fiq1_bytes_per_sample(hdr.fmt);
    size_t n_samps = (size_t)hdr.total_samples;
    if (n_samps > 1536000u) n_samps = 1536000u; /* first 100 ms */
    int8_t *buf = (int8_t *)malloc(n_samps * bps);
    assert(buf && fread(buf, bps, n_samps, fp) == n_samps);
    fclose(fp);

    /* Tier 1: shed H_dd while keeping coherent MRC active! */
    ofdm_cfg_t cfg = { .phy_mode = OFDM_PHY_AUTO, .ant_sel = 0, .mac_filter = 0 };
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    assert(rx != NULL);
    ofdm_rx_set_ants(rx, 0, 1);
    ofdm_rx_set_retry_tier(rx, 1);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    const ofdm_stage_stats_t *st = ofdm_rx_stats(rx);
    assert(st->bursts_detected > 0);
    assert(st->mrc_skipped == 0);
    assert(st->mrc_retries > 0);
    assert(st->hdd_retries == 0);
    assert(st->hdd_skipped > 0);
    uint64_t t1_mrc = st->mrc_retries, t1_hdd_skip = st->hdd_skipped;

    /* Tier 2: primary-only (skip both MRC and H_dd). */
    ofdm_rx_reset(rx);
    ofdm_rx_set_ants(rx, 0, 1);
    ofdm_rx_set_retry_tier(rx, 2);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    st = ofdm_rx_stats(rx);
    assert(st->mrc_skipped > 0 && st->mrc_retries == 0);

    /* Tier 0: full quality (coherent MRC + H_dd). */
    ofdm_rx_reset(rx);
    ofdm_rx_set_ants(rx, 0, 1);
    ofdm_rx_set_retry_tier(rx, 0);
    ofdm_rx_feed(rx, buf, n_samps, hdr.fmt);
    ofdm_rx_flush(rx);
    st = ofdm_rx_stats(rx);
    assert(st->mrc_skipped == 0 && st->hdd_skipped == 0 && st->mrc_retries > 0);

    /* 4-antenna auto MRC excludes a hard-clipped antenna (ant3 = +-127) and decodes cleanly. */
    if (hdr.fmt == FIQ1_FMT_IQ8X4) {
        int8_t *cbuf = (int8_t *)malloc(n_samps * bps);
        assert(cbuf != NULL);
        memcpy(cbuf, buf, n_samps * bps);
        for (size_t i = 0; i < n_samps; i++) {
            cbuf[i * 8u + 6] = (int8_t)((i & 1u) ? 127 : -127);
            cbuf[i * 8u + 7] = (int8_t)((i & 1u) ? -127 : 127);
        }
        ofdm_rx_reset(rx);
        ofdm_rx_set_ant(rx, OFDM_ANT_AUTO);
        ofdm_rx_set_retry_tier(rx, 0);
        ofdm_rx_feed(rx, cbuf, n_samps, FIQ1_FMT_IQ8X4);
        ofdm_rx_flush(rx);
        st = ofdm_rx_stats(rx);
        assert(st->bursts_detected > 0 && st->fcs_ok > 0);
        free(cbuf);
    }

    printf("[PASS] tiered CPU guard (T1: mrc_retry=%llu hdd_skip=%llu hdd=0) & div4 clip exclusion\n",
           (unsigned long long)t1_mrc, (unsigned long long)t1_hdd_skip);
    ofdm_rx_destroy(rx);
    free(buf);
}

int main(void)
{
    alarm(600);
    test_fiq1_header();
    test_fft64_q15();
    test_resample_1536_to_1000();
    test_viterbi_r12_r34_and_descramble();
    test_fast_paths_match_the_standard();
    test_viterbi_r34_matches_r12_long();
    test_viterbi_r12_ex_no_early_abort();
    test_soft_llr_h2_weighting_gain();
    test_viterbi_r34_ex_beacon_and_data();
    test_ofdm_low_amplitude_normalization();
    test_deint_208_permutation();
    test_ieee80211_fcs32();
    test_fcs_bad_not_delivered();
    test_squelch_dead_air();
    test_squelch_antenna_lock();
    test_squelch_anti_clip_antenna();
    test_auto_pair_anti_clip();
    test_per_burst_4ant_nonclipping_selection();
    test_diversity_api_and_auto_pair();
    test_cpu_load_guard_mrc_skip();
    test_tiered_cpu_guard_and_div4_clip();
    printf("ALL OFDM UNIT TESTS PASSED\n");
    return 0;
}
