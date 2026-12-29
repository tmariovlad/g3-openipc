// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The request for a stream (iq_pack.h, CMD_IQ_STREAM_PACKED): a0 frames, a1 antenna mask, a2 samples per frame, a3 flags.
 * One antenna, or all four combined; a request for any other stream is refused before the radio is touched.
 */
#ifndef OIPC_STREAM_REQ_H
#define OIPC_STREAM_REQ_H

#include <stdint.h>
#include "iq_pack.h"
#include "../../include/oipc_radio_hook.h"

struct stream_req {
    uint32_t frames;
    uint32_t ant;           /* the antenna's bit, or all four */
    uint32_t four;          /* 1: all four, combined */
    uint32_t n;             /* samples of a whole frame */
    uint32_t frame_bytes;   /* its size, header and all: a multiple of 1024 */
    uint32_t flags;
};

/* 1 if the hook can send what is asked for */
static inline int stream_req_parse(struct stream_req *r, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    const uint32_t may = OIPC_HOOK_F_CACHED | OIPC_HOOK_F_HOLD | OIPC_HOOK_F_NCO_500K | OIPC_HOOK_F_WIDE_RF |
                         OIPC_HOOK_F_KEEP | OIPC_HOOK_F_CONTINUE | OIPC_HOOK_F_FOUR;
    if ((a3 & ~may) != OIPC_HOOK_F_STREAM) return 0;

    r->flags = a3;
    r->ant = a1 ? a1 : 0x04u;
    r->four = (a3 & OIPC_HOOK_F_FOUR) ? 1u : 0u;
    if (r->four) {
        if (r->ant != OIPC_HOOK_ANT_ALL || !(a3 & OIPC_HOOK_F_CACHED)) return 0;
    } else if (r->ant > 0x0fu || (r->ant & (r->ant - 1u)) != 0u) {
        return 0;
    }

    /* down to whole USB packets of 1024 bytes, but one at least */
    r->n = (a2 == 0u || a2 > OIPC_HOOK_FRAME_SAMPLES) ? OIPC_HOOK_FRAME_SAMPLES : a2;
    r->frame_bytes = (r->n * 2u + (uint32_t)sizeof(struct iqp_frame_hdr)) & ~1023u;
    if (r->frame_bytes == 0u) r->frame_bytes = 1024u;
    r->n = (r->frame_bytes - (uint32_t)sizeof(struct iqp_frame_hdr)) / 2u;

    /* the answer says the length of it all in 32 bits */
    r->frames = a0 ? a0 : 256u;
    return r->frames <= (0xffffffffu - (uint32_t)sizeof(struct iqp_stats)) / r->frame_bytes;
}

static inline uint32_t stream_req_bytes(const struct stream_req *r)
{
    return r->frames * r->frame_bytes + (uint32_t)sizeof(struct iqp_stats);
}

#endif /* OIPC_STREAM_REQ_H */
