/*
 * ofdm_internal.h — Internal structures, IEEE 802.11 tables, and stage entry points.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FALCON_OFDM_INTERNAL_H
#define FALCON_OFDM_INTERNAL_H

#include "ofdm_types.h"

#include <stdatomic.h>

struct ofdm_ant_shared {
    _Atomic int swap_pair;      /* set when the secondary rescued the primary */
};

#define OFDM_SYNC_PRE_SAMPLES   640u
#define OFDM_SQUELCH_BLOCK      64u
#define OFDM_FFT_N              64u
#define OFDM_CP_N               16u
#define OFDM_SYM_N              80u

/* Q15 fixed-point sin/cos table size (power of 2) */
#define OFDM_TRIG_LUT_N         1024u

/* Polyphase resampler 15.36 -> 10.00 MS/s = 125 / 192 */
#define OFDM_POLY_PHASES        125u
#define OFDM_POLY_TAPS          8u
#define OFDM_POLY_STRIDE        8u      /* 8 int8 taps per phase for packed 2x8 vdotq_s32 */

#define OFDM_MAX_DATA_SYMS      1264u   /* 4096 bytes at MCS 0 and the padding of two symbols */

#define OFDM_MCS_NONE           0xFFu

/* 16-QAM and up: more than one level on an axis */
static inline int ofdm_mcs_is_qam(uint8_t mcs)
{
    return mcs != OFDM_MCS_NONE && mcs >= 3u;
}

/* Tenths of a dB: above this SNR a bad frame is not put down to noise, so the retries that fight noise are left out.
 * 64-QAM needs 18 to 25 dB where the others are long safe. */
static inline int32_t ofdm_clean_snr_x10(uint8_t mcs)
{
    return mcs != OFDM_MCS_NONE && mcs >= 5u ? 300 : 190;
}

/* Fixed pre-allocated workspace inside ofdm_rx (zero per-packet malloc/free). */
struct ofdm_rx {
    ofdm_cfg_t         cfg;
    ofdm_stage_stats_t stats;
    int                ant_sel2;   /* secondary antenna 0..3, or -1 when single */
    int                defer_hdd;  /* diversity: skip Attempt-2 H_dd on primary retry */
    int                auto_pair_a1, auto_pair_a2, auto_pair_valid;

    /* Stage A ring pre-roll + active burst buffers (int8, 16B padded) */
    int8_t  pre_i[OFDM_PREROLL_RAW + 16];
    int8_t  pre_q[OFDM_PREROLL_RAW + 16];
    int8_t  pre_i2[OFDM_PREROLL_RAW + 16];
    int8_t  pre_q2[OFDM_PREROLL_RAW + 16];
    size_t  pre_pos;
    int     pre_filled;

    int8_t  burst_i[OFDM_MAX_BURST_RAW + 32];
    int8_t  burst_q[OFDM_MAX_BURST_RAW + 32];
    int8_t  burst_i2[OFDM_MAX_BURST_RAW + 32];
    int8_t  burst_q2[OFDM_MAX_BURST_RAW + 32];
    int8_t  burst_raw[OFDM_MAX_BURST_RAW * 8u + 32u];
    int8_t  scratch_i[OFDM_MAX_BURST_RAW + 32];
    int8_t  scratch_q[OFDM_MAX_BURST_RAW + 32];
    int8_t  pre_shift_i[OFDM_MAX_BURST_RAW + 32];
    int8_t  pre_shift_q[OFDM_MAX_BURST_RAW + 32];
    size_t  burst_len;
    int     in_burst;
    int     quiet_run;
    uint8_t burst_ant;
    uint8_t burst_ant2;
    uint32_t burst_peak_pwr;

    /* Smoothed CFO tracker for pre-resample LO centering (zero per-packet malloc) */
    int32_t  tracked_cfo_hz;
    int      have_tracked_cfo;
    uint32_t cfo_miss_streak;

    /* Last successful primary sync state, reused by the retry-only MRC fast path so it does
     * not re-resample or repeat the L-LTF timing/CFO search on bursts that already synced. */
    int      last_sync_valid;
    size_t   last_t_ltf1;
    size_t   last_sync_n;
    int32_t  last_inc_total_q22;
    int32_t  last_cfo_hz;
    int32_t  last_pre_shift_hz;
    int32_t  last_snr_db_x10;   /* post-equalization SNR estimate (tenths of dB) */
    uint8_t  last_mcs;          /* last decoded HT-SIG MCS, OFDM_MCS_NONE before the first */
    uint8_t  last_htsig_mcs;    /* HT-SIG MCS decoded in current burst (OFDM_MCS_NONE if none) */
    uint8_t  last_pa_compressed;/* 1 if interior burst kurtosis < 1.55 (PA saturation) */
    size_t   frame_end_10m;     /* where the frame ends by its headers, in resampled samples; 0 if not known */
    size_t   sync_hint;         /* first L-LTF symbol of the frame if already found, or 0 */
    int      header_only;       /* stop after the headers */
    uint8_t  used_pa_postdist;  /* 1 if current burst ran through PA post-distorter */
    float    last_kurtosis;     /* measured 4th-moment kurtosis E[|z|^4]/E[|z|^2]^2 */
    int      hdd_budget_disabled;   /* Tier 1+: shed H_dd & redundant 3rd fallback */
    int      retry_budget_disabled; /* Tier 2: skip MRC/2nd-ant retries */

    /* Idle fast-path raw tail: last <=256 IQ8X4 samples preceding the current feed call,
     * used to rebuild the exact 160-sample preroll and 192-sample STF history on a trigger. */
    int8_t   idle_tail[256u * 8u];
    size_t   idle_tail_n;
    uint32_t last_peak;     /* max |I|/|Q| observed on active antenna(s) recently */
    uint64_t clip_events;   /* blocks with near-full-scale samples (peak >= 120) */

    /* Adaptive noise floor (mean per-sample I^2+Q^2 in int8 units, Q8 fixed-point) */
    uint32_t noise_q8;
    uint32_t floor_min, floor_blocks; /* least power of a block, and the blocks seen, since the floor was last raised to it */
    int      noise_init;
    uint32_t sq_pwr_hist[4];
    int      sq_hist_pos;
    int8_t   sq_i_tmp[OFDM_SQUELCH_BLOCK * 4];
    int8_t   sq_q_tmp[OFDM_SQUELCH_BLOCK * 4];
    uint32_t sq_delay_valid;

    /* Stage B resampled 10.00 MS/s Q15 complex buffers (up to 4 antennas for MRC retry) */
    int16_t sig_re[OFDM_MAX_BURST_10M + 256];
    int16_t sig_im[OFDM_MAX_BURST_10M + 256];
    int16_t sig2_re[OFDM_MAX_BURST_10M + 256];
    int16_t sig2_im[OFDM_MAX_BURST_10M + 256];
    int16_t sig3_re[OFDM_MAX_BURST_10M + 256];
    int16_t sig3_im[OFDM_MAX_BURST_10M + 256];
    int16_t sig4_re[OFDM_MAX_BURST_10M + 256];
    int16_t sig4_im[OFDM_MAX_BURST_10M + 256];

    /* Stage C MRC retry workspace: combined Y*conj(H) per data tone in exact int32 */
    int32_t mrc_re[OFDM_MAX_DATA_SYMS][56];
    int32_t mrc_im[OFDM_MAX_DATA_SYMS][56];
    /* Per-antenna cached FFT data tones from Pass 1 so mrc_hdd_refine runs zero FFTs. */
    int16_t mrc_fft_re[4][OFDM_MAX_DATA_SYMS][56];
    int16_t mrc_fft_im[4][OFDM_MAX_DATA_SYMS][56];
    /* Per-tone effective combined channel power of the MRC weights (for 16-QAM bounds). */
    double  mrc_tone_p[64];

    /* Stage C channel estimates & FFT scratch */
    int16_t h_re[OFDM_FFT_N];
    int16_t h_im[OFDM_FFT_N];
    int16_t h2_re[OFDM_FFT_N];
    int16_t h2_im[OFDM_FFT_N];
    int16_t fft_re[OFDM_FFT_N];
    int16_t fft_im[OFDM_FFT_N];
    int32_t ltf_corr[512];

    /* Stage C packed data-symbol workspace for 2-pass pilot smoothing + DD H update */
    int16_t sym_re[OFDM_MAX_DATA_SYMS][56];
    int16_t sym_im[OFDM_MAX_DATA_SYMS][56];
    float   pil_th0[OFDM_MAX_DATA_SYMS];
    float   pil_th1[OFDM_MAX_DATA_SYMS];
    float   pil_k[OFDM_MAX_DATA_SYMS];   /* the tone pil_th0 belongs to */
    float   pil_th0_sm[OFDM_MAX_DATA_SYMS];
    int8_t  win_shift[OFDM_MAX_DATA_SYMS]; /* samples the FFT window of a symbol was moved to follow the sender's clock */

    /* Stage C -> D soft LLRs (signed 4-bit in [-7..+7]) */
    int8_t  llrs[OFDM_MAX_CODED_BITS];
    int8_t  depunc_llrs[OFDM_MAX_INFO_BITS * 2 + 128];

    /* Stage D Viterbi traceback table (1 bit per state x 64 states = uint64_t) */
    uint64_t vit_dec[OFDM_MAX_INFO_BITS + 64];
    uint8_t  info_bits[OFDM_MAX_INFO_BITS + 64];
    uint8_t  psdu[OFDM_MAX_PSDU_BYTES + 16];
    uint8_t  psdu_bak[OFDM_MAX_PSDU_BYTES + 16];
};

/* Rates of the two codes; the numbers are those of ofdm_ldpc.h */
typedef enum {
    OFDM_RATE_12 = 0,
    OFDM_RATE_23 = 1,
    OFDM_RATE_34 = 2,
    OFDM_RATE_56 = 3,
} ofdm_code_rate_t;

/* Shared read-only tables (ofdm_tables.c) */
extern const int8_t  g_ofdm_lltf_freq[64];
extern const int8_t  g_ofdm_htltf_freq[64];
extern const int8_t  g_ofdm_pilot_pol[127];
extern const int8_t  g_ofdm_ht_psi[4][4];
extern const int8_t  g_ofdm_stbc_psi[2][4];
extern const int8_t  g_ofdm_pilot_idx[4];
extern const int8_t  g_ofdm_data_idx_48[48];
extern const int8_t  g_ofdm_data_idx_52[52];
void ofdm_tables_init(void);
/* Channels of short echoes: row 0 is constant over the 56 HT tones (-28 first, no DC), rows 2d-1 and 2d add what a delay of
 * d samples either way adds. Orthonormal. */
#define OFDM_ECHO_BASIS 27u
const float  (*ofdm_tbl_echo_basis(void))[56];
const int8_t  *ofdm_tbl_lltf_td_re(void);
const int8_t  *ofdm_tbl_lltf_td_im(void);
const int16_t *ofdm_tbl_lltf_td_re_s16(void);
const int16_t *ofdm_tbl_lltf_td_im_s16(void);
const uint8_t *ofdm_tbl_deint_48(void);
const uint8_t *ofdm_tbl_deint_96(void);
const uint8_t *ofdm_tbl_deint_52(void);  /* positions of the real parts among 52 pairs */
const uint8_t *ofdm_tbl_deint_104(void);
const uint8_t *ofdm_tbl_deint_208(void);
const uint16_t *ofdm_tbl_deint_312(void);
const int16_t *ofdm_tbl_sin_q15(void);
const int16_t *ofdm_tbl_cos_q15(void);
const int16_t *ofdm_tbl_tw64_re(void);
const int16_t *ofdm_tbl_tw64_im(void);
uint8_t ofdm_htsig_crc8(const uint8_t *bits, size_t n_bits);
uint64_t ofdm_now_ns(void);

/* Stage B (ofdm_resample.c) */
void ofdm_resample_init(void);
size_t ofdm_resample_1536_to_1000(const int8_t *i_raw, const int8_t *q_raw, size_t n_raw,
                                  int16_t *out_re, int16_t *out_im, size_t max_out);

/* Stage C (ofdm_fft_eq.c) */
#define OFDM_MRC_MAX_ANTS 4u

/* Resampled 10 MS/s Q15 burst views for coherent multi-antenna MRC (LO-synchronized). */
typedef struct {
    int16_t  *re[OFDM_MRC_MAX_ANTS];
    int16_t  *im[OFDM_MRC_MAX_ANTS];
    size_t    n[OFDM_MRC_MAX_ANTS];
    uint8_t   ant_id[OFDM_MRC_MAX_ANTS];
    uint8_t   n_ants;
    /* When pre_synced!=0 all buffers are already derotated by the common CFO and t_ltf1 is
     * the primary's validated L-LTF1 position (skip STF/LTF search + derotation). */
    int       pre_synced;
    size_t    synced_t_ltf1;
} ofdm_mrc_sig_t;

void ofdm_fft64_q15(int16_t re[64], int16_t im[64]);
void ofdm_nco_derotate_q15(const int16_t *in_re, const int16_t *in_im,
                           int16_t *out_re, int16_t *out_im, size_t n,
                           int32_t phase_q22, int32_t inc_q22);
int ofdm_sync_and_demod(ofdm_rx_t *rx, size_t n_10m, ofdm_pkt_meta_t *meta);
/* Joint sync/CFO/channel-estimation + noise-weighted coherent per-subcarrier MRC.
 * Derotates sigs->re/im in place. Returns 0 when a PSDU decoded (FCS checked by caller). */
int ofdm_sync_and_demod_mrc(ofdm_rx_t *rx, const ofdm_mrc_sig_t *sigs,
                            ofdm_pkt_meta_t *meta);

/* Stage D (ofdm_viterbi.c) */
void ofdm_viterbi_decode_r12(const int8_t *llrs, size_t n_info_bits,
                             uint64_t *dec_buf, uint8_t *out_bits, int tail_zero);
int  ofdm_viterbi_decode_r12_ex(const int8_t *llrs, size_t n_info_bits,
                                uint64_t *dec_buf, uint8_t *out_bits, int tail_zero);
void ofdm_viterbi_decode_r34(const int8_t *llrs, size_t n_coded_bits,
                             size_t n_info_bits, int8_t *depunc_buf,
                             uint64_t *dec_buf, uint8_t *out_bits);
int  ofdm_viterbi_decode_r34_ex(const int8_t *llrs, size_t n_coded_bits,
                                size_t n_info_bits, uint64_t *dec_buf,
                                uint8_t *out_bits);
/* Within 1e-6 rad of atan2f; called for every symbol. */
float ofdm_atan2f(float y, float x);
int  ofdm_descramble_and_pack(const uint8_t *info_bits, size_t psdu_len,
                              uint8_t *psdu_out, uint8_t *seed_out);

/* The same for SERVICE and PSDU as bytes, first bit lowest */
int  ofdm_descramble_packed(const uint8_t *in, size_t psdu_len, uint8_t *psdu_out, uint8_t *seed_out);

#endif /* FALCON_OFDM_INTERNAL_H */
