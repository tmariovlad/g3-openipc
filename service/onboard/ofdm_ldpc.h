/*
 * ofdm_ldpc.h — IEEE 802.11n (HT) LDPC: how a Data field is cut into code words, and the soft decoder.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef OFDM_LDPC_H
#define OFDM_LDPC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OFDM_LDPC_R12 = 0, /* MCS 0, 1, 3 */
    OFDM_LDPC_R23 = 1, /* MCS 5 */
    OFDM_LDPC_R34 = 2, /* MCS 2, 4, 6 */
    OFDM_LDPC_R56 = 3, /* MCS 7 */
} ofdm_ldpc_rate_t;

/* Layout of one Data field (IEEE 802.11-2016 19.3.11.7.5). Filled by ofdm_ldpc_plan, read-only afterwards. */
typedef struct {
    uint32_t n_pld;       /* SERVICE and PSDU bits: 16 + 8 * length. No tail bits with LDPC */
    uint32_t n_avbits;    /* coded bits on the air = soft values ofdm_ldpc_decode reads */
    uint32_t n_sym;       /* data symbols, the extra one (two with STBC) included; differs from the BCC count */
    uint32_t n_cw;        /* code words */
    uint32_t n_shrt;      /* shortened, punctured and repeated bits, over all code words */
    uint32_t n_punc;
    uint32_t n_rep;
    uint16_t cw_len;      /* 648, 1296 or 1944 */
    uint8_t  rate;        /* ofdm_ldpc_rate_t */
    uint8_t  extra;       /* 1 when the extra symbol was added. HT-SIG does not say so, the length implies it */
} ofdm_ldpc_plan_t;

/* psdu_bytes: the HT-SIG length. n_cbps: coded bits per symbol (52 at MCS 0 in 20 MHz). m_stbc: 2 with STBC, else 1.
 * Returns 0, or -1 for values no HT frame has. Any 16-bit length is accepted: compare n_sym and n_avbits with
 * the room for symbols and soft values before demodulating. */
int ofdm_ldpc_plan(uint32_t psdu_bytes, uint32_t n_cbps, unsigned rate, unsigned m_stbc, ofdm_ldpc_plan_t *plan);

typedef struct {
    uint32_t iters;       /* iterations over all code words tried */
    uint32_t cw_ok;       /* code words decoded before the end or the first failure */
} ofdm_ldpc_stats_t;

/* llr: n_avbits values in the order of the air (LDPC frames are not interleaved), positive for bit 1 as in
 * ofdm_viterbi.c, expected in -7..7; larger ones are cut to that. n_llr: how many there are.
 * out: n_pld bits, still scrambled, SERVICE first, first bit lowest in its byte; n_pld / 8 bytes.
 * max_iter: limit per code word. 0 only checks the hard decisions. st may be NULL.
 * Returns 0 when every code word fulfils its parity checks, 1 when one does not (decoding stops there, the
 * rest of out is zero), -1 when an argument is wrong (out is not touched). Keeps no state, allocates nothing and
 * needs about 20 KiB of stack. */
int ofdm_ldpc_decode(const ofdm_ldpc_plan_t *plan, const int8_t *llr, uint32_t n_llr,
                     uint8_t *out, uint32_t out_size, unsigned max_iter, ofdm_ldpc_stats_t *st);

#ifdef __cplusplus
}
#endif

#endif
