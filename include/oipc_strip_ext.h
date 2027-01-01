/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The RTP header extension of pictures that come in strips. docs/strips.md describes it for the sender. It is frozen: other
 * receivers and senders are written against it, so another layout needs another version.
 *
 *    0                   1                   2                   3
 *    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
 *   |        0x5153 ("QS")          |          length = 4           |
 *   | version | count |  strip  |L|0|       packet of the strip     |
 *   |       picture number          |    rows of the whole picture  |
 *   |    first row of strip 0       |    first row of strip 1       |
 *   |    first row of strip 2       |    first row of strip 3       |
 */
#ifndef OIPC_STRIP_EXT_H
#define OIPC_STRIP_EXT_H

#include "oipc_strips.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OIPC_STRIP_EXT_ID 0x5153u
#define OIPC_STRIP_EXT_WORDS 4u
#define OIPC_STRIP_EXT_SIZE (4u + 4u * OIPC_STRIP_EXT_WORDS)
#define OIPC_STRIP_EXT_VERSION 1u
#define OIPC_STRIP_EXT_LAST 0x02u

struct oipc_strip_ext {
    int count;
    int strip;
    int last;         /* the last packet of this strip */
    uint16_t packet;  /* 0 for the strip's first packet */
    uint16_t picture; /* counts up by one a picture, and wraps */
    int rows;
    int top[OIPC_STRIPS_MAX];
};

/* `out` has OIPC_STRIP_EXT_SIZE bytes. It follows the 12 bytes of the RTP header, whose X bit (0x10 in the first) is set. */
static inline void oipc_strip_ext_write(uint8_t *out, const struct oipc_strip_ext *e)
{
    memset(out, 0, OIPC_STRIP_EXT_SIZE);
    out[0] = (uint8_t)(OIPC_STRIP_EXT_ID >> 8);
    out[1] = (uint8_t)(OIPC_STRIP_EXT_ID & 0xffu);
    out[3] = OIPC_STRIP_EXT_WORDS;
    out[4] = (uint8_t)(OIPC_STRIP_EXT_VERSION << 4 | (unsigned)e->count);
    out[5] = (uint8_t)((unsigned)e->strip << 4 | (e->last ? OIPC_STRIP_EXT_LAST : 0u));
    out[6] = (uint8_t)(e->packet >> 8);
    out[7] = (uint8_t)e->packet;
    out[8] = (uint8_t)(e->picture >> 8);
    out[9] = (uint8_t)e->picture;
    out[10] = (uint8_t)((unsigned)e->rows >> 8);
    out[11] = (uint8_t)e->rows;
    for (int k = 0; k < e->count; k++) {
        out[12 + 2 * k] = (uint8_t)((unsigned)e->top[k] >> 8);
        out[13 + 2 * k] = (uint8_t)e->top[k];
    }
}

/* 1: the packet has the extension; 0: it has none, or another one; -1: it has it, and it cannot be right. */
static inline int oipc_strip_ext_read(const uint8_t *pkt, size_t len, struct oipc_strip_ext *e)
{
    size_t at;
    const uint8_t *p;

    if (len < 12u || (pkt[0] & 0x10u) == 0u) {
        return 0;
    }
    at = 12u + 4u * (size_t)(pkt[0] & 15u);
    if (at + 4u > len) {
        return 0;
    }
    p = pkt + at;
    if (((unsigned)p[0] << 8 | p[1]) != OIPC_STRIP_EXT_ID || ((unsigned)p[2] << 8 | p[3]) != OIPC_STRIP_EXT_WORDS) {
        return 0;
    }
    if (at + OIPC_STRIP_EXT_SIZE > len || p[4] >> 4 != OIPC_STRIP_EXT_VERSION) {
        return -1;
    }
    e->count = p[4] & 15;
    e->strip = p[5] >> 4;
    e->last = (p[5] & OIPC_STRIP_EXT_LAST) != 0u;
    e->packet = (uint16_t)((unsigned)p[6] << 8 | p[7]);
    e->picture = (uint16_t)((unsigned)p[8] << 8 | p[9]);
    e->rows = (int)((unsigned)p[10] << 8 | p[11]);
    for (int k = 0; k < OIPC_STRIPS_MAX; k++) {
        e->top[k] = (int)((unsigned)p[12 + 2 * k] << 8 | p[13 + 2 * k]);
    }
    if (e->count < 1 || e->count > OIPC_STRIPS_MAX || e->strip >= e->count || e->top[0] != 0) {
        return -1;
    }
    for (int k = 1; k < e->count; k++) {
        if (e->top[k] <= e->top[k - 1] || e->top[k] >= e->rows) {
            return -1;
        }
    }
    return 1;
}

#endif /* OIPC_STRIP_EXT_H */
