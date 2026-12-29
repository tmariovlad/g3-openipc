/*
 * fiq1.h — FIQ1 binary container header for raw Sparrow2 / synthetic I/Q captures.
 *
 * Fixed 64-byte little-endian header followed immediately by raw interleaved samples:
 *   fmt == FIQ1_FMT_IQ8X4 (4): 8 bytes/sample [I0, Q0, I1, Q1, I2, Q2, I3, Q3] int8
 *   fmt == FIQ1_FMT_IQ8   (1): 2 bytes/sample [I0, Q0] int8
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FALCON_FIQ1_H
#define FALCON_FIQ1_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FIQ1_MAGIC          0x31514946u /* "FIQ1" little-endian */
#define FIQ1_VERSION        1u
#define FIQ1_HDR_SIZE       64u

#define FIQ1_FMT_IQ8        1u
#define FIQ1_FMT_IQ8X4      4u          /* matches IQP_FMT_IQ8X4 */

#define FIQ1_FLAG_SYNTH     0x01u
#define FIQ1_FLAG_HT10      0x02u
#define FIQ1_FLAG_11A10     0x04u

#define FIQ1_RATE_SPARROW2  15360000u

typedef struct {
    uint32_t magic;          /* +0x00: FIQ1_MAGIC */
    uint16_t version;        /* +0x04: FIQ1_VERSION */
    uint16_t hdr_size;       /* +0x06: FIQ1_HDR_SIZE (64) */
    uint32_t sample_rate_hz; /* +0x08: 15360000 */
    uint32_t center_freq_mhz;/* +0x0c: 5745 (ch 149) */
    uint8_t  bw_code;        /* +0x10: 4 (10 MHz) or 5 (20 MHz) */
    uint8_t  fmt;            /* +0x11: FIQ1_FMT_IQ8 or FIQ1_FMT_IQ8X4 */
    uint8_t  ant_mask;       /* +0x12: 0x0f for 4-ant, bitmask for 1-ant */
    uint8_t  flags;          /* +0x13: FIQ1_FLAG_* */
    int32_t  gain_db;        /* +0x14: manual gain in dB */
    uint64_t total_samples;  /* +0x18: complex sample ticks written */
    uint64_t lost_samples;   /* +0x20: ring overruns / reader drops */
    uint64_t paused_samples; /* +0x28: Sparrow2 pauses */
    uint64_t capture_unix_s; /* +0x30: UTC epoch seconds at capture start */
    uint8_t  reserved[8];    /* +0x38: zero */
} fiq1_hdr_t;

_Static_assert(sizeof(fiq1_hdr_t) == FIQ1_HDR_SIZE, "fiq1_hdr_t must be 64 bytes");

static inline void fiq1_hdr_init(fiq1_hdr_t *h, uint32_t sample_rate_hz,
                                 uint32_t center_freq_mhz, uint8_t bw_code,
                                 uint8_t fmt, uint8_t ant_mask, int32_t gain_db)
{
    memset(h, 0, sizeof(*h));
    h->magic = FIQ1_MAGIC;
    h->version = FIQ1_VERSION;
    h->hdr_size = FIQ1_HDR_SIZE;
    h->sample_rate_hz = sample_rate_hz;
    h->center_freq_mhz = center_freq_mhz;
    h->bw_code = bw_code;
    h->fmt = fmt;
    h->ant_mask = ant_mask;
    h->gain_db = gain_db;
}

static inline size_t fiq1_bytes_per_sample(uint8_t fmt)
{
    if (fmt == FIQ1_FMT_IQ8X4) return 8u;
    if (fmt == FIQ1_FMT_IQ8) return 2u;
    return 0u;
}

static inline int fiq1_hdr_validate(const fiq1_hdr_t *h)
{
    if (!h) return -1;
    if (h->magic != FIQ1_MAGIC) return -1;
    if (h->version != FIQ1_VERSION || h->hdr_size != FIQ1_HDR_SIZE) return -1;
    if (h->sample_rate_hz < 1000000u || h->sample_rate_hz > 40000000u) return -1;
    if (fiq1_bytes_per_sample(h->fmt) == 0u) return -1;
    if (h->bw_code != 4u && h->bw_code != 5u && h->bw_code != 0u) return -1;
    return 0;
}

#ifdef __cplusplus
}
#endif
#endif /* FALCON_FIQ1_H */
