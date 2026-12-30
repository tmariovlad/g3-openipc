// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * A radio for fw/hook/hook.c to run on: takes the place of g3_cpu.h. It has a clock, the capture engine that fills the ring
 * from the moment it is armed, the words of L1C the hook looks at, a USB device that takes time, and a memory of which
 * registers were touched, on request in which order. It is as good as our understanding of the radio, no better.
 *
 * The radio's second core, if a test turns it on, does what it has to do whenever the first one waits. It has the same RAM and
 * core registers of its own: they are at 0xe01xxxxx here, instead of 0xe00xxxxx.
 *
 * The RAM the hook addresses is real memory at the same addresses; everything else is a register.
 */
#ifndef OIPC_G3_CPU_H
#define OIPC_G3_CPU_H

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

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
    /* four antennas: a signal of one or two transmitters in turn, on for so many samples of each period (0: always on) */
    uint32_t period, on;
    void   (*cp)(void);                 /* one look of the second core's program at its page; NULL: it does not run */
    int      in_cp;                     /* it runs now */
    /* USB */
    const uint8_t *req; const uint32_t *req_len; uint32_t req_n, req_i;
    uint8_t *out; size_t out_len, out_room;
    uint32_t stall_at, stall_ms, writes;
    uint32_t kbps;                      /* how fast USB is */
    uint32_t awake, awake_max;          /* writes since the hook last slept, and the most */
    int      usb_dead;
    uint32_t dies_at;                   /* ... from this write on */
    jmp_buf  done;
    /* the firmware's part in the start */
    int      no_big_stack;              /* it has no room for a task with a frame on its stack */
    uint32_t inits, creates, stack_size;
    void   (*entry)(void *);
    ucontext_t *home;                   /* the task runs on a stack of its own: where to go when it has nothing more to do */
} sim;

/* What the start function clears, three words, with one on each side that is not its own. The linker here has a __bss_start
 * itself, hence other names */
#define __bss_start sim_bss_start
#define __bss_end   sim_bss_end
__asm__(".pushsection .data\n.balign 4\n.globl sim_bss, sim_bss_start, sim_bss_end\n"
        "sim_bss: .long 0\nsim_bss_start: .long 0, 0, 0\nsim_bss_end: .long 0\n.popsection");
extern uint32_t sim_bss[5];

/* ---- The log: every register touched and what was in it afterwards, barriers, delays, calls, in their order ----
 * One register many times on end is one line, with a sum over the values. What only tells the time is left out: the cycle
 * counter altogether, the values of the ring's pointer and of the receivers' counters. */
#define SIM_LOG_LINES 20000u
static int  sim_log_on;
static char sim_log[SIM_LOG_LINES][72];
static uint32_t sim_log_n;
static struct { uint32_t addr, half; } sim_open;    /* the access whose value is not known yet: a write comes after the call */
static struct { uint32_t addr, n, first, last, sum; } sim_run;

static uint32_t *sim_ram(uint32_t a);
static uint32_t *sim_reg(uint32_t a);
static int       sim_is_ram(uint32_t a)
{
    return (a >= 0x71000000u && a < 0x71400000u) || (a >= 0x73000000u && a < 0x73400000u) || (a >= 0x61000000u && a < 0x61200000u);
}

__attribute__((format(printf, 1, 2))) static void sim_line(const char *f, ...)
{
    if (sim_log_n == SIM_LOG_LINES) { printf("radio_sim: the log is full\n"); exit(2); }
    va_list v;
    va_start(v, f); vsnprintf(sim_log[sim_log_n++], sizeof(sim_log[0]), f, v); va_end(v);
}

static void sim_run_out(void)
{
    if (sim_run.n == 1u) sim_line("%08x = %08x", (unsigned)sim_run.addr, (unsigned)sim_run.first);
    else if (sim_run.n) sim_line("%08x = %08x to %08x, %u values, sum %08x", (unsigned)sim_run.addr, (unsigned)sim_run.first,
                                 (unsigned)sim_run.last, (unsigned)sim_run.n, (unsigned)sim_run.sum);
    sim_run.n = 0u;
}

static void sim_close(void)
{
    const uint32_t a = sim_open.addr;
    if (!a) return;
    sim_open.addr = 0u;
    const uint32_t v = sim_open.half ? *(uint16_t *)sim_ram(a) : sim_is_ram(a) ? *sim_ram(a) : *sim_reg(a);
    const int ring = a == sim.base + 0x5cu && v >= SIM_RING, ticks = (a & 0xffff0fffu) == (TG_RXDFE_TICKS_BASE & 0xffff0fffu);
    if (ring || ticks) { sim_run_out(); sim_line("%08x = %s", (unsigned)a, ring ? "in the ring" : "counting"); return; }
    if (sim_run.n && sim_run.addr != a) sim_run_out();
    if (!sim_run.n) { sim_run.addr = a; sim_run.first = v; sim_run.sum = 0u; }
    sim_run.last = v; sim_run.n++; sim_run.sum = (sim_run.sum ^ v) * 16777619u;
}

static void sim_touch(uint32_t a, uint32_t half)
{
    if (!sim_log_on) return;
    sim_close();
    if (a != 0xe0001004u) { sim_open.addr = a; sim_open.half = half; }
}

#define SIM_EVENT(...) do { if (sim_log_on) { sim_close(); sim_run_out(); sim_line(__VA_ARGS__); } } while (0)

/* The log; the same one to four of them again and again only once, with their number */
static void sim_log_print(void)
{
    sim_close(); sim_run_out();
    for (uint32_t i = 0; i < sim_log_n;) {
        uint32_t len = 1u, times = 1u;
        for (uint32_t p = 1u; p <= 4u; p++) {
            uint32_t t = 1u, same = 1u;
            while (same && i + (t + 1u) * p <= sim_log_n) {
                for (uint32_t k = 0; k < p; k++) if (strcmp(sim_log[i + k], sim_log[i + t * p + k])) same = 0u;
                t += same;
            }
            if (t > 1u && t * p > times * len) { len = p; times = t; }
        }
        if (times > 1u) printf("%u times:\n", (unsigned)times);
        for (uint32_t k = 0; k < len; k++) printf("%s%s\n", times > 1u ? "    " : "", sim_log[i + k]);
        i += times * len;
    }
    sim_log_n = 0u;
}

/* The sample with number k since the engine was armed, counted by the clock: a pause leaves numbers out. 12 bits, as the
 * converter's: -2048 to 2047 */
static uint32_t sim_sample(uint64_t k)
{
    const uint32_t x = (uint32_t)k * 2654435761u;
    int16_t i = (int16_t)((int32_t)(x >> 20) - 2048), q = (int16_t)((int32_t)((x >> 8) & 0xfffu) - 2048);
    if (k < sim.quiet) { i = (int16_t)(i >> 9); q = (int16_t)(q >> 9); }
    return (uint16_t)i | (uint32_t)(uint16_t)q << 16;
}

/* The same with all four antennas: the transmitted signal, 7 bits, and what an antenna makes of it, in 64ths. Two transmitters
 * that one set of weights cannot serve: the second one's channel is at right angles to the first one's. */
static int sim_burst(uint64_t k) { return !sim.period || (k + sim.period - sim.quiet % sim.period) % sim.period < sim.on; }
static void sim_sent(uint64_t k, int32_t *i, int32_t *q)
{
    const uint32_t x = (uint32_t)k * 2654435761u;
    *i = (int32_t)(x >> 25) - 64; *q = (int32_t)(x >> 18 & 127u) - 64;
}
static void sim_four(uint64_t k, uint32_t w[2])
{
    static const int8_t h[2][4][2] = { { { 40, 20 }, { -30, 45 }, { 60, 0 }, { 10, -50 } }, { { 45, 30 }, { 40, -20 }, { -8, 38 }, { -20, 50 } } };
    uint8_t *const b = (uint8_t *)w;
    int32_t i, q;
    sim_sent(k, &i, &q);
    const int on = k >= sim.quiet && sim_burst(k);
    const int8_t (*const c)[2] = h[sim.period ? (k - sim.quiet) / sim.period & 1u : 0u];
    for (uint32_t a = 0; a < 4u; a++) {
        const uint32_t n = ((uint32_t)k * 4u + a) * 2246822519u;                 /* noise: -1, 0, 1 */
        b[2u * a]      = (uint8_t)((on ? (c[a][0] * i - c[a][1] * q) >> 6 : 0) + (int32_t)((n >> 28) % 3u) - 1);
        b[2u * a + 1u] = (uint8_t)((on ? (c[a][0] * q + c[a][1] * i) >> 6 : 0) + (int32_t)((n >> 20 & 15u) % 3u) - 1);
    }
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
        const uint64_t k = n + (skipped && n >= past ? skipped * (SIM_SUBFRAME / 8u) : 0u);
        if ((*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL) >> 16) == 0x0fu) { sim_four(k, w); continue; }
        w[0] = sim_sample(k);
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
    if (sim.in_cp && a >= 0xe0000000u && a != 0xe0001004u) a |= 0x00100000u;
    sim_touch(a, 0u);
    sim.t += 5u;
    if (sim_is_ram(a)) {
        if (a >= TG_TUNE_CUR_NF && a < TG_TUNE_CUR_NF + 4u) sim_look();
        return sim_ram(a);
    }
    if (a == 0xe0001004u) { sim.t += 20u; *sim_reg(a) = sim.no_cycles ? 0u : (uint32_t)sim.t; return sim_reg(a); }
    if (a == sim.base + 0x5cu) { sim_look(); sim_dma(); return sim_reg(a); }
    if ((a & 0xffff0f00u) == (TG_RXDFE_TICKS_BASE & 0xffff0f00u)) sim_look();
    return sim_reg(a);
}

static volatile uint16_t *sim_reg16(uint32_t a) { sim_touch(a, 1u); return (volatile uint16_t *)sim_ram(a); }

#define REG32(addr) (*sim_reg32((uint32_t)(addr)))
#define REG16(addr) (*sim_reg16((uint32_t)(addr)))

static void     sim_cp(void)
{
    if (!sim.cp || sim.in_cp) return;
    sim.in_cp = 1; sim.cp(); sim.in_cp = 0;
}

static void     sim_delay(uint32_t ticks)
{
    SIM_EVENT("delay %u", (unsigned)ticks);
    sim.awake = 0u;
    for (uint32_t i = 0; i < ticks; i++) { sim.t = (sim.t / SIM_CPT + 1u) * SIM_CPT; sim_look(); sim_dma(); sim_cp(); }
}
static uint32_t sim_tick(void) { sim.t += 200u; sim_cp(); return (uint32_t)(sim.t / SIM_CPT); }

static uint32_t sim_dev[8];
static int      sim_read(void *buf, uint32_t room)
{
    if (sim.req_i == sim.req_n) { if (sim.home) setcontext(sim.home); longjmp(sim.done, 1); }
    SIM_EVENT("request %u", (unsigned)sim.req_i);
    uint32_t at = 0u;
    for (uint32_t i = 0; i < sim.req_i; i++) at += sim.req_len[i];
    const uint32_t n = sim.req_len[sim.req_i++];
    memcpy(buf, sim.req + at, n < room ? n : room);
    return (int)n;
}
static int      sim_write(const void *buf, uint32_t len)
{
    SIM_EVENT("USB %u bytes", (unsigned)len);
    if (sim.usb_dead || (sim.dies_at && sim.writes + 1u >= sim.dies_at)) return 0;
    if (++sim.awake > sim.awake_max) sim.awake_max = sim.awake;
    if (sim.out_len + len > sim.out_room) { sim.out_room = (sim.out_len + len) * 2u; sim.out = realloc(sim.out, sim.out_room); }
    memcpy(sim.out + sim.out_len, buf, len);
    sim.out_len += len;
    sim.t += (uint64_t)len * SIM_CPT / sim.kbps;
    if (++sim.writes == sim.stall_at) sim.t += (uint64_t)sim.stall_ms * SIM_CPT;
    return (int)len;
}

#define SIM_INIT_SAYS 0x5eu             /* what the firmware's own start function returns */
static int sim_omc_init(void)
{
    SIM_EVENT("omc_init, our data %s", sim_bss[1] || sim_bss[2] || sim_bss[3] ? "as it was" : "cleared");
    sim.inits++;
    return (int)SIM_INIT_SAYS;
}
static int sim_create(void **handle, const char *name, uint32_t stack, uint32_t priority, void (*entry)(void *))
{
    SIM_EVENT("create %s, stack %u, priority %u", name, (unsigned)stack, (unsigned)priority);
    sim.creates++;
    if (sim.no_big_stack && stack > 0x1000u) return -1;
    sim.stack_size = stack; sim.entry = entry;
    *handle = sim_dev;
    return 0;
}

/* The task on a stack in the core's fast RAM. The machine this runs on needs more of it than the radio */
#define SIM_FAST_RAM 0x20000000u
#define SIM_FAST_LEN 0x40000u
static void sim_run_task(void)
{
    static ucontext_t home, task;
    sim.home = &home;
    getcontext(&task);
    task.uc_stack.ss_sp = sim_ram(SIM_FAST_RAM); task.uc_stack.ss_size = SIM_FAST_LEN; task.uc_link = NULL;
    makecontext(&task, (void (*)(void))sim.entry, 1, NULL);
    swapcontext(&home, &task);
    sim.home = NULL;
}

#define STOCK_OMC_INIT()            sim_omc_init()
#define KAL_TASK_CREATE(h, attr)    sim_create(h, (attr)->name, (attr)->stack_size, (attr)->priority, (attr)->entry)
#define VTASK_DELAY(n)              sim_delay(n)
#define XTASK_GET_TICK()            sim_tick()
#define DEV_FIND_NAME(name)         ((void)(name), (void *)sim_dev)
#define DEV_OPEN_ID(id, flags)      ((void)(id), (void *)sim_dev)
#define DEV_READ(d, o, buf, len)    ((void)(d), sim_read(buf, len))
#define DEV_WRITE(d, o, buf, len)   ((void)(d), sim_write(buf, len))
#define COLD          __attribute__((noinline))
#define cpu_dsb()     SIM_EVENT("dsb")
#define cpu_isb()     SIM_EVENT("isb")
#define cpu_irq_off() SIM_EVENT("interrupts off")
#define cpu_wfi()     SIM_EVENT("wfi")
#define cpu_nop()     ((void)0)
#define cpu_irq_on()  SIM_EVENT("interrupts on")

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
    sim_map(SIM_FAST_RAM, SIM_FAST_LEN);
    for (uint32_t i = 0; i < 5u; i++) sim_bss[i] = 0x5a5a5a5au;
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
