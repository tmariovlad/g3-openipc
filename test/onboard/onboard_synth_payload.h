/*
 * onboard_synth_payload.h — Verify PSDU bodies from tools/onboard_ofdm_forensics.py --synth.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef ONBOARD_SYNTH_PAYLOAD_H
#define ONBOARD_SYNTH_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

/* 24-byte QoS-null style MAC header + payload + 4-byte FCS; payload is
 * bytes((seq * 17 + j) & 0xFF for j in range(payload_len)) after the header. */
static inline unsigned onboard_synth_seq_num(const uint8_t *psdu, size_t len)
{
    if (!psdu || len < 24u) return 0x1000u;
    return (((unsigned)psdu[22] | ((unsigned)psdu[23] << 8)) >> 4) & 0x0fffu;
}

static inline int onboard_synth_payload_ok(const uint8_t *psdu, size_t len)
{
    if (!psdu || len < 28u) return 0;
    unsigned seq = onboard_synth_seq_num(psdu, len);
    seq &= 0x0fffu;
    size_t pay_len = len - 28u;
    for (size_t j = 0; j < pay_len; j++) {
        uint8_t want = (uint8_t)((seq * 17u + (unsigned)j) & 0xffu);
        if (psdu[24u + j] != want) return 0;
    }
    return 1;
}

#endif /* ONBOARD_SYNTH_PAYLOAD_H */