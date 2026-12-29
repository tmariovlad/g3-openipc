// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * A radio for fw/hook/hook.c to run on: takes the place of g3_cpu.h. It has a clock, the capture engine that fills the ring
 * from the moment it is armed, the words of L1C the hook looks at, a USB device that takes time, and a memory of which
 * registers were touched. It is as good as our understanding of the radio, no better.
 *
 * The RAM the hook addresses is real memory at the same addresses; everything else is a register.
 */
#ifndef OIPC_G3_CPU_H
#define OIPC_G3_CPU_H

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "g3_fw.h"

#define SIM_CPT       620000u           /* core cycles of a millisecond */
#define SIM_SUBFRAME  245760u           /* ring bytes the engine writes in one, at 20 MHz */
#define SIM_RING      0x732f8000u
#define SIM_RING_LEN  (3u * SIM_SUBFRAME)

static struct {
    uint64_t t;                         /* core cycles since the start */
    uint32_t base;                      /* the capture engine's registers */
    int      running;
    uint64_t armed_at, written;         /* bytes since it was armed */
    uint64_t pause_from, pause_ms;      /* the receiver stands still: from this millisecond after arming, so long */
    uint64_t quiet;                     /* the samples before this one are noise of a few steps */
    uint64_t nf_due;                    /* when the radio is on the channel last asked for */
    uint32_t reg_addr[128], reg_val[128], regs;
    uint32_t arms;                      /* times the engine was started */
    uint32_t held_ms;                   /* milliseconds of capture with the search held */
    int      nf_dead;                   /* the radio never gets to the channel asked for */
    int      no_cycles;                 /* the cycle counter stands still */
    /* USB */
    const uint8_t *req; const uint32_t *req_len; uint32_t req_n, req_i;
    uint8_t *out; size_t out_len, out_room;
    uint32_t stall_at, stall_ms, writes;
    uint32_t kbps;                      /* how fast USB is */
    uint32_t awake, awake_max;          /* writes since the hook last slept, and the most */
    int      usb_dead;
    uint32_t dies_at;                   /* ... from this write on */
    jmp_buf  done;
} sim;

/* The sample with number k since the engine was armed, counted by the clock: a pause leaves numbers out. 12 bits, as the
 * converter's: -2048 to 2047 */
static uint32_t sim_sample(uint64_t k)
{
    const uint32_t x = (uint32_t)k * 2654435761u;
    int16_t i = (int16_t)((int32_t)(x >> 20) - 2048), q = (int16_t)((int32_t)((x >> 8) & 0xfffu) - 2048);
    if (k < sim.quiet) { i = (int16_t)(i >> 9); q = (int16_t)(q >> 9); }
    return (uint16_t)i | (uint32_t)(uint16_t)q << 16;
}

static uint32_t *sim_ram(uint32_t a) { return (uint32_t *)(uintptr_t)a; }

static uint32_t *sim_reg(uint32_t a)
{
    for (uint32_t i = 0; i < sim.regs; i++) if (sim.reg_addr[i] == a) return &sim.reg_val[i];
    if (sim.regs == 128u) { printf("radio_sim: too many registers\n"); exit(2); }
    sim.reg_addr[sim.regs] = a;
    return &sim.reg_val[sim.regs++];
}

static int sim_touched(uint32_t a)
{
    for (uint32_t i = 0; i < sim.regs; i++) if (sim.reg_addr[i] == a) return 1;
    return 0;
}

/* Let the engine write what it has received by now */
static void sim_dma(void)
{
    if (!sim.running) return;
    uint64_t dt = sim.t - sim.armed_at, skipped = 0u;
    if (sim.pause_ms) {
        const uint64_t from = sim.pause_from * SIM_CPT, len = sim.pause_ms * SIM_CPT;
        if (dt > from + len) { dt -= len; skipped = sim.pause_ms; }
        else if (dt > from) dt = from;
    }
    uint64_t to = dt * (SIM_SUBFRAME / 32u) / SIM_CPT * 32u;
    if (to > sim.written + SIM_RING_LEN) sim.written = to - SIM_RING_LEN;      /* lapped: only the last lap is there */
    for (; sim.written < to; sim.written += 8u) {
        const uint64_t n = sim.written / 8u, past = sim.pause_from * (SIM_SUBFRAME / 8u);
        uint32_t *const w = sim_ram(SIM_RING + (uint32_t)(sim.written % SIM_RING_LEN));
        w[0] = sim_sample(n + (skipped && n >= past ? skipped * (SIM_SUBFRAME / 8u) : 0u));
        w[1] = 0u;
    }
    *sim_reg(sim.base + 0x5cu) = SIM_RING + (uint32_t)(sim.written % SIM_RING_LEN);
}

static void sim_look(void)
{
    /* L1C's own part: the engine runs while its control word says so and the hook has started it */
    const uint32_t ctl = *sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL);
    const uint32_t go = *sim_reg(sim.base + 0x2cu) == SIM_RING && *sim_reg(sim.base + 0x28u) == SIM_RING_LEN &&
                        *sim_reg(sim.base + 0x38u) == 0u;
    if ((ctl & 1u) && go && !sim.running) {
        sim.running = 1; sim.armed_at = sim.t; sim.written = 0u; sim.arms++;
    } else if (!(ctl & 1u)) sim.running = 0;

    /* the search: tunes to what it is told unless it is held; its receive window opens and closes */
    const uint32_t ms = (uint32_t)(sim.t / SIM_CPT);
    const int held = *sim_ram(TG_SEARCH_BR) == TG_SEARCH_HOLD_WORD;
    if (!held && !sim.nf_dead) {
        if (*sim_ram(TG_TUNE_CUR_NF) != *sim_ram(TG_TUNE_SCAN_BW)) {
            if (!sim.nf_due) sim.nf_due = sim.t + 5u * SIM_CPT;
            else if (sim.t >= sim.nf_due) { *sim_ram(TG_TUNE_CUR_NF) = *sim_ram(TG_TUNE_SCAN_BW); sim.nf_due = 0u; }
        } else sim.nf_due = 0u;
    }
    static uint32_t last, on_ms;
    if (ms != last) {
        if (held || ms % 25u < 20u) on_ms += ms - last;
        if (held && sim.running) sim.held_ms += ms - last;
        last = ms;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        *sim_reg(TG_RXDFE_TICKS_BASE + 0x1000u * i) = on_ms;
        *sim_reg(TG_RXDFE_POWER_BASE + 0x1000u * i) = 1000u + i;
    }
}

static volatile uint32_t *sim_reg32(uint32_t a)
{
    sim.t += 5u;
    if ((a >= 0x71000000u && a < 0x71400000u) || (a >= 0x73000000u && a < 0x73400000u) || (a >= 0x61000000u && a < 0x61200000u)) {
        if (a >= TG_TUNE_CUR_NF && a < TG_TUNE_CUR_NF + 4u) sim_look();
        return sim_ram(a);
    }
    if (a == 0xe0001004u) { sim.t += 20u; *sim_reg(a) = sim.no_cycles ? 0u : (uint32_t)sim.t; return sim_reg(a); }
    if (a == sim.base + 0x5cu) { sim_look(); sim_dma(); return sim_reg(a); }
    if ((a & 0xffff0f00u) == (TG_RXDFE_TICKS_BASE & 0xffff0f00u)) sim_look();
    return sim_reg(a);
}

#define REG32(addr) (*sim_reg32((uint32_t)(addr)))
#define REG16(addr) (*(volatile uint16_t *)sim_ram((uint32_t)(addr)))

static void     sim_delay(uint32_t ticks)
{
    sim.awake = 0u;
    for (uint32_t i = 0; i < ticks; i++) { sim.t = (sim.t / SIM_CPT + 1u) * SIM_CPT; sim_look(); sim_dma(); }
}
static uint32_t sim_tick(void) { sim.t += 200u; return (uint32_t)(sim.t / SIM_CPT); }

static uint32_t sim_dev[8];
static int      sim_read(void *buf, uint32_t room)
{
    if (sim.req_i == sim.req_n) longjmp(sim.done, 1);
    uint32_t at = 0u;
    for (uint32_t i = 0; i < sim.req_i; i++) at += sim.req_len[i];
    const uint32_t n = sim.req_len[sim.req_i++];
    memcpy(buf, sim.req + at, n < room ? n : room);
    return (int)n;
}
static int      sim_write(const void *buf, uint32_t len)
{
    if (sim.usb_dead || (sim.dies_at && sim.writes + 1u >= sim.dies_at)) return 0;
    if (++sim.awake > sim.awake_max) sim.awake_max = sim.awake;
    if (sim.out_len + len > sim.out_room) { sim.out_room = (sim.out_len + len) * 2u; sim.out = realloc(sim.out, sim.out_room); }
    memcpy(sim.out + sim.out_len, buf, len);
    sim.out_len += len;
    sim.t += (uint64_t)len * SIM_CPT / sim.kbps;
    if (++sim.writes == sim.stall_at) sim.t += (uint64_t)sim.stall_ms * SIM_CPT;
    return (int)len;
}

#define STOCK_OMC_INIT()            0
#define KAL_TASK_CREATE(h, attr)    ((void)(attr), *(h) = sim_dev, 0)
#define VTASK_DELAY(n)              sim_delay(n)
#define XTASK_GET_TICK()            sim_tick()
#define DEV_FIND_NAME(name)         ((void)(name), (void *)sim_dev)
#define DEV_OPEN_ID(id, flags)      ((void)(id), (void *)sim_dev)
#define DEV_READ(d, o, buf, len)    ((void)(d), sim_read(buf, len))
#define DEV_WRITE(d, o, buf, len)   ((void)(d), sim_write(buf, len))
#define COLD          __attribute__((noinline))
#define cpu_dsb()     ((void)0)
#define cpu_isb()     ((void)0)
#define cpu_irq_off() ((void)0)
#define cpu_irq_on()  ((void)0)

static void sim_map(uint32_t at, uint32_t len)
{
    if (mmap((void *)(uintptr_t)at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
        perror("radio_sim: mmap"); exit(2);
    }
}

/* A radio as the stock firmware leaves it, on the channel nf at 10 MHz */
static void sim_start(uint32_t nf)
{
    free(sim.out);
    memset(&sim, 0, sizeof(sim));
    sim_map(0x71000000u, 0x400000u);
    sim_map(0x73000000u, 0x400000u);
    sim_map(0x61000000u, 0x200000u);
    sim.t = 1000u * (uint64_t)SIM_CPT;
    sim.base = TG_RADIO_IQ_DUMP_FALLBACK;
    sim.kbps = 94000u;
    *sim_ram(TG_RADIO_L1C_DUMP_BASE_PTR) = sim.base;
    *sim_ram(TG_TUNE_SCAN_BW) = *sim_ram(TG_TUNE_CUR_NF) = 4u << 16 | nf;
    *sim_ram(TG_TUNE_SLOT_A) = nf << 16 | 1u;
    *sim_ram(TG_TUNE_SLOT_BW) = 4u;
    *sim_ram(TG_TUNE_SLOT_B) = *sim_ram(TG_TUNE_SLOT_B_BW) = 4u << 16 | nf;
    *sim_ram(TG_SEARCH_BR) = TG_SEARCH_STOCK;
    *sim_ram(TG_SEARCH_RX_COUNT) = TG_SEARCH_RX_COUNT_STOCK;
    *sim_ram(L1C_LPF_ANCHOR0_ADDR) = L1C_LPF_ANCHOR0;
    *sim_ram(L1C_LPF_ANCHOR1_ADDR) = L1C_LPF_ANCHOR1;
    *sim_ram(L1C_LPF_MULT_ADDR) = L1C_LPF_MULT_STOCK;
    *sim_ram(L1C_LPF_SKIP_ADDR) = L1C_LPF_SKIP_HI << 16 | L1C_LPF_SKIP_ON;
    *sim_ram(L1C_CHFIR_ADDR) = L1C_CHFIR_ON;
    *sim_ram(L1C_RFIC_RC_CAL & ~3u) = 40u << 16;      /* the low-pass calibration: small numbers */
    *sim_ram((L1C_RFIC_RC_CAL & ~3u) + 4u) = 40u;
    *sim_ram(L1C_NCO_ANCHOR0_ADDR) = L1C_NCO_ANCHOR0;
    *(uint16_t *)sim_ram(L1C_NCO_ANCHOR1_ADDR) = L1C_NCO_ANCHOR1;
    *sim_ram(L1C_NCO_ANCHOR2_ADDR) = L1C_NCO_ANCHOR2;
    static const uint16_t stock[4] = L1C_NCO_STOCK;
    memcpy(sim_ram(L1C_NCO_PATCH_ADDR), stock, sizeof(stock));
    *sim_reg(AFE_PLL_FBDIV_REG) = 0x25u;
    *sim_reg(0xe000ed80u) = 63u << 13 | 3u << 3 | 1u;   /* the data cache: 64 sets, 4 ways */
    /* the USB driver's five buffers */
    for (uint32_t i = 0; i < USB_POOL_NODES; i++) {
        const uint32_t e = 0x61022010u + i * 0x900u;
        *sim_ram(USB_POOL + 4u * i) = e;
        *sim_ram(e - 0x0cu) = USB_NODE_SIZE;
        *sim_ram(e) = e + 0x34u;
        *sim_ram(e + 8u) = USB_NODE_CAP;
        *sim_ram(e + 0x28u) = USB_NODE_MAGIC;
    }
    *sim_ram(USB_POOL + 4u * USB_POOL_NODES) = USB_NODE_SIZE;
}

#endif /* OIPC_G3_CPU_H */
