/*
 * ofdm_types.h — Public API for Falcon's zero-alloc-per-packet 10 MHz OFDM demodulator.
 *
 * Targets 4x ARM Cortex-A55 @ 1.20 GHz (ARMv8.2-A: asimddp SDOT + asimdrdm SQRDMLAH)
 * with clean portable C11 fallbacks on x86_64 hosts. Supports:
 *   - Half-clocked 10 MHz 802.11n HT-MF with one spatial stream, MCS 0 to 7 (52 data tones, 3.25 to 32.5 Mbps with the long
 *     guard interval), BCC or LDPC, with or without STBC, long or short guard interval, PSDUs up to 4096 bytes
 *   - The same at 20 MHz, sampled at twice the rate: the samples are the same
 *   - Legacy 10 MHz 802.11a QPSK 3/4 (48 data tones, QPSK 3/4, 40 us preamble, 9.00 Mbps)
 * Diversity mode (OFDM_ANT_AUTO / fixed pair on IQ8X4) decodes the primary antenna first and
 * on FCS failure retries with noise-weighted coherent per-subcarrier MRC across both antennas.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FALCON_OFDM_TYPES_H
#define FALCON_OFDM_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OFDM_SAMPLE_RATE_IN     15360000u /* of a 10 MHz channel; all constants of the decoder belong to it */
#define OFDM_SAMPLE_RATE_10M    10000000u

#define OFDM_ANT_BEST           (-1)   /* highest-AC-energy antenna, locked per burst */
#define OFDM_ANT_AUTO           (-2)   /* lock-scored top-2 pair, retry-only coherent 2-ant MRC */

#define OFDM_MAX_BURST_RAW      163840u /* 10.7 ms @ 15.36 MS/s: 4096 bytes at MCS 0 need 10.2 ms and the noise before and after it */
#define OFDM_MAX_BURST_10M      106752u /* the same time @ 10.00 MS/s */
#define OFDM_PREROLL_RAW        160u    /* ~10.4 us pre-trigger margin */
#define OFDM_MAX_PSDU_BYTES     4096u   /* wfb-ng packets end at 4045 bytes and the checksum */
#define OFDM_MAX_CODED_BITS     66560u  /* 4096 bytes at rate 1/2 and the padding of two symbols */
#define OFDM_MAX_INFO_BITS      33536u

/* 802.11a L-SIG 4-bit RATE for QPSK 3/4 (9 Mbps at 10 MHz, 18 Mbps at 20 MHz); legacy 10 MHz demod accepts this only. */
#define OFDM_LSIG_RATE_QPSK_34  0x0Eu

typedef enum {
    OFDM_PHY_AUTO  = 0,
    OFDM_PHY_HT10  = 1,
    OFDM_PHY_11A10 = 2,
} ofdm_phy_mode_t;

typedef enum {
    OFDM_DET_NONE  = 0,
    OFDM_DET_HT10  = 1,
    OFDM_DET_11A10 = 2,
} ofdm_det_phy_t;

typedef struct {
    ofdm_det_phy_t phy;
    uint8_t        mcs_or_rate;   /* HT: MCS index; 11a: 4-bit L-SIG RATE (0x0E = QPSK 3/4) */
    uint16_t       psdu_len;      /* decoded PSDU byte count (incl. 24B MAC hdr + 4B FCS) */
    uint8_t        scrambler_seed;
    uint8_t        ant_used;
    uint8_t        mac_matched;   /* unused (always 0); kept for ABI layout */
    int32_t        cfo_hz;        /* estimated carrier frequency offset in Hz */
    int32_t        snr_db_x10;    /* rough SNR estimate in tenths of dB */
} ofdm_pkt_meta_t;

/* Called once for each frame with a good checksum, in the order they were on the air, on the thread that called the decoder;
 * a burst can hold several. psdu and meta are valid only during the call. */
typedef void (*ofdm_mpdu_cb)(const uint8_t *psdu, size_t len,
                             const ofdm_pkt_meta_t *meta, void *user);
typedef void (*ofdm_burst2_cb)(const int8_t *i1, const int8_t *q1,
                               const int8_t *i2, const int8_t *q2,
                               size_t n_raw, uint8_t ant1, uint8_t ant2, void *user);
typedef void (*ofdm_burst4_cb)(const int8_t *i1, const int8_t *q1,
                               const int8_t *raw_iq8x4, size_t n_raw,
                               uint8_t ant1, uint8_t ant2, void *user);

/* Shared lock-score table for OFDM_ANT_AUTO diversity (safe to share between the
 * squelch thread and OFDM worker threads). */
typedef struct ofdm_ant_shared ofdm_ant_shared_t;

typedef struct {
    ofdm_phy_mode_t phy_mode;     /* OFDM_PHY_AUTO / HT10 / 11A10 */
    int             ant_sel;      /* 0..3, OFDM_ANT_BEST (-1), or OFDM_ANT_AUTO (-2) */
    int             mac_filter;   /* ignored; all FCS-valid MPDUs are delivered */
    ofdm_mpdu_cb    on_mpdu;
    void           *user;
    ofdm_ant_shared_t *ant_shared; /* optional OFDM_ANT_AUTO lock-score table */
    int           (*load_tier)(void *user); /* optional: the tier for ofdm_rx_set_retry_tier, asked before each further
                                             * frame of a burst */
    uint32_t        sample_rate;  /* of the input, 0 = OFDM_SAMPLE_RATE_IN. A 20 MHz channel at 30720000 has the same samples
                                   * and is decoded alike; this only makes the frequency in cfo_hz the real one */
} ofdm_cfg_t;

typedef struct {
    uint64_t samples_in;
    uint64_t bursts_detected;
    uint64_t bursts_overflow;
    uint64_t sync_fail;
    uint64_t lsig_ok;
    uint64_t lsig_fail;
    uint64_t htsig_ok;
    uint64_t htsig_fail;
    uint64_t ht_stbc, ht_ldpc, ht_sgi; /* frames sent that way */
    uint64_t ht_wide;       /* refused: 40 MHz, of which the radio delivers at most 33 */
    uint64_t ht_streams;    /* refused: more than one spatial stream, or extension streams */
    uint64_t ht_aggregate;  /* refused: several packets in one frame (A-MPDU) */
    uint64_t pkts_ht10;
    uint64_t pkts_11a10;
    uint64_t pkts_decoded;
    uint64_t pkts_mac_ok;
    uint64_t pkts_mac_drop;
    uint64_t service_bad;
    uint64_t fcs_ok;
    uint64_t fcs_bad;
    uint64_t fcs_bad_salvaged; /* unused (Falcon salvage removed); always zero */
    uint64_t hdd_retries;
    uint64_t hdd_skipped;    /* H_dd 2nd-pass decodes skipped by CPU-load guard */
    uint64_t clip_events;    /* squelch blocks observing near-full-scale I/Q (peak >= 120) */
    uint64_t ant_retries;   /* retry-only 2nd-antenna decode attempts */
    uint64_t ant_recovered; /* bursts rescued by the retry antenna path */
    uint64_t mrc_retries;   /* retry-only coherent 2-antenna MRC attempts */
    uint64_t mrc_recovered; /* bursts rescued by coherent MRC */
    uint64_t mrc_fast_retries;   /* MRC retries that reused the primary sync state */
    uint64_t mrc_hdd_recovered;  /* MRC recoveries that came from the H_dd attempt 2 */
    uint64_t mrc_skipped;        /* MRC/diversity retries skipped by CPU-load guard */

    uint64_t ns_squelch;
    uint64_t ns_resample;
    uint64_t ns_fft_eq;
    uint64_t ns_viterbi;
    uint64_t ns_mac;
} ofdm_stage_stats_t;

typedef struct ofdm_rx ofdm_rx_t;

ofdm_rx_t *ofdm_rx_create(const ofdm_cfg_t *cfg);
void       ofdm_rx_destroy(ofdm_rx_t *rx);
void       ofdm_rx_reset(ofdm_rx_t *rx);
void       ofdm_rx_set_ant(ofdm_rx_t *rx, int ant_sel);
void       ofdm_rx_set_retry_budget(ofdm_rx_t *rx, int allow_retry);
/* Tiered CPU-load guard:
 *   0 = full quality (coherent MRC + H_dd + secondary fallback)
 *   1 = shed H_dd & redundant 3rd fallback while keeping coherent MRC active
 *   2 = primary-only (skip MRC, secondary, and H_dd retries) */
void       ofdm_rx_set_retry_tier(ofdm_rx_t *rx, int tier);

/* Feed raw interleaved samples at 15.36 MS/s (IQ8X4: fmt=4, 8B/samp; IQ8: fmt=1, 2B/samp). */
void       ofdm_rx_feed(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples, uint8_t fmt);

/* Flush any in-progress burst at end of stream. */
void       ofdm_rx_flush(ofdm_rx_t *rx);

const ofdm_stage_stats_t *ofdm_rx_stats(const ofdm_rx_t *rx);
/* How much higher the sender's carrier is than what the radio is tuned to, smoothed; 0 while not known. */
int32_t    ofdm_rx_cfo_hz(const ofdm_rx_t *rx);

/* Standalone Stage B+C+D+E burst decoder (zero allocations; used by multi-thread benchmark). */
int ofdm_rx_decode_burst(ofdm_rx_t *rx, const int8_t *i_raw, const int8_t *q_raw,
                         size_t n_raw, uint8_t ant_used);
/* Decode primary antenna; only if it fails FCS/sync retry with noise-weighted coherent
 * per-subcarrier MRC across both captured antennas (falls back to secondary-only if MRC
 * fails to decode at all, preserving prior single-antenna diversity recovery). */
int ofdm_rx_decode_burst_div(ofdm_rx_t *rx,
                             const int8_t *i1, const int8_t *q1,
                             const int8_t *i2, const int8_t *q2,
                             size_t n_raw, uint8_t ant1, uint8_t ant2);
/* Decode primary antenna (i1/q1); only on failure extract remaining non-clipping antennas
 * from raw_iq8x4 and run retry-only coherent 2..4-antenna MRC (zero extra cost on clean bursts). */
int ofdm_rx_decode_burst_div4(ofdm_rx_t *rx,
                              const int8_t *i1, const int8_t *q1,
                              const int8_t *raw_iq8x4, size_t n_raw,
                              uint8_t ant1, uint8_t ant2);

/* Explicit fixed primary/secondary pair (set_ant clears the secondary). */
void ofdm_rx_set_ants(ofdm_rx_t *rx, int ant_primary, int ant_secondary);
int  ofdm_rx_get_ants(const ofdm_rx_t *rx, int *ant_primary, int *ant_secondary);
/* 1 when fmt carries 4 antennas and a diversity pair/auto mode is active. */
int  ofdm_rx_dual_enabled(const ofdm_rx_t *rx, uint8_t fmt);

ofdm_ant_shared_t *ofdm_ant_shared_create(void);
void ofdm_ant_shared_destroy(ofdm_ant_shared_t *s);

/* Standalone Stage A burst extractor for multi-thread benchmark dispatch. */
typedef void (*ofdm_burst_cb)(const int8_t *i_raw, const int8_t *q_raw,
                              size_t n_raw, uint8_t ant_used, void *user);

void ofdm_squelch_feed_cb(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                          uint8_t fmt, ofdm_burst_cb cb, void *user);
void ofdm_squelch_flush_cb(ofdm_rx_t *rx, ofdm_burst_cb cb, void *user);
void ofdm_squelch_feed_div_cb(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                              uint8_t fmt, ofdm_burst2_cb cb, void *user);
void ofdm_squelch_flush_div_cb(ofdm_rx_t *rx, ofdm_burst2_cb cb, void *user);
void ofdm_squelch_feed_div4_cb(ofdm_rx_t *rx, const int8_t *samples, size_t n_samples,
                               uint8_t fmt, ofdm_burst4_cb cb, void *user);
void ofdm_squelch_flush_div4_cb(ofdm_rx_t *rx, ofdm_burst4_cb cb, void *user);

/* Utility: IEEE 802.11 CRC-32 FCS verification (returns 1 if valid). */
int ofdm_check_fcs32(const uint8_t *psdu, size_t len);

/* Utility: add stage stats b into a. */
void ofdm_stats_merge(ofdm_stage_stats_t *dst, const ofdm_stage_stats_t *src);

#ifdef __cplusplus
}
#endif
#endif /* FALCON_OFDM_TYPES_H */
