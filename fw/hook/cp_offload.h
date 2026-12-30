// SPDX-License-Identifier: MIT
/*
 * What the radio's application core and its second Cortex-M7 agree on: one page of RAM neither of them caches.
 *
 * Copied from fw/hook/cp_offload.h of https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4). Changed: one kind of
 * job is left, with weights for each part of a frame, and a job says where in the ring, not an address: any request can write
 * to this page, and what comes from it must not choose where the second core writes.
 */
#ifndef OIPC_CP_OFFLOAD_H
#define OIPC_CP_OFFLOAD_H

#include <stdint.h>
#include "ap_mrc4.h"
#include "g3_fw.h"
#include "../../include/oipc_radio_hook.h"

#define CP_CTRL_MAGIC        0x31485043u   /* "CPH1" */
#define CP_READY_MAGIC       0x59445243u   /* "CRDY" */
#define CP_RING_LEN          0xb4000u      /* the capture ring at PK_RING_BASE */

#define CP_OP_NOP            0u            /* only answer */
#define CP_OP_MRC4           1u            /* a frame's samples from first on, n of them, to G3_CP_OUT */

typedef struct {
    /* the second core writes these */
    volatile uint32_t cp_ready;            /* +0x00: CP_READY_MAGIC once its hook runs; the loader clears it */
    volatile uint32_t cp_heartbeat;        /* +0x04 */
    volatile uint32_t done_seq;            /* +0x08: the last job done */
    volatile uint32_t last_cycles;         /* +0x0c: what it took, in core cycles */
    volatile uint32_t rsv_cp[12];

    /* the application core writes these */
    volatile uint32_t magic;               /* +0x40: CP_CTRL_MAGIC */
    volatile uint32_t req_seq;             /* +0x44: another number than done_seq starts a job */
    volatile uint32_t op;                  /* +0x48: CP_OP_* */
    volatile uint32_t rd;                  /* +0x4c: the ring's byte where the frame begins: a multiple of 16 */
    volatile uint32_t first;               /* +0x50 */
    volatile uint32_t n;                   /* +0x54: even */
    volatile uint32_t shift;               /* +0x58 */
    volatile uint32_t active;              /* +0x5c: 1 while more jobs are coming: do not sleep */
    volatile uint32_t segs;                /* +0x60: the frame's parts */
    volatile ap_mrc4_seg_t seg[AP_MRC4_SEGS];   /* +0x64 */
} cp_ctrl_t;

/* A job, copied from the page before it is looked at */
typedef struct {
    uint32_t rd, first, n, shift, segs;
    ap_mrc4_seg_t seg[AP_MRC4_SEGS];
} cp_job_t;

/* A job the second core may do: inside the ring, inside the frame, and every sample has weights, whatever the page says */
static inline int cp_job_ok(const cp_job_t *j)
{
    if (j->rd >= CP_RING_LEN || (j->rd & 15u) || j->n == 0u || (j->n & 1u) || (j->first & 1u) || j->n > OIPC_HOOK_FRAME_SAMPLES ||
        j->first > OIPC_HOOK_FRAME_SAMPLES - j->n || j->segs == 0u || j->segs > AP_MRC4_SEGS) return 0;
    for (uint32_t i = 0u; i < j->segs; i++) if (j->seg[i].end & 1u) return 0;
    return j->seg[j->segs - 1u].end >= j->first + j->n;
}

#endif /* OIPC_CP_OFFLOAD_H */
