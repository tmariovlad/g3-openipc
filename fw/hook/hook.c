// SPDX-License-Identifier: MIT
// Copyright (c) 2026 LAP87 and contributors (https://github.com/LAP87/OpenDJI, sdr/s2_ap_hook.c)
/*
 * The receive hook: a task of ours in the radio's application core (Sparrow2, Cortex-M7), which sends
 * the receiver's samples over a USB channel the firmware leaves unused. Goggles 3, fw 01.00.1600.
 *
 * The loader puts it into free instruction RAM at 0x51000 and into the firmware's list of start
 * functions in place of omc_init, which it calls. Its data lives where the boot loader was. It only
 * receives: what it refuses to write is in write_rule.h.
 *
 * Copied from fw/hook/hook.c of https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4), itself reduced from
 * OpenDJI's hook. Changed: it sends one antenna, or all four combined, at 30.72 MS/s and 8 + 8 bits and nothing else. The
 * other formats, the choice of an antenna, the signal processor and the Goggles N3 are gone. The combining with the second
 * core's help is its own way of the original's: other weights (ap_mrc4.h), a frame in two parts. The rule for writes is wider, a frame is never larger than its buffer, a request for any other stream is refused, and the
 * same bits of a sample are sent in every frame (iq_pack.h). The waiting, the gap measurement, the cache handling and the
 * order of the radio's start are as they were.
 */
#include <stddef.h>
#include <stdint.h>
#include "g3_cpu.h"
#include "ap_mrc4.h"
#include "cp_offload.h"
#include "iq_pack.h"
#include "stream_req.h"
#include "write_rule.h"

/* Cortex-M7 MPU registers */
#define MPU_RNR   0xe000ed98u
#define MPU_RBAR  0xe000ed9cu
#define MPU_RASR  0xe000eda0u

/* The receiver's sample dump: its engine, and in the physical layer core's RAM its control word and a pointer to the engine.
 * The pointer is only shown (a batch write can change it) */
#define L1C_DUMP_BASE_PTR  TG_RADIO_L1C_DUMP_BASE_PTR
#define L1C_RXDFE_DUMP_CTL TG_RADIO_L1C_RXDFE_DUMP_CTL
#define IQ_DUMP_BASE       TG_RADIO_IQ_DUMP_FALLBACK

#define ODJI_MAGIC           0x494a444fu
#define CMD_PING             1u
#define CMD_READ_MEM         4u     /* a0 address, a1 bytes */
#define CMD_W32_BATCH        8u     /* a0 pairs of address and value behind the request */
#define CMD_TUNE_5G          9u     /* a0 channel number */
#define CMD_RESTORE_DIGITAL  14u
#define READ_MAX             0x00100000u

/* The O4 search's channels and what is tuned: five words, bandwidth code << 16 | channel, twice for each of two slots, the
 * channel in the low 16 bits of cur_nf */
#define TUNE_CUR_NF          TG_TUNE_CUR_NF
#define TUNE_CUR_NF_SHIFT    TG_TUNE_CUR_NF_SHIFT
#define TUNE_SCAN_BW         TG_TUNE_SCAN_BW
#define TUNE_SLOT_A          TG_TUNE_SLOT_A
#define TUNE_SLOT_BW         TG_TUNE_SLOT_BW
#define TUNE_SLOT_B          TG_TUNE_SLOT_B
#define TUNE_SLOT_B_BW       TG_TUNE_SLOT_B_BW
/* the Goggles 3's names for them, as the code below has them */
#define G3_SCAN_SLOT0_A      TUNE_SCAN_BW
#define G3_SCAN_SLOT1_A      TUNE_SLOT_A
#define G3_SCAN_SLOT1_BW     TUNE_SLOT_BW
#define G3_SCAN_SLOT0_B      TUNE_SLOT_B
#define G3_SCAN_SLOT1_B      TUNE_SLOT_B_BW
#define L1C_RF_CUR_NF        TUNE_CUR_NF
static const uint32_t tune_stock[5] = TG_TUNE_STOCK;
static inline uint32_t tune_cur_nf(void) { return (REG32(TUNE_CUR_NF) >> TUNE_CUR_NF_SHIFT) & 0xffffu; }
/* The four receivers: a counter of milliseconds while it is on, the mean of I^2 + Q^2 over the last one */
#define RXDFE_TICKS(i)       (TG_RXDFE_TICKS_BASE + 0x1000u * (i))
#define RXDFE_POWER(i)       (TG_RXDFE_POWER_BASE + 0x1000u * (i))
/* Two branches of L1C's O4 search: its listening and candidate-found states. HOLD sends both
 * to the search's own "keep listening" exit, so it never stops the receiver. */
/* The search uses four antennas, but at 20 MHz two. One call computes that for the receivers: instead, the number as
 * configured. (The same for the search's O4 detector, which nobody needs here, restarts the radio.) */
#define L1C_RX_COUNT         TG_SEARCH_RX_COUNT
#define L1C_RX_COUNT_STOCK   TG_SEARCH_RX_COUNT_STOCK  /* bl limit */
#define L1C_RX_COUNT_ALL     TG_SEARCH_RX_COUNT_ALL    /* mov r0, r1; nop */
#define L1C_SEARCH_BR        TG_SEARCH_BR
#define L1C_SEARCH_STOCK     TG_SEARCH_STOCK
#define L1C_SEARCH_HOLD      TG_SEARCH_HOLD_WORD

struct __attribute__((packed)) odji_req {
    uint32_t magic;
    uint32_t cmd;
    uint32_t a0;
    uint32_t a1;
    uint32_t a2;
    uint32_t a3;
};

struct __attribute__((packed)) odji_rsp {
    uint32_t magic;
    uint32_t cmd;
    uint32_t status;
    uint32_t len;
};

/* kal_task_create's argument */
struct kal_task_attr {
    const char *name;
    void       *stack_buf;
    uint32_t    stack_size;
    uint32_t    priority;
    uint32_t    flags;
    void      (*entry)(void *);
    void       *arg;
    uint32_t    rsv[3];
};

static void    *g_task_handle;
static uint8_t  g_rx_buf[2048] __attribute__((aligned(8)));
/* The frame buffer when the cache is off and the task's stack is not in DTCM */
#define PK_FAST_LEN 32768u
static uint8_t  g_stream_buf[PK_FAST_LEN] __attribute__((aligned(32)));
static uint32_t g_usb_wide;
/* The frame on this task's own stack, when the firmware gave it one in DTCM (stores in a cycle, nothing taken from the
 * 8 KiB D-cache, the driver's copy 3.5 x cheaper from there) */
static uint8_t *g_pk_fast;
_Static_assert(OIPC_HOOK_FRAME_BYTES <= PK_FAST_LEN, "a frame fits its buffers");

COLD static int usb_send_all(void *dev, const uint8_t *src, uint32_t len);
COLD static void send_rsp(void *dev, uint32_t cmd, uint32_t status, const void *payload, uint32_t len);

/* Map 0x73000000..0x733fffff (4 MiB SHARERAM/HARQRAM) RW via unused MPU region R12 */
COLD static void map_shareram_mpu_r12(void)
{
    REG32(MPU_RNR)  = 12u;
    REG32(MPU_RBAR) = G3_SHARERAM_BASE | 0x10u | 12u;
    /* XN=1 (bit28), AP=3 full RW (bits26:24), TEX=0 C=0 B=0 S=0, SIZE=21 (4 MiB -> 0x2a), EN=1 */
    REG32(MPU_RASR) = G3_SHARERAM_RASR;
    cpu_dsb(); cpu_isb();
}

/* Map 0x71000000..0x710fffff (1 MiB L1C ITCM) Non-Cacheable RW via unused MPU region R15 */
COLD static void map_l1c_itcm_mpu_r15(void)
{
    REG32(MPU_RNR)  = 15u;
    REG32(MPU_RBAR) = G3_L1C_BASE | 0x10u | 15u;
    /* XN=1 (bit28), AP=3 full RW (bits26:24), TEX=1 C=0 B=0 S=0, SIZE=19 (1 MiB -> 0x26), EN=1 */
    REG32(MPU_RASR) = G3_L1C_RASR;
    REG32(MPU_RNR)  = 12u;
    cpu_dsb(); cpu_isb();
}

/* Receive-only changes to L1C's code while a stream runs (g3_fw.h). Every helper checks unchanged anchor words around the
 * place before it writes anything: on another firmware all checks fail, nothing is written and the radio stays stock. */
static uint32_t g_pk_rf_cfg;    /* active L1C RXDFE/LPF/NCO flags for resume validation */

COLD static int l1c_set_rx_wideband(int enable)
{
    const uint32_t w_skip = REG32(L1C_LPF_SKIP_ADDR);
    const uint32_t w_fir  = REG32(L1C_CHFIR_ADDR);
    if (REG32(L1C_LPF_ANCHOR0_ADDR) != L1C_LPF_ANCHOR0 || REG32(L1C_LPF_ANCHOR1_ADDR) != L1C_LPF_ANCHOR1 ||
        (w_skip >> 16) != L1C_LPF_SKIP_HI || (w_fir >> 16) != (L1C_CHFIR_ON >> 16) ||
        ((w_fir & 0xffffu) != (L1C_CHFIR_ON & 0xffffu) && (w_fir & 0xffffu) != (L1C_CHFIR_BYPASS & 0xffffu))) {
        return 0;
    }
    const uint32_t mult = enable ? L1C_LPF_MULT_WB33M : L1C_LPF_MULT_STOCK;
    if (enable) {
        const uint32_t rc_lo = REG32(L1C_RFIC_RC_CAL & ~3u);
        const uint32_t rc_hi = REG32((L1C_RFIC_RC_CAL & ~3u) + 4u);
        const uint32_t rc0   = rc_lo >> 16;
        const uint32_t rc1   = rc_hi & 0xffffu;
        if (rc0 > 20000u || rc1 > 20000u) return 0;
        const int32_t r7_0 = -9 + (int32_t)((mult * (rc0 + 34u)) >> 15);
        const int32_t r7_1 = -9 + (int32_t)((mult * (rc1 + 34u)) >> 15);
        if (r7_0 < 48 || r7_0 > 255 || r7_1 < 48 || r7_1 > 255) return 0;
    }
    REG32(L1C_LPF_MULT_ADDR) = mult;
    REG32(L1C_LPF_SKIP_ADDR) = (w_skip & 0xffff0000u) | (enable ? L1C_LPF_SKIP_OFF : L1C_LPF_SKIP_ON);
    REG32(L1C_CHFIR_ADDR)    = enable ? L1C_CHFIR_BYPASS : L1C_CHFIR_ON;
    cpu_dsb(); cpu_isb();
    return 1;
}

COLD static int l1c_set_rx_nco_500k(int enable)
{
    if (REG32(L1C_NCO_ANCHOR0_ADDR) != L1C_NCO_ANCHOR0 || REG16(L1C_NCO_ANCHOR1_ADDR) != L1C_NCO_ANCHOR1 ||
        REG32(L1C_NCO_ANCHOR2_ADDR) != L1C_NCO_ANCHOR2) {
        return 0;
    }
    if (!enable) {
        static const uint16_t stock[4] = L1C_NCO_STOCK;
        REG16(L1C_NCO_PATCH_ADDR + 0u) = stock[0];
        REG16(L1C_NCO_PATCH_ADDR + 2u) = stock[1];
        REG16(L1C_NCO_PATCH_ADDR + 4u) = stock[2];
        REG16(L1C_NCO_PATCH_ADDR + 6u) = stock[3];
    } else {
        const uint32_t fbdiv = REG32(AFE_PLL_FBDIV_REG) & 0xffu;
        uint32_t step;
        if (fbdiv == 0x25u)      step = 0x0084a9fau; /* +500 kHz @ f_ADC = 247.000 MHz */
        else if (fbdiv == 0x21u) step = 0x00944581u; /* +500 kHz @ f_ADC = 221.000 MHz */
        else return 0;
        const uint32_t lo = step & 0xffffu;
        const uint32_t hi = step >> 16;
        REG16(L1C_NCO_PATCH_ADDR + 0u) = (uint16_t)(0xf240u | (((lo >> 11) & 1u) << 10) | ((lo >> 12) & 0xfu));
        REG16(L1C_NCO_PATCH_ADDR + 2u) = (uint16_t)((((lo >> 8) & 7u) << 12) | (lo & 0xffu));
        REG16(L1C_NCO_PATCH_ADDR + 4u) = (uint16_t)(0xf2c0u | (((hi >> 11) & 1u) << 10) | ((hi >> 12) & 0xfu));
        REG16(L1C_NCO_PATCH_ADDR + 6u) = (uint16_t)((((hi >> 8) & 7u) << 12) | (hi & 0xffu));
    }
    cpu_dsb(); cpu_isb();
    return 1;
}

COLD static void l1c_restore_rx_stock(void)
{
    (void)l1c_set_rx_wideband(0);
    (void)l1c_set_rx_nco_500k(0);
    g_pk_rf_cfg = 0u;
}

/* Receive-only 5 GHz NF band validator (5.13-5.249 GHz & expanded Band 4: 5.4705-5.9695 GHz) */
static int is_valid_nf(uint32_t nf)
{
    if (nf >= 0x0810u && nf <= 0x0887u) return 1; /* 5130.0 .. 5249.0 MHz */
    if (nf >= 0x08ecu && nf <= 0x0adfu) return 1; /* 5470.5 .. 5969.5 MHz (all 48 analog FPV ch) */
    return 0;
}

/* Let the stock search run again: it is what carries out a tune or a bw change */
COLD static void search_release(void)
{
    if (REG32(L1C_SEARCH_BR) == L1C_SEARCH_HOLD) {
        REG32(L1C_SEARCH_BR) = L1C_SEARCH_STOCK;
        cpu_dsb();
    }
}

/* Hold the search, but only on the channel and bw asked for (waiting up to wait_ms for the
 * radio to get there) and only if the firmware has the word we know. Otherwise nothing is
 * written and the stream runs with pauses. */
COLD static int code_swap(uint32_t addr, uint32_t from, uint32_t to)
{
    if (REG32(addr) != from) return 0;
    REG32(addr) = to;
    cpu_dsb();
    return 1;
}

static uint32_t g_rx_on;        /* the receivers that were on in the last millisecond, a bit each */
static uint32_t g_rx_asked;     /* requests since the search was let go */

/* Two prepared windows have to close after a mode/bw/rx-count change before search_hold() locks one in. */
#define WIN_PREPARED 2u
static uint32_t g_win_old;      /* windows that have to close before one can be held */
static struct { uint32_t was, on, still; } g_win;
__attribute__((unused)) COLD static void win_watch(void)
{
    const uint32_t t = REG32(RXDFE_TICKS(0u));
    if (t != g_win.was) { g_win.on++; g_win.still = 0u; }
    else { g_win.on = 0u; if (++g_win.still == 3u && g_win_old) g_win_old--; }
    g_win.was = t;
}

COLD static void search_hold(uint32_t wait_ms)
{
    if (REG32(L1C_SEARCH_BR) != L1C_SEARCH_STOCK) return;
    /* with four receivers at 20 MHz: in a window that has all of them on. While streaming there is no time to wait: the
     * stream looks at them every millisecond, and asks again with its next request. But not for ever: held with
     * two is better than the search's pauses. With old windows left, later: some 0.6 s, they have closed by then. */
    const uint32_t all = REG32(L1C_RX_COUNT) == L1C_RX_COUNT_ALL;
    uint32_t ms = 0u;
    if (wait_ms == 0u) {
        if (++g_rx_asked > (g_win_old ? 40u : 8u)) { g_win_old = 0u; g_win.on = 3u; }
        else g_win.on = g_rx_on == 0x0fu ? 3u : 0u;
    }
    while (((REG32(L1C_RF_CUR_NF) ^ REG32(G3_SCAN_SLOT0_A)) & 0x00ffffffu) != 0u || g_win_old || (all && g_win.on < 3u)) {
        if (ms++ >= wait_ms) return;
        VTASK_DELAY(1);
        win_watch();
    }
    if (ms > 3u) VTASK_DELAY(35);   /* as in tune_5g_sync */
    REG32(L1C_SEARCH_BR) = L1C_SEARCH_HOLD;
    g_rx_asked = 0u;
    cpu_dsb();
}

COLD static uint32_t set_bw_code(uint32_t bw)
{
    search_release();
    uint32_t w_ab0 = (REG32(G3_SCAN_SLOT0_A) & 0x0000ffffu) | (bw << 16);
    uint32_t w_ac4 = (REG32(G3_SCAN_SLOT0_B) & 0x0000ffffu) | (bw << 16);
    uint32_t w_ac8 = (REG32(G3_SCAN_SLOT1_B) & 0x0000ffffu) | (bw << 16);
    REG32(G3_SCAN_SLOT0_A)  = w_ab0;
    REG32(G3_SCAN_SLOT1_BW) = bw;
    REG32(G3_SCAN_SLOT0_B)  = w_ac4;
    REG32(G3_SCAN_SLOT1_B)  = w_ac8;
    cpu_dsb();
    return REG32(G3_SCAN_SLOT0_A);
}

COLD static void restore_digital_stock(void)
{
    search_release();
    l1c_restore_rx_stock();
    (void)code_swap(L1C_RX_COUNT, L1C_RX_COUNT_ALL, L1C_RX_COUNT_STOCK);
    REG32(TUNE_SCAN_BW)   = tune_stock[0];
    REG32(TUNE_SLOT_A)    = tune_stock[1];
    REG32(TUNE_SLOT_BW)   = tune_stock[2];
    REG32(TUNE_SLOT_B)    = tune_stock[3];
    REG32(TUNE_SLOT_B_BW) = tune_stock[4];
    cpu_dsb();
}

COLD static uint32_t tune_5g_sync(uint32_t nf, uint32_t *out_ms)
{
    search_release();
    const uint32_t wait_ms = 800u;
    uint32_t bw0 = REG32(G3_SCAN_SLOT0_A) & 0xffff0000u;
    uint32_t bw1 = REG32(G3_SCAN_SLOT1_B) & 0xffff0000u;
    uint32_t flg = REG32(G3_SCAN_SLOT1_A) & 0x0000ffffu;
    REG32(G3_SCAN_SLOT0_A) = bw0 | nf;
    REG32(G3_SCAN_SLOT1_A) = flg | (nf << 16);
    REG32(G3_SCAN_SLOT0_B) = bw0 | nf;
    REG32(G3_SCAN_SLOT1_B) = bw1 | nf;
    cpu_dsb();
    uint32_t cur = 0u;
    uint32_t ms = 0u;
    for (; ms < wait_ms; ms++) {
        cur = tune_cur_nf();
        if (cur == nf) break;
        VTASK_DELAY(1);
    }
    if (cur == nf && ms > 0u) {
        VTASK_DELAY(35); /* RFIC PLL/AGC stays muted ~15-30 ms after CUR_NF updates */
    }
    if (out_ms) *out_ms = ms;
    return cur;
}

/* ==== Packed continuous stream (iq_pack.h) ====
 *
 * The ring fills at 245.8 MB/s, more than USB carries, so each sample is reduced to two bytes here and sent in frames.
 *
 * Measured on a G3 (fw 01.00.1600), 2026-12-07: the core runs at about 620 MHz with both
 * caches off (CCR = 0x00040200; CLIDR/CCSIDR: 8 KiB 4-way D-cache, 32-byte lines), and every
 * stock MPU region is non-cacheable or device, without a background region. So each access
 * to RAM is a bus transaction of roughly 30 cycles.
 *
 * Hence output goes out a word at a time, and with IQP_F_CACHED the D-cache is switched on for the duration of the
 * command with the ring and a frame buffer next to it as the only cacheable region (MPU R13; stock leaves R12..R15
 * unused). Stock code keeps running on its own non-cacheable regions and never sees the cache; the ring area is not
 * mapped by any stock region at all.
 */
/* The ring is a whole number of 1 ms subframes: 245760 bytes at bw=5 (the DMA moves 61.44 M words/s; measured
 * 2026-12-08: 244.2 MB/s). L1C drives the dump per subframe; with a ring of 12.8 subframes the stream had a pause and a
 * gain transient at every wrap. */
#define PK_SUBFRAME     245760u
#define PK_RING_LEN     (3u * PK_SUBFRAME)       /* 0xb4000: ends at PK_OUT_CACHED */
#define PK_STEP         8u                       /* ring bytes of a sample: its antenna's word, and one of zeros */
#define PK_SPMS         (PK_SUBFRAME / PK_STEP)  /* samples of a millisecond */
_Static_assert(PK_RING_BASE + PK_RING_LEN == PK_OUT_CACHED, "the frame buffer follows the ring");
_Static_assert(PK_SPMS * 1000u == OIPC_HOOK_RATE, "the ring's rate");

#define SCB_CCR       0xe000ed14u
#define SCB_CCSIDR    0xe000ed80u
#define SCB_CSSELR    0xe000ed84u
#define SCB_DCISW     0xe000ef60u
#define SCB_DCCMVAC   0xe000ef68u
#define SCB_DCCISW    0xe000ef74u
#define SCB_CCR_DC    (1u << 16)
#define DEMCR         0xe000edfcu
#define DWT_CTRL      0xe0001000u
#define DWT_CYCCNT    0xe0001004u
#define DWT_LAR       0xe0001fb0u

static uint8_t  g_pk_armed;     /* ring left armed by the last packed stream (IQP_F_KEEP) */
static uint32_t g_pk_ant;       /* the antenna's bit it was armed with */
static uint32_t g_pk_rd;        /* the read offset after its last frame */
static uint16_t g_pk_seq;

#define DUMP_CTL(mask) (1u | (1u << 8) | ((mask) << 16))

/* ---- The receivers' own power meters, for the trailer and for search_hold ---- */
#define ANTENNAS 4u
static struct {
    uint32_t ticks[ANTENNAS];
    uint32_t x[ANTENNAS];   /* the meters as read last */
    uint32_t miss;          /* receivers whose counter stood still at the last read, a bit each */
} g_pk_pwr;

COLD static void pk_read_meters(void)
{
    uint32_t x[ANTENNAS];
    for (uint32_t i = 0; i < ANTENNAS; i++) {
        const uint32_t t = REG32(RXDFE_TICKS(i));
        /* 0: it is off. Reads come about once a millisecond, with jitter: two in one tick are a miss, not off */
        const uint32_t bit = 1u << i;
        if (t != g_pk_pwr.ticks[i]) { x[i] = REG32(RXDFE_POWER(i)) & 0xffffffu; g_pk_pwr.miss &= ~bit; }
        else if (!(g_pk_pwr.miss & bit)) { x[i] = g_pk_pwr.x[i]; g_pk_pwr.miss |= bit; }
        else x[i] = 0u;
        g_pk_pwr.ticks[i] = t;
        g_pk_pwr.x[i] = x[i];
    }
    g_rx_on = (x[0] ? 1u : 0u) | (x[1] ? 2u : 0u) | (x[2] ? 4u : 0u) | (x[3] ? 8u : 0u);
}

/* One D-cache operation on every line of the cache, by set and way (DCISW or DCCISW) */
static void pk_dcache_all(uint32_t reg)
{
    REG32(SCB_CSSELR) = 0u;
    cpu_dsb();
    const uint32_t id = REG32(SCB_CCSIDR);
    const uint32_t sets = (id >> 13) & 0x7fffu, ways = (id >> 3) & 0x3ffu;
    for (uint32_t st = 0; st <= sets; st++)
        for (uint32_t w = 0; w <= ways; w++) REG32(reg) = (st << 5) | (w << 30);
    cpu_dsb(); cpu_isb();
}

/* MPU R13: write-back cacheable Normal memory over the ring and the frame buffer,
 * 0x732c0000..0x733bffff (2 MiB at 0x73200000 with subregions 0, 1, 2, 7 off). It takes
 * priority over R12, the hook's non-cacheable window on all of SHARERAM. */
COLD static void pk_cache_regions(int on)
{
    cpu_irq_off();
    REG32(MPU_RBAR) = G3_RING_WIN_BASE | 0x10u | 13u;
    REG32(MPU_RASR) = on ? (uint32_t)TG_RING_MPU_RASR : 0u;
    REG32(MPU_RNR)  = 12u;
    cpu_dsb(); cpu_isb(); cpu_irq_on();
}

static void pk_cache_on(void)
{
    pk_cache_regions(1);
    if (!(REG32(SCB_CCR) & SCB_CCR_DC)) {
        pk_dcache_all(SCB_DCISW);               /* its contents are undefined until invalidated */
        REG32(SCB_CCR) |= SCB_CCR_DC;
        cpu_dsb(); cpu_isb();
    }
}

/* Back to how stock runs: cache off and empty, regions gone */
static void pk_cache_off(void)
{
    if (REG32(SCB_CCR) & SCB_CCR_DC) {
        pk_dcache_all(SCB_DCCISW);              /* write back what is dirty before disabling cache */
        REG32(SCB_CCR) &= ~SCB_CCR_DC;
        cpu_dsb(); cpu_isb();
    }
    pk_cache_regions(0);
}

/* Write [addr, addr + len) back to RAM, where the USB controller reads it */
static void pk_dcache_clean(uint32_t addr, uint32_t len)
{
    const uint32_t end = addr + len;
    for (uint32_t a = addr & ~31u; a < end; a += 32u) REG32(SCB_DCCMVAC) = a;
    cpu_dsb(); cpu_isb();
}

static void pk_cycle_counter_start(void)
{
    REG32(DEMCR)   |= 1u << 24;         /* TRCENA */
    REG32(DWT_LAR)  = 0xc5acce55u;
    REG32(DWT_CTRL) |= 1u;              /* CYCCNTENA */
}

static uint32_t pk_cycles_per_tick(void)
{
    uint32_t t = XTASK_GET_TICK(), guard = 0u;
    while (XTASK_GET_TICK() == t && ++guard < 50000000u) { }
    const uint32_t c0 = REG32(DWT_CYCCNT);
    t = XTASK_GET_TICK();
    guard = 0u;
    while (XTASK_GET_TICK() == t && ++guard < 50000000u) { }
    return REG32(DWT_CYCCNT) - c0;
}

/* ---- Four antennas ----
 * The ring's records then hold all four, int8 I and Q each, still 8 bytes a sample. Combining them takes more than one core has
 * time for, so a frame is made in two parts at once: its header and FOUR_OWN samples here, the rest by the second core
 * (cp_hook.c) at G3_CP_OUT. Each part is a multiple of 512 bytes and is sent from where it was made. At SuperSpeed both end
 * in a short packet, so a frame takes two of the reader's transfers. */
#define FOUR_OWN_BYTES 15872u
#define FOUR_OWN       ((FOUR_OWN_BYTES - (uint32_t)sizeof(struct iqp_frame_hdr)) / 2u)
#define FOUR_CP_TICKS  40u              /* a part takes the second core a quarter of a ms */
_Static_assert(PK_RING_LEN == CP_RING_LEN && FOUR_OWN % 2u == 0u, "both cores read one ring, two records at a time");
static ap_mrc4_t g_mrc_slow;
static uint32_t  g_cp_pending;          /* a job that was never answered: 0 if there is none */

/* The weights are worked out in place: in the fast RAM after the longest frame, if there is any, for an access to our other
 * data takes some 30 cycles */
_Static_assert(OIPC_HOOK_FRAME_BYTES + sizeof(ap_mrc4_t) <= PK_FAST_LEN, "the weights fit behind the frame");
static ap_mrc4_t *four_state(void)
{
    return g_pk_fast ? (ap_mrc4_t *)(void *)(g_pk_fast + OIPC_HOOK_FRAME_BYTES) : &g_mrc_slow;
}

/* MPU R14: the second core's part of a frame, cached for the reads of the USB driver */
COLD static void pk_four_window(int on)
{
    cpu_irq_off();
    REG32(MPU_RBAR) = G3_OUT_WIN_BASE | 0x10u | 14u;
    REG32(MPU_RASR) = on ? G3_OUT_WIN_RASR : 0u;
    REG32(MPU_RNR)  = 12u;
    cpu_dsb(); cpu_isb(); cpu_irq_on();
}

/* The four paths have the same delay only with the same path mode. The mode is the whole part of a delay the radio's start-up
 * calibration measures, the rest a 4-tap filter; all four come out at 4 +- 0.025 samples, so the mode follows the sign of a tiny
 * offset and differs between antennas and starts. An antenna in mode 3 is moved to mode 2 with its filter one tap later: the
 * same delay. Into the result copy too, which the firmware copies into the table again; a radio start brings the calibration
 * back. (Measured on goggles by the original's authors, 2026-12-09.) */
COLD static void pk_cal_align(void)
{
    for (uint32_t i = 0; i < ANTENNAS; i++) {
        const uint32_t t = TG_CAL_MODE_G2 + i * 0x1cu, r = TG_CAL_RESULT_G2 + i * 0x24u;
        const uint32_t e = REG32(t);
        if ((e & 0xffffu) || ((e >> 16) & 0xffu) != 3u) continue;    /* not calibrated, or mode 2 already */
        const uint32_t w1 = REG32(t + 4u), w2 = REG32(t + 8u);
        const int32_t c0 = (int16_t)(w1 & 0xffffu), c1 = (int16_t)(w1 >> 16), c2 = (int16_t)(w2 & 0xffffu), c3 = (int16_t)(w2 >> 16);
        const int32_t t3 = c2 + c3;
        if (t3 > 511 || t3 < -512) continue;
        /* + 0x90 receive mode, + 0x94.. taps, + 0xb0 valid */
        if ((REG32(r + 0x90u) & 0xffu) == 3u && REG32(r + 0xb0u)) {
            REG32(r + 0x90u) = (REG32(r + 0x90u) & ~0xffu) | 2u;
            REG32(r + 0x94u) = 0u;
            REG32(r + 0x98u) = (uint32_t)c0;
            REG32(r + 0x9cu) = (uint32_t)c1;
            REG32(r + 0xa0u) = (uint32_t)t3;
        }
        REG32(t + 4u) = (uint32_t)c0 << 16;
        REG32(t + 8u) = ((uint32_t)c1 & 0xffffu) | (uint32_t)t3 << 16;
        REG32(t) = (e & ~0xff0000u) | 2u << 16;
        g_win_old = WIN_PREPARED;
    }
}

static cp_ctrl_t *cp_page(void) { return (cp_ctrl_t *)(uintptr_t)G3_CP_CTRL; }

/* A job for the second core. 0: it is not there, or still owes an answer */
COLD static uint32_t cp_job(uint32_t op, uint32_t rd, uint32_t first, uint32_t n)
{
    cp_ctrl_t *const c = cp_page();
    const ap_mrc4_t *const m = four_state();
    if (c->cp_ready != CP_READY_MAGIC || (g_cp_pending && c->done_seq != g_cp_pending)) return 0u;
    uint32_t seq = c->req_seq + 1u;
    if (seq == 0u) seq = 1u;
    c->op = op;
    c->rd = rd;
    c->first = first;
    c->n = n;
    c->shift = m->shift;
    c->segs = m->segs;
    for (uint32_t i = 0; op == CP_OP_MRC4 && i < m->segs; i++) {
        c->seg[i].end = m->seg[i].end;
        for (uint32_t k = 0; k < 6u; k++) c->seg[i].w[k] = m->seg[i].w[k];
    }
    c->active = 1u;
    c->magic = CP_CTRL_MAGIC;
    cpu_dsb();
    c->req_seq = seq;
    g_cp_pending = seq;
    return seq;
}

COLD static int cp_wait(void)
{
    const uint32_t t0 = XTASK_GET_TICK();
    while (cp_page()->done_seq != g_cp_pending) {
        const uint32_t dt = XTASK_GET_TICK() - t0;
        if (dt > FOUR_CP_TICKS) return 0;
        if (dt >= 10u) VTASK_DELAY(1);
    }
    g_cp_pending = 0u;
    cpu_dsb();
    return 1;
}

/* The second core may sleep */
COLD static void cp_let_go(void) { cp_page()->active = 0u; }

/* Weights and level for the n samples at *rd, the second core set to its part of them, and this core's part into dst. Returns the
 * level as pk_pack does, the highest of the four antennas, or -1 if the second core does not take the job. */
static int32_t pk_four(uint32_t *rd, uint32_t n, uint8_t *dst)
{
    const uint32_t *const ring = (const uint32_t *)(uintptr_t)PK_RING_BASE;
    const uint32_t own = n < FOUR_OWN ? n : FOUR_OWN;
    ap_mrc4_t *const m = four_state();
    pk_dcache_all(SCB_DCCISW);          /* the ring's lines in the cache are older than what the DMA wrote */
    ap_mrc4_frame(m, ring, PK_RING_LEN, *rd, n);
    if (n > own && !cp_job(CP_OP_MRC4, *rd, own, n - own)) return -1;
    ap_mrc4_iq88_ring(m->seg, m->shift, ring, PK_RING_LEN, *rd, 0u, own, dst);
    *rd = (*rd + n * PK_STEP) % PK_RING_LEN;
    return (int32_t)(m->peak << OIPC_HOOK_SHIFT);
}

/* The second core's part of a frame, when it is done */
static int pk_four_send(void *dev, uint32_t bytes, uint32_t *cp_cycles)
{
    if (g_cp_pending) {
        if (!cp_wait()) return -1;
        *cp_cycles = cp_page()->last_cycles;
        pk_dcache_all(SCB_DCCISW);      /* nothing of the frame before, read ahead */
    }
    return usb_send_all(dev, (const uint8_t *)(uintptr_t)G3_CP_OUT, bytes);
}

/* Samples after the receive filter, into a ring of PK_RING_LEN */
COLD static void pk_ring_arm(uint32_t base, uint32_t ant_mask)
{
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    cpu_dsb();
    VTASK_DELAY(2);

    REG32(base + 0x38u) = 0u;
    REG32(base + 0x20u) = 0x55aau;
    REG32(base + 0x24u) = 0x00103100u;
    REG32(base + 0x28u) = PK_RING_LEN;
    REG32(base + 0x2cu) = PK_RING_BASE;
    (void)REG32(base + 0x5cu);
    REG32(base + 0x5cu) = 0u;
    REG32(base + 0x30u) = 1u;
    cpu_isb(); cpu_dsb();
    REG32(base + 0x30u) = 0u;

    REG32(L1C_RXDFE_DUMP_CTL + 0x04u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x08u) = 0xffffu;
    REG32(L1C_RXDFE_DUMP_CTL + 0x0cu) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x10u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x14u) = 0u;
    REG32(L1C_RXDFE_DUMP_CTL + 0x20u) = 0u;
    cpu_dsb();
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = DUMP_CTL(ant_mask);

    for (uint32_t w = 0; w < 100u; w++) {
        const uint32_t cur = REG32(base + 0x5cu);
        if (cur >= PK_RING_BASE && cur < PK_RING_BASE + PK_RING_LEN) break;
        VTASK_DELAY(1);
    }
}

COLD static void pk_ring_stop(uint32_t base)
{
    search_release();
    REG32(L1C_RXDFE_DUMP_CTL + 0x00u) = 0u;
    REG32(base + 0x38u) = 1u;
    cpu_dsb(); cpu_isb();
    g_pk_armed = 0u;
}

/* Is the ring still the one a packed stream armed? (Any other capture command re-arms it
 * with its own geometry or stops it.) */
static int pk_ring_is_ours(uint32_t base)
{
    const uint32_t wr = REG32(base + 0x5cu);
    return g_pk_armed &&
           REG32(base + 0x28u) == PK_RING_LEN && REG32(base + 0x2cu) == PK_RING_BASE &&
           (REG32(L1C_RXDFE_DUMP_CTL + 0x00u) & 1u) != 0u &&
           wr >= PK_RING_BASE && wr < PK_RING_BASE + PK_RING_LEN;
}

/* Pack n samples from ring offset *rd into dst, following the ring around its end.
 * Returns the level (max |I|, |Q| of a sparse scan).
 * The 8 KiB D-cache is cleaned and emptied by set and way (256 operations) rather than the span
 * invalidated by line (one per 32 bytes: 4088 per frame at bw=5): 25.2 against 21.5 core cycles
 * per sample at bw=5 (measured 2026-12-08, with a 4 + 4 bit packer). Cleaning keeps what
 * the frame buffer already holds when a span follows the ring around its end. */
static uint32_t pk_pack(uint32_t *rd, uint32_t n, uint32_t cached, uint8_t *dst)
{
    uint32_t pk = 0u, off = *rd;
    while (n > 0u) {
        uint32_t span = (PK_RING_LEN - off) / PK_STEP;
        if (span == 0u) { off = 0u; continue; }
        if (span > n) span = n;
        /* the ring's lines in the cache are older than what the DMA wrote */
        if (cached) pk_dcache_all(SCB_DCCISW);
        const uint32_t p = iqp_pack_iq88((const uint32_t *)(uintptr_t)(PK_RING_BASE + off), span, dst);
        if (p > pk) pk = p;
        dst += span * 2u;
        n   -= span;
        off += span * PK_STEP;
        if (off >= PK_RING_LEN) off = 0u;
    }
    *rd = off;
    return pk;
}

/* A fresh start: the ring stopped, then the filters and the bandwidth code, then armed. L1C accepts the codes 4 (10 MHz)
 * and 5 (20 MHz) only; 3 and 6 halt it. 0: the receiver's oscillator cannot be turned as asked, and nothing is armed;
 * every sample would be half a megahertz off. (Without the wide filters the stream is still a good one.) */
COLD static int pk_start(uint32_t base, uint32_t ant_mask, uint32_t flags, uint32_t rf_changed)
{
    pk_ring_stop(base);
    (void)l1c_set_rx_wideband((flags & IQP_F_WIDE_RF) != 0u);
    if (!l1c_set_rx_nco_500k((flags & IQP_F_NCO_500K) != 0u) && (flags & IQP_F_NCO_500K)) return 0;

    if (REG32(G3_SCAN_SLOT0_A) >> 16 != 5u || rf_changed) g_win_old = WIN_PREPARED;
    /* If already parked at bw=5 and the filters or the NCO changed, bounce bw=4 -> bw=5 so L1C is guaranteed to rebuild
     * the receiver's descriptors and to send the filter setting to the radio chip again. */
    if (rf_changed && (((REG32(L1C_RF_CUR_NF) >> 16) & 0xffu) == 5u)) {
        (void)set_bw_code(4u);
        VTASK_DELAY(25);
    }
    (void)set_bw_code(5u);
    if (code_swap(L1C_RX_COUNT, L1C_RX_COUNT_STOCK, L1C_RX_COUNT_ALL)) g_win_old = WIN_PREPARED;
    if (REG32(L1C_SEARCH_STATE_REG) == 2u) {
        REG32(L1C_SEARCH_STATE_REG) = 1u;
        cpu_dsb();
    }
    g_win.on = g_win.still = 0u;
    for (uint32_t i = 0; i < 60u; i++) { VTASK_DELAY(1); win_watch(); }
    if (flags & IQP_F_HOLD) search_hold(600u);
    pk_ring_arm(base, ant_mask);
    return 1;
}

COLD static void pk_stats_init(struct iqp_stats *st)
{
    volatile uint32_t *w = (volatile uint32_t *)st;     /* no memset in this image */
    for (uint32_t i = 0; i < sizeof(*st) / 4u; i++) w[i] = 0u;
    st->magic = IQP_STATS_MAGIC;
}

/* ---- Receiver pauses ----
 * The stock radio stops the receiver for whole milliseconds (6, 9 or 14 at a time, about
 * 13 times a second on the G3): the DMA's write pointer then stands at a subframe boundary
 * and the samples of that time are never written. The stream says where and for how long,
 * so that the video decoder can keep its line and field timing across the hole.
 * A pause is measured from the write pointer alone: whenever it is observed, the time since
 * the last observation less the time the DMA needed for the bytes written in between is
 * time it stood still. */
static struct {
    uint32_t valid;
    uint32_t w, t;          /* last observation: ring offset of the write pointer, core cycles */
    uint32_t cpt;           /* core cycles per millisecond */
    uint32_t c4k;           /* core cycles in which the DMA writes 4096 ring bytes */
    int32_t  acc;           /* cycles the pointer has stood still */
    uint32_t open;          /* a pause is being measured */
    uint32_t stood;         /* ... and the pointer has been seen standing */
    uint32_t pos;           /* ring offset it happened at */
    uint32_t pend_ms;       /* a finished pause not yet passed on to the stream (0 = none) */
    uint32_t pend_pos;
} g_pk_gw;

static void pk_gap_watch(uint32_t wr, uint32_t now)
{
    if (!g_pk_gw.valid) {
        g_pk_gw.valid = 1u; g_pk_gw.w = wr; g_pk_gw.t = now;
        g_pk_gw.acc = 0; g_pk_gw.open = 0u;
        return;
    }
    const uint32_t dw = (wr >= g_pk_gw.w) ? wr - g_pk_gw.w : wr + PK_RING_LEN - g_pk_gw.w;
    const uint32_t dt = now - g_pk_gw.t;
    g_pk_gw.w = wr;
    g_pk_gw.t = now;
    if (dt > (PK_RING_LEN / PK_SUBFRAME - 1u) * g_pk_gw.cpt) {
        /* not looked at for most of a lap: the bytes written are no longer known */
        g_pk_gw.acc = 0; g_pk_gw.open = 0u;
        return;
    }
    const int32_t slack = (int32_t)dt - (int32_t)(((dw >> 6) * g_pk_gw.c4k) >> 6);
    if (!g_pk_gw.open) {
        if (slack > (int32_t)(g_pk_gw.cpt / 16u)) g_pk_gw.acc += slack;
        else                                      g_pk_gw.acc = 0;
        if (g_pk_gw.acc <= (int32_t)(g_pk_gw.cpt / 2u)) return;
        /* Half a millisecond unaccounted for. If the pointer stands, it stands where the
         * pause began (measured: 0, 32 or 64 bytes past a subframe boundary); if it moved,
         * the pause began at the last boundary and may or may not be over: the next
         * observation tells. */
        g_pk_gw.open = 1u;
        g_pk_gw.stood = (dw == 0u) ? 1u : 0u;
        g_pk_gw.pos = (dw == 0u) ? (wr & ~15u) : wr - wr % PK_SUBFRAME;
        return;
    }
    g_pk_gw.acc += slack;
    if (dw == 0u) {
        if (!g_pk_gw.stood) { g_pk_gw.stood = 1u; g_pk_gw.pos = wr & ~15u; }
        return;
    }
    const uint32_t ms = ((uint32_t)g_pk_gw.acc + g_pk_gw.cpt / 2u) / g_pk_gw.cpt;
    if (ms > 0u) {
        /* (a pause still waiting to be passed on cannot happen: they are 30 ms apart) */
        g_pk_gw.pend_ms  = ms;
        g_pk_gw.pend_pos = g_pk_gw.pos;
    }
    g_pk_gw.open = 0u;
    g_pk_gw.acc = 0;
}

/* Until `cycles` after `from`. A round takes more than 4 of them: ends also if the counter stands still. */
static void pk_spin(uint32_t from, uint32_t cycles)
{
    for (uint32_t i = 0; i < cycles / 4u && REG32(DWT_CYCCNT) - from < cycles; i++) { }
}

#define PK_CPT   620000u        /* core cycles of a ms, about, where they cannot be measured */
#define PK_LATE  5u              /* a frame may be this part of a ms late for the sake of the other tasks */
static uint32_t g_pk_tick;      /* core cycles at a tick */
#define PK_BUSY_MAX 16u         /* frames without a pause of a tick */
#define PK_SPINS 4u             /* short waits for one frame, then a tick: the writer may have stopped */

COLD static void run_iq_stream_packed(void *dev, const struct stream_req *rq)
{
    const uint32_t base = IQ_DUMP_BASE;
    const uint32_t n = rq->n, flags = rq->flags, frames = rq->frames, frame_bytes = rq->frame_bytes;
    const uint32_t cached = (flags & IQP_F_CACHED) ? 1u : 0u;
    uint8_t *const buf = g_pk_fast ? g_pk_fast : cached ? (uint8_t *)(uintptr_t)PK_OUT_CACHED : g_stream_buf;
    const uint32_t buf_cached = cached && !g_pk_fast;
    const uint32_t rf_cfg = flags & (IQP_F_WIDE_RF | IQP_F_NCO_500K);
    const uint32_t own_bytes = rq->four && frame_bytes > FOUR_OWN_BYTES ? FOUR_OWN_BYTES : frame_bytes;

    /* before anything on the radio is touched: does the second core's program answer? */
    if (rq->four && !(cp_job(CP_OP_NOP, 0u, 0u, 0u) && cp_wait())) {
        send_rsp(dev, CMD_IQ_STREAM_PACKED, 0u, NULL, 0u);
        return;
    }
    const uint32_t resumed = ((flags & IQP_F_CONTINUE) && pk_ring_is_ours(base) && g_pk_ant == rq->ant &&
                              g_pk_rf_cfg == rf_cfg) ? 1u : 0u;
    pk_cycle_counter_start();
    if (g_pk_gw.cpt == 0u) {
        /* once, and before the ring is armed: this takes 8 ms, a whole lap */
        uint32_t c = 0u;
        for (int i = 0; i < 4; i++) c += pk_cycles_per_tick();
        g_pk_gw.cpt = c >= 4u ? c / 4u : PK_CPT;    /* divided by below: never 0, even if the counter stands still */
    }
    if (!resumed) {
        g_pk_gw.c4k = (g_pk_gw.cpt * 64u) / (PK_SUBFRAME / 64u);
        const uint32_t rf_changed = (g_pk_rf_cfg != rf_cfg) ? 1u : 0u;
        if (rq->four) {
            pk_cal_align();
            ap_mrc4_reset(four_state());
        }
        if (!pk_start(base, rq->ant, flags, rf_changed)) {
            l1c_restore_rx_stock();
            if (rq->four) cp_let_go();
            send_rsp(dev, CMD_IQ_STREAM_PACKED, 0u, NULL, 0u);
            return;
        }
        g_pk_rf_cfg = rf_cfg;
        g_pk_ant = rq->ant;
        g_pk_rd = 0u;
        g_pk_gw.valid = 0u;
        g_pk_gw.pend_ms = 0u;
    } else if (flags & IQP_F_HOLD) {
        search_hold(0u);        /* a tune between two chunks released it */
    }
    g_pk_armed = 1u;

    struct iqp_stats st;
    pk_stats_init(&st);
    const uint32_t t0 = XTASK_GET_TICK();
    const struct odji_rsp hdr = { ODJI_MAGIC, CMD_IQ_STREAM_PACKED, IQP_STATUS(n, IQP_FMT_IQ88_30M, resumed) | (rq->four ? OIPC_HOOK_STATUS_FOUR : 0u),
                                  stream_req_bytes(rq) };
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) {
        pk_ring_stop(base);
        if (rq->four) cp_let_go();
        return;
    }

    if (cached) pk_cache_on();
    if (rq->four) pk_four_window(1);
    st.ccr = REG32(SCB_CCR);

    uint32_t rd = g_pk_rd, lost = 0u, gap = 0u, stalls = 0u, spins = 0u, busy = 0u;
    uint64_t cycles = 0u, usb_cycles = 0u, cp_cycles = 0u;
    int ok = 1;
    while (st.frames < frames) {
        const uint32_t wr = REG32(base + 0x5cu);
        const uint32_t now = REG32(DWT_CYCCNT);
        if (wr < PK_RING_BASE || wr >= PK_RING_BASE + PK_RING_LEN) {
            VTASK_DELAY(1);
            if (++stalls > 500u) { ok = 0; break; }
            continue;
        }
        pk_gap_watch(wr - PK_RING_BASE, now);
        /* whole samples (a pause leaves the pointer 0, 32 or 64 bytes past a
         * subframe boundary, and the frame before it ends exactly there) */
        const uint32_t wr_off = (wr - PK_RING_BASE) & ~15u;
        uint32_t avail = (wr_off >= rd) ? (wr_off - rd) : (PK_RING_LEN - rd + wr_off);
        if (avail > st.max_backlog) st.max_backlog = avail;
        /* The writer is about to lap the reader: skip ahead and tell the receiver how much */
        if (avail > (PK_RING_LEN * 3u) / 4u) {
            const uint32_t keep = PK_RING_LEN / 4u;
            lost += (avail - keep) / PK_STEP;
            rd = (wr_off + PK_RING_LEN - keep) % PK_RING_LEN;
            avail = keep;
        }
        /* A receiver pause lies ahead: the frame that reaches it ends there, and the next
         * one says how many samples the pause swallowed. While the pause is still being
         * measured, nothing past it is read. */
        uint32_t take = n, hold = 0u;
        if (g_pk_gw.open || g_pk_gw.pend_ms != 0u) {
            const uint32_t at = g_pk_gw.open ? g_pk_gw.pos : g_pk_gw.pend_pos;
            const uint32_t d = (at >= rd) ? at - rd : at + PK_RING_LEN - rd;
            if (d == 0u || d > avail) {         /* reached (or skipped over by an overrun) */
                if (g_pk_gw.open) {
                    hold = (d == 0u) ? 1u : 0u;
                } else {
                    gap += g_pk_gw.pend_ms * PK_SPMS;
                    st.pauses++;
                    g_pk_gw.pend_ms = 0u;
                }
            } else if (d < n * PK_STEP) {
                take = d / PK_STEP;
            }
        }
        const uint32_t need_take = take * PK_STEP;
        /* When the ring never runs dry (at bw=5 when the packer is behind) the task would never sleep, and about 5.4 s
         * later the radio resets and leaves USB (measured 6 of 6 times 2026-12-08; with a sleep every 16 frames, none in
         * 45 s). */
        if (busy > PK_BUSY_MAX) {
            busy = 0u;
            VTASK_DELAY(1);
            g_pk_tick = REG32(DWT_CYCCNT);
            continue;
        }
        if (hold || avail < need_take) {
            /* Packing and sending a frame takes most of its time, so the next one is nearly there, but a delay lasts until the next
             * tick and makes it up to 1 ms late. So only if that tick comes soon after the frame; otherwise wait here. Not
             * always: without any delay the radio restarts after 5 s (measured), its other tasks need the core too. */
            const uint32_t left = (((need_take - (hold ? 0u : avail)) >> 6) * g_pk_gw.c4k) >> 6;
            const uint32_t tick = g_pk_gw.cpt - (now - g_pk_tick) % g_pk_gw.cpt;       /* cycles until the next one */
            const uint32_t sleep_now = tick >= left && tick - left < g_pk_gw.cpt / PK_LATE;
            if (hold || spins >= PK_SPINS || left > g_pk_gw.cpt * 3u / 8u || sleep_now) {
                spins = 0u;
                busy = 0u;
                VTASK_DELAY(1);
                g_pk_tick = REG32(DWT_CYCCNT);
                if (++stalls > 500u) { ok = 0; break; }
            } else {
                spins++;
                pk_spin(now, left + 64u);
            }
            continue;
        }
        spins = 0u;
        stalls = 0u;
        busy++;

        struct iqp_frame_hdr *const fh = (struct iqp_frame_hdr *)(void *)buf;
        const uint32_t c0 = REG32(DWT_CYCCNT);
        const int32_t four = rq->four ? pk_four(&rd, take, buf + sizeof(*fh)) : 0;
        if (four < 0) { ok = 0; break; }
        const uint32_t peak = rq->four ? (uint32_t)four : pk_pack(&rd, take, cached, buf + sizeof(*fh));
        cycles += (uint32_t)(REG32(DWT_CYCCNT) - c0);
        fh->magic = IQP_MAGIC;
        fh->seq   = g_pk_seq++;
        fh->fmt   = (uint8_t)(IQP_FMT_IQ88_30M | (gap ? IQP_FMT_PAUSE : 0u));
        fh->shift = OIPC_HOOK_SHIFT;
        fh->n     = (uint16_t)take;
        fh->peak  = (uint16_t)(peak > 0xffffu ? 0xffffu : peak);
        fh->lost  = lost + gap;
        st.lost += lost;
        st.paused += gap;
        lost = 0u;
        gap = 0u;
        if (buf_cached) pk_dcache_clean((uint32_t)(uintptr_t)buf, own_bytes);
        const uint32_t c1 = REG32(DWT_CYCCNT);
        int sent = usb_send_all(dev, buf, own_bytes);
        if (sent >= 0 && own_bytes < frame_bytes) {
            uint32_t cp = 0u;
            sent = pk_four_send(dev, frame_bytes - own_bytes, &cp);
            cp_cycles += cp;
        }
        usb_cycles += (uint32_t)(REG32(DWT_CYCCNT) - c1);
        if (sent < 0) { ok = 0; break; }
        st.frames++;
        st.samples += take;
    }

    if (rq->four && g_cp_pending) (void)cp_wait();              /* USB failed: the second core reads the ring to its part's end */
    if (cached) pk_cache_off();
    if (rq->four) pk_four_window(0);
    if (gap != 0u) {            /* a pause found after the last frame: the next chunk passes it on */
        g_pk_gw.pend_ms  = gap / PK_SPMS;
        g_pk_gw.pend_pos = rd;
        st.pauses--;
    }
    g_pk_rd = rd;
    if (!ok || !(flags & IQP_F_KEEP)) {
        pk_ring_stop(base);
        if (rq->four) cp_let_go();
    }

    st.ticks = XTASK_GET_TICK() - t0;
    st.pack_cycles_lo = (uint32_t)cycles;
    st.pack_cycles_hi = (uint32_t)(cycles >> 32);
    st.usb_cycles_lo = (uint32_t)usb_cycles;
    st.usb_cycles_hi = (uint32_t)(usb_cycles >> 32);
    st.cp_cycles_lo = (uint32_t)cp_cycles;
    st.cp_cycles_hi = (uint32_t)(cp_cycles >> 32);
    st.cycles_per_tick = g_pk_gw.cpt;
    if (ok) {
        pk_read_meters();
        for (uint32_t i = 0u; i < ANTENNAS; i++) st.ant_pwr[i] = g_pk_pwr.x[i];
        /* frames the receiver still expects are not coming if we bailed out; the stats
         * trailer is only meaningful after a complete stream */
        usb_send_all(dev, (const uint8_t *)&st, sizeof(st));
    }
}

COLD static int usb_send_all(void *dev, const uint8_t *src, uint32_t len)
{
    uint32_t sent = 0;
    uint32_t retries = 0;
    while (sent < len) {
        uint32_t chunk = len - sent;
        if (chunk > 65536u) chunk = 65536u;
        int n = DEV_WRITE(dev, 0, src + sent, chunk);
        if (n > 0) {
            sent += (uint32_t)n;
            retries = 0;
        } else {
            if (++retries > 500u) return -1;
            VTASK_DELAY(1);
        }
    }
    return (int)sent;
}

/* The USB driver sends usb0bulk10's IN data from a pool of five 2 KiB buffers, one transfer and one
 * zero-length packet per buffer, each with an interrupt: about 31 MB/s. Pointed at bigger buffers in
 * LK SRAM nobody uses, the same writes go out in 32 KiB transfers: 94 MB/s with 8 KiB frames, measured
 * 2026-12-09 (fw 01.00.1600). Each pool entry is node + 0x10 and holds the data pointer, then the
 * capacity at +8. Only a pool exactly as stock leaves it is changed. */

COLD static uint32_t usb_pool_widen(void)
{
    if (REG32(USB_POOL + 4u * USB_POOL_NODES) != USB_NODE_SIZE) return 0u;
    for (uint32_t i = 0; i < USB_POOL_NODES; i++) {
        const uint32_t e = REG32(USB_POOL + 4u * i);
        if (e < USB_NODE_FIRST || e >= USB_BIG_BASE || (e & 3u)) return 0u;
        if (REG32(e - 0x0cu) != USB_NODE_SIZE || REG32(e + 0x28u) != USB_NODE_MAGIC) return 0u;
        if (REG32(e) == USB_BIG_BASE + i * USB_BIG_CAP && REG32(e + 8u) == USB_BIG_CAP) continue;   /* done before */
        if (REG32(e) != e + 0x34u || REG32(e + 8u) != USB_NODE_CAP) return 0u;
    }
    for (uint32_t i = 0; i < USB_POOL_NODES; i++) {
        const uint32_t e = REG32(USB_POOL + 4u * i);
        cpu_irq_off();
        REG32(e) = USB_BIG_BASE + i * USB_BIG_CAP;
        REG32(e + 8u) = USB_BIG_CAP;
        cpu_dsb(); cpu_irq_on();
    }
    return 1u;
}

COLD static void send_rsp(void *dev, uint32_t cmd, uint32_t status,
                          const void *payload, uint32_t len)
{
    struct odji_rsp hdr;
    hdr.magic  = ODJI_MAGIC;
    hdr.cmd    = cmd;
    hdr.status = status;
    hdr.len    = len;
    if (usb_send_all(dev, (const uint8_t *)&hdr, sizeof(hdr)) < 0) return;
    if (len > 0 && payload != NULL) {
        usb_send_all(dev, (const uint8_t *)payload, len);
    }
}

COLD static void odji_sdr_task(void *arg);
static void odji_sdr_task_big(void *arg)
{
    uint8_t fast[PK_FAST_LEN] __attribute__((aligned(32)));
    if (((uintptr_t)fast >> 20) == 0x200u) g_pk_fast = fast;
    odji_sdr_task(arg);
}

COLD static void odji_sdr_task(void *arg)
{
    (void)arg;
    VTASK_DELAY(300);

    void *dev = NULL;
    for (int i = 0; i < 50 && !dev; i++) {
        dev = DEV_FIND_NAME("usb0bulk10");
        if (!dev) VTASK_DELAY(200);
    }
    if (!dev) {
        for (;;) VTASK_DELAY(1000);
    }

    uint32_t dev_id = *(uint32_t *)((uint8_t *)dev + 12);
    void *opened = DEV_OPEN_ID(dev_id, 3u);
    if (!opened) {
        for (;;) VTASK_DELAY(1000);
    }

    for (;;) {
        int n = DEV_READ(opened, 0, g_rx_buf, sizeof(g_rx_buf));
        if (n < 0) {
            VTASK_DELAY(20);
            continue;
        }
        if (n < (int)sizeof(struct odji_req)) {
            continue;
        }

        const struct odji_req *req = (const struct odji_req *)g_rx_buf;
        if (req->magic != ODJI_MAGIC) {
            continue;
        }
        if (!g_usb_wide) g_usb_wide = usb_pool_widen();

        switch (req->cmd) {
        case CMD_PING: {
            uint32_t info[9];
            info[0] = XTASK_GET_TICK();
            info[1] = REG32(IQ_DUMP_BASE + 0x00u);
            info[2] = REG32(IQ_DUMP_BASE + 0x24u);
            info[3] = REG32(IQ_DUMP_BASE + 0x2cu);
            info[4] = REG32(G3_PING_REG0);
            info[5] = REG32(G3_PING_REG1);
            info[OIPC_HOOK_PING_ENGINE] = REG32(L1C_DUMP_BASE_PTR);
            info[OIPC_HOOK_PING_USB_WIDE] = g_usb_wide;
            info[OIPC_HOOK_PING_FAST] = (uint32_t)(uintptr_t)g_pk_fast;
            send_rsp(opened, CMD_PING, OIPC_HOOK_PROTO, info, sizeof(info));
            break;
        }
        case CMD_READ_MEM: {
            uint32_t addr = req->a0;
            uint32_t len  = req->a1;
            if (len > READ_MAX) len = READ_MAX;
            send_rsp(opened, CMD_READ_MEM, 0u, (const void *)(uintptr_t)addr, len);
            break;
        }
        case CMD_W32_BATCH: {
            uint32_t pairs = req->a0;
            /* all that it announces, or nothing: the rest of the buffer is an older request's */
            if (pairs > 64u || (uint32_t)n < sizeof(struct odji_req) + pairs * 8u) pairs = 0u;
            const uint32_t *kv = (const uint32_t *)(g_rx_buf + sizeof(struct odji_req));
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < pairs; i++) {
                uint32_t a = kv[i * 2u] & ~3u;
                if (is_write_forbidden(a)) continue;
                REG32(a) = kv[i * 2u + 1u];
                ok++;
            }
            send_rsp(opened, CMD_W32_BATCH, ok, NULL, 0u);
            break;
        }
        case CMD_TUNE_5G: {
            uint32_t nf = req->a0 & 0xffffu;
            if (!is_valid_nf(nf)) {
                uint32_t err = 0xe0000002u;
                send_rsp(opened, CMD_TUNE_5G, err, &err, 4u);
                break;
            }
            uint32_t ms = 0u;
            uint32_t cur = tune_5g_sync(nf, &ms);
            uint32_t res[2] = { cur, ms };
            send_rsp(opened, CMD_TUNE_5G, (cur == nf) ? 0u : 0xe0000003u, res, sizeof(res));
            break;
        }
        case CMD_IQ_STREAM_PACKED: {
            struct stream_req rq;
            if (stream_req_parse(&rq, req->a0, req->a1, req->a2, req->a3)) run_iq_stream_packed(opened, &rq);
            else send_rsp(opened, CMD_IQ_STREAM_PACKED, 0u, NULL, 0u);
            break;
        }
        case CMD_RESTORE_DIGITAL: {
            restore_digital_stock();
            uint32_t ok = REG32(G3_SCAN_SLOT0_A);
            send_rsp(opened, CMD_RESTORE_DIGITAL, 0u, &ok, 4u);
            break;
        }
        default:
            send_rsp(opened, req->cmd, 0xdead0001u, NULL, 0u);
            break;
        }
    }
}

__attribute__((section(".text.entry")))
int odji_omc_hook(void)
{
    /* Map SHARERAM 0x73000000..0x733fffff RW via R12 and L1C ITCM 0x71000000..0x710fffff RW via R15 */
    map_shareram_mpu_r12();
    map_l1c_itcm_mpu_r15();

    /* Zero .bss in already-RW former LK SRAM (0x61180000, MPU R4) */
    extern uint32_t __bss_start, __bss_end;
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) {
        *p = 0u;
    }

    int ret = STOCK_OMC_INIT();

    struct kal_task_attr attr;
    attr.name       = "odji_sdr";
    attr.stack_buf  = NULL;
    attr.stack_size = 0x1000u + PK_FAST_LEN + 0x400u;
    attr.priority   = 0x1au;
    attr.flags      = 0u;
    attr.entry      = odji_sdr_task_big;
    attr.arg        = NULL;
    attr.rsv[0]     = 0u;
    attr.rsv[1]     = 0u;
    attr.rsv[2]     = 0u;

    (void)KAL_TASK_CREATE(&g_task_handle, &attr);
    if (!g_task_handle) {               /* no room for the big stack: as before */
        attr.stack_size = 0x1000u;
        attr.entry = odji_sdr_task;
        (void)KAL_TASK_CREATE(&g_task_handle, &attr);
    }
    return ret;
}
