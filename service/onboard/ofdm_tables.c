/*
 * ofdm_tables.c — IEEE 802.11 10 MHz tables, LUT init, HT-SIG CRC-8, and timing helper.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _POSIX_C_SOURCE 200809L
#include "ofdm_internal.h"

#include <math.h>
#include <pthread.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* FFT bin order: 0..31 = k 0..+31, 32..63 = k -32..-1 */
const int8_t g_ofdm_lltf_freq[64] = {
    /*  0..26 */ 0, 1,-1,-1, 1, 1,-1, 1,-1, 1,-1,-1,-1,-1,-1, 1, 1,-1,-1, 1,-1, 1,-1, 1, 1, 1, 1,
    /* 27..37 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 38..63 (-26..-1) */ 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1, 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1
};

const int8_t g_ofdm_htltf_freq[64] = {
    /*  0..28 */ 0, 1,-1,-1, 1, 1,-1, 1,-1, 1,-1,-1,-1,-1,-1, 1, 1,-1,-1, 1,-1, 1,-1, 1, 1, 1, 1,-1,-1,
    /* 29..35 */ 0, 0, 0, 0, 0, 0, 0,
    /* 36..63 (-28..-1) */ 1, 1, 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1, 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1
};

/* Pilot subcarrier FFT bins: -21 (43), -7 (57), +7 (7), +21 (21) */
const int8_t g_ofdm_pilot_idx[4] = {43, 57, 7, 21};

/* 48 legacy data subcarrier FFT bins ordered from k=-26 to k=+26 (skipping pilots & DC) */
const int8_t g_ofdm_data_idx_48[48] = {
    38,39,40,41,42, 44,45,46,47,48,49,50,51,52,53,54,55,56, 58,59,60,61,62,63,
     1, 2, 3, 4, 5, 6,  8, 9,10,11,12,13,14,15,16,17,18,19,20, 22,23,24,25,26
};

/* 52 HT data subcarrier FFT bins ordered from k=-28 to k=+28 (skipping pilots & DC) */
const int8_t g_ofdm_data_idx_52[52] = {
    36,37,38,39,40,41,42, 44,45,46,47,48,49,50,51,52,53,54,55,56, 58,59,60,61,62,63,
     1, 2, 3, 4, 5, 6,  8, 9,10,11,12,13,14,15,16,17,18,19,20, 22,23,24,25,26,27,28
};

/* IEEE 802.11 127-length pilot polarity sequence p_n */
const int8_t g_ofdm_pilot_pol[127] = {
     1, 1, 1, 1,-1,-1,-1, 1,-1,-1,-1,-1, 1, 1,-1, 1,
    -1,-1, 1, 1,-1, 1, 1,-1, 1, 1, 1, 1, 1, 1,-1, 1,
     1, 1,-1, 1, 1,-1,-1, 1, 1, 1,-1, 1,-1,-1,-1, 1,
    -1, 1,-1,-1, 1,-1,-1, 1, 1, 1, 1, 1,-1,-1, 1, 1,
    -1,-1, 1,-1, 1,-1, 1, 1,-1,-1,-1, 1, 1,-1,-1,-1,
    -1, 1,-1,-1, 1,-1, 1, 1, 1, 1,-1, 1,-1, 1,-1, 1,
    -1,-1,-1,-1,-1, 1,-1, 1, 1,-1, 1,-1, 1, 1, 1,-1,
    -1, 1,-1,-1,-1, 1, 1, 1,-1,-1,-1,-1,-1,-1,-1
};

/* HT pilot mapping Psi_{1, m%4} for pilots {-21, -7, +7, +21} */
const int8_t g_ofdm_ht_psi[4][4] = {
    { 1,  1,  1, -1},
    { 1,  1, -1,  1},
    { 1, -1,  1,  1},
    {-1,  1,  1,  1},
};

/* The same for each of two space-time streams in the first symbol; every symbol starts one pilot further on */
const int8_t g_ofdm_stbc_psi[2][4] = {
    { 1,  1, -1, -1},
    { 1, -1, -1,  1},
};

/* Dynamically initialized lookup tables */
static int8_t  s_lltf_re[64], s_lltf_im[64];
static int16_t s_lltf_re_s16[64] __attribute__((aligned(16)));
static int16_t s_lltf_im_s16[64] __attribute__((aligned(16)));
static uint8_t s_d48[48], s_d52[52], s_d96[96], s_d104[104], s_d208[208];
static uint16_t s_d312[312];
static int16_t s_sin[OFDM_TRIG_LUT_N], s_cos[OFDM_TRIG_LUT_N];
static int16_t s_tw_re[64], s_tw_im[64];
static float s_echo[OFDM_ECHO_BASIS][56] __attribute__((aligned(16)));

static pthread_once_t g_tables_once = PTHREAD_ONCE_INIT;

static void build_echo_basis(void)
{
    double q[OFDM_ECHO_BASIS][56];
    for (size_t r = 0; r < OFDM_ECHO_BASIS; r++) {
        const double w = 2.0 * M_PI * (double)((r + 1u) / 2u) / 64.0;
        for (int i = 0; i < 56; i++) {
            const int k = i < 28 ? i - 28 : i - 27;
            q[r][i] = r & 1u ? sin(w * k) : cos(w * k);
        }
        /* Gram-Schmidt, twice: with some tones missing the later rows are nearly sums of the earlier ones. */
        for (size_t p = 0; p < 2u * r; p++) {
            double dot = 0.0;
            for (int i = 0; i < 56; i++) dot += q[r][i] * q[p % r][i];
            for (int i = 0; i < 56; i++) q[r][i] -= dot * q[p % r][i];
        }
        double len = 0.0;
        for (int i = 0; i < 56; i++) len += q[r][i] * q[r][i];
        len = sqrt(len);
        for (int i = 0; i < 56; i++) {
            q[r][i] /= len;
            s_echo[r][i] = (float)q[r][i];
        }
    }
}

static void build_tables(void)
{
    build_echo_basis();

    /* Q15 sin/cos LUT */
    for (size_t i = 0; i < OFDM_TRIG_LUT_N; i++) {
        double a = 2.0 * M_PI * (double)i / (double)OFDM_TRIG_LUT_N;
        s_cos[i] = (int16_t)lrint(cos(a) * 32767.0);
        s_sin[i] = (int16_t)lrint(sin(a) * 32767.0);
    }

    /* 64-pt FFT twiddles W_64^k = exp(-j*2*pi*k/64) in Q15 */
    for (size_t k = 0; k < 64; k++) {
        double a = -2.0 * M_PI * (double)k / 64.0;
        s_tw_re[k] = (int16_t)lrint(cos(a) * 32767.0);
        s_tw_im[k] = (int16_t)lrint(sin(a) * 32767.0);
    }

    /* Time-domain L-LTF (64 samples, normalized to peak ~100 for int8 matched filter) */
    double re[64], im[64], max_m = 0.0;
    for (int n = 0; n < 64; n++) {
        double sr = 0.0, si = 0.0;
        for (int k = 0; k < 64; k++) {
            int8_t v = g_ofdm_lltf_freq[k];
            if (!v) continue;
            double a = 2.0 * M_PI * (double)k * (double)n / 64.0;
            sr += (double)v * cos(a);
            si += (double)v * sin(a);
        }
        re[n] = sr / 64.0;
        im[n] = si / 64.0;
        double m = hypot(re[n], im[n]);
        if (m > max_m) max_m = m;
    }
    double sc = max_m > 0.0 ? 100.0 / max_m : 1.0;
    for (int n = 0; n < 64; n++) {
        s_lltf_re[n] = (int8_t)lrint(re[n] * sc);
        s_lltf_im[n] = (int8_t)lrint(im[n] * sc);
        s_lltf_re_s16[n] = (int16_t)s_lltf_re[n];
        s_lltf_im_s16[n] = (int16_t)s_lltf_im[n];
    }

    /* Deinterleaver maps: tx[i] = in[k] -> rx_deint[k] = rx_sym[i] */
    for (int k = 0; k < 48; k++) {
        int i = 3 * (k % 16) + (k / 16);
        s_d48[k] = (uint8_t)i;
    }
    for (int k = 0; k < 96; k++) {
        int i = 6 * (k % 16) + (k / 16);
        s_d96[k] = (uint8_t)i;
    }
    for (int k = 0; k < 52; k++) {
        int i = 4 * (k % 13) + (k / 13);
        s_d52[k] = (uint8_t)(2 * i);
    }
    for (int k = 0; k < 104; k++) {
        int i = 8 * (k % 13) + (k / 13);
        s_d104[k] = (uint8_t)i;
    }
    /* 16-QAM (MCS3/MCS4): IEEE 802.11n N_cbps=208, N_bpsc=4, N_col=13, N_row=16, s=2.
     * First permutation i = 16*(k mod 13) + floor(k/13); second permutation
     * j = 2*floor(i/2) + (i + 208 - floor(13*i/208)) mod 2.  RX maps llrs[k] = sym[j]. */
    for (int k = 0; k < 208; k++) {
        int i = 16 * (k % 13) + (k / 13);
        int j = 2 * (i / 2) + (i + 208 - (13 * i) / 208) % 2;
        s_d208[k] = (uint8_t)j;
    }
    /* 64-QAM: 24 rows, s = 3 */
    for (int k = 0; k < 312; k++) {
        int i = 24 * (k % 13) + (k / 13);
        s_d312[k] = (uint16_t)(3 * (i / 3) + (i + 312 - (13 * i) / 312) % 3);
    }
}

void ofdm_tables_init(void)
{
    pthread_once(&g_tables_once, build_tables);
}

/* Clean accessors matching internal headers */
const float  (*ofdm_tbl_echo_basis(void))[56] { return (const float (*)[56])s_echo; }
const int8_t  *ofdm_tbl_lltf_td_re(void)     { return s_lltf_re; }
const int8_t  *ofdm_tbl_lltf_td_im(void)     { return s_lltf_im; }
const int16_t *ofdm_tbl_lltf_td_re_s16(void) { return s_lltf_re_s16; }
const int16_t *ofdm_tbl_lltf_td_im_s16(void) { return s_lltf_im_s16; }
const uint8_t *ofdm_tbl_deint_48(void)   { return s_d48; }
const uint8_t *ofdm_tbl_deint_96(void)   { return s_d96; }
const uint8_t *ofdm_tbl_deint_52(void)   { return s_d52; }
const uint8_t *ofdm_tbl_deint_104(void)  { return s_d104; }
const uint8_t *ofdm_tbl_deint_208(void)  { return s_d208; }
const uint16_t *ofdm_tbl_deint_312(void) { return s_d312; }
const int16_t *ofdm_tbl_sin_q15(void)    { return s_sin; }
const int16_t *ofdm_tbl_cos_q15(void)    { return s_cos; }
const int16_t *ofdm_tbl_tw64_re(void)    { return s_tw_re; }
const int16_t *ofdm_tbl_tw64_im(void)    { return s_tw_im; }

/* IEEE 802.11n HT-SIG CRC-8: poly x^8+x^2+x+1 (0x07), init 0xFF, inverted output MSB first. */
uint8_t ofdm_htsig_crc8(const uint8_t *bits, size_t n_bits)
{
    uint8_t reg = 0xFFu;
    for (size_t i = 0; i < n_bits; i++) {
        uint8_t fb = (uint8_t)(((reg >> 7) ^ (bits[i] & 1u)) & 1u);
        reg = (uint8_t)(reg << 1);
        if (fb) reg ^= 0x07u;
    }
    return (uint8_t)(~reg);
}

uint64_t ofdm_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
