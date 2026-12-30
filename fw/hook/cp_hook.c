// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The second core's part of the four-antenna stream: it combines the second half of each frame with the weights the
 * application core found, while that one does the first half. Both halves with the same code (ap_mrc4.h).
 *
 * It takes the place of the idle loop of the radio's second Cortex-M7: the loader puts it into free instruction RAM and
 * changes the loop's one word into a jump. DJI's own tasks there run on; restarting the radio brings the firmware back.
 *
 * Copied from fw/hook/cp_hook.c of https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4). Changed: the jobs that
 * resample to 27 MS/s and the parts for the Goggles N3 are gone, the samples come out as 8 bits at the ring's rate, and
 * a job is checked before it is done. The windows, the order of the cache's operations and the waiting are as they were.
 */
#include <stdint.h>
#include "g3_cpu.h"
#include "cp_offload.h"
#include "ap_mrc4.h"

#define CP_MPU_RNR       0xe000ed98u
#define CP_MPU_RBAR      0xe000ed9cu
#define CP_MPU_RASR      0xe000eda0u
#define CP_SCB_DCCISW    0xe000ef74u
#define CP_DEMCR         0xe000edfcu
#define CP_DWT_CTRL      0xe0001000u
#define CP_DWT_CYCCNT    0xe0001004u
#define CP_DWT_LAR       0xe0001fb0u
#define CP_SPINS         200000u    /* some milliseconds without a job before it sleeps until the next interrupt */

static uint32_t g_cp_done, g_cp_idle;
static cp_job_t g_cp_job;       /* not on the stack: it is DJI's, and we do not know its size */

/* Write back and empty the whole data cache: 8 KiB, 64 sets of 4 ways */
COLD static void cp_dcache_flush(void)
{
    cpu_dsb();
    for (uint32_t w = 0u; w < 4u; w++)
        for (uint32_t s = 0u; s < 64u; s++) REG32(CP_SCB_DCCISW) = w << 30 | s << 5;
    cpu_dsb(); cpu_isb();
}

/* The ring in the cache for the time of a job only: the capture engine writes it without the cache knowing */
COLD static void cp_ring_window(int on)
{
    REG32(CP_MPU_RNR) = 10u;
    if (on) {
        REG32(CP_MPU_RBAR) = G3_RING_WIN_BASE | 0x10u | 10u;
        REG32(CP_MPU_RASR) = G3_CP_RING_RASR;
    } else {
        REG32(CP_MPU_RASR) = 0u;
    }
    cpu_dsb(); cpu_isb();
}

COLD static void cp_start(cp_ctrl_t *c)
{
    cp_dcache_flush();
    cp_ring_window(0);
    REG32(CP_MPU_RNR)  = 12u;                       /* the frame and this program's data: cached */
    REG32(CP_MPU_RBAR) = G3_CP_LK_BASE | 0x10u | 12u;
    REG32(CP_MPU_RASR) = G3_CP_LK_RASR;
    REG32(CP_MPU_RNR)  = 13u;                       /* the page both cores write: not. The higher number wins */
    REG32(CP_MPU_RBAR) = G3_CP_CTRL | 0x10u | 13u;
    REG32(CP_MPU_RASR) = G3_CP_CTRL_RASR;
    cpu_dsb(); cpu_isb();

    REG32(CP_DEMCR)    |= 1u << 24;                 /* the cycle counter */
    REG32(CP_DWT_LAR)   = 0xc5acce55u;
    REG32(CP_DWT_CTRL) |= 1u;

    /* the RAM keeps its contents over a restart: no job of the time before */
    c->magic = 0u;
    c->req_seq = c->done_seq = 0u;
    c->last_cycles = c->cp_heartbeat = 0u;
    g_cp_done = g_cp_idle = 0u;
    cpu_dsb();
    c->cp_ready = CP_READY_MAGIC;
}

/* One look at the page. 0: nothing to do, and none expected soon */
static int cp_step(cp_ctrl_t *c)
{
    if (c->magic == CP_CTRL_MAGIC) {
        const uint32_t req = c->req_seq;
        if (req != g_cp_done) {
            cpu_dsb();
            const uint32_t t0 = REG32(CP_DWT_CYCCNT);
            cp_job_t *const j = &g_cp_job;
            j->rd = c->rd; j->first = c->first; j->n = c->n; j->shift = c->shift; j->segs = c->segs;
            for (uint32_t i = 0u; i < AP_MRC4_SEGS; i++) {
                j->seg[i].end = c->seg[i].end;
                for (uint32_t k = 0u; k < 6u; k++) j->seg[i].w[k] = c->seg[i].w[k];
            }
            if (c->op == CP_OP_MRC4 && cp_job_ok(j)) {
                cp_ring_window(1);
                ap_mrc4_iq88_ring(j->seg, j->shift, (const uint32_t *)(uintptr_t)PK_RING_BASE, CP_RING_LEN, j->rd, j->first,
                                  j->n, (uint8_t *)(uintptr_t)G3_CP_OUT);
                cp_ring_window(0);
                cp_dcache_flush();                  /* the samples out to where the other core reads them */
            }
            c->last_cycles = REG32(CP_DWT_CYCCNT) - t0;
            c->cp_heartbeat++;
            cpu_dsb();
            g_cp_done = req;
            c->done_seq = req;
            g_cp_idle = 0u;
            return 1;
        }
        if (c->active && g_cp_idle < CP_SPINS) {
            g_cp_idle++;
            cpu_nop();
            return 1;
        }
    }
    c->cp_heartbeat++;
    g_cp_idle = 0u;
    return 0;
}

__attribute__((section(".text.entry"), noreturn, used)) void cp_hook_idle(void)
{
    cp_ctrl_t *const c = (cp_ctrl_t *)(uintptr_t)G3_CP_CTRL;
    cp_start(c);
    for (;;) if (!cp_step(c)) cpu_wfi();
}
