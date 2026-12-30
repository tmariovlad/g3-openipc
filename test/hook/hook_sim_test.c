// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The hook as it is, on a simulated radio (radio_sim.h): requests in, answers and the registers looked at.
 * With an argument: no test, but the log of what the hook does to the radio, in its order. test/lane-o-hook.sh compares it
 * with the stored one, test/hook/hook_log.txt.
 */
#include <math.h>
#include "radio_sim.h"
#include "hook.c"
#include "cp_hook.c"

static int bad;
static const char *now;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s, line %d: %s: ", now, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

static uint8_t  rq_buf[8192];
static uint32_t rq_len[32], rq_n, rq_at;

static void radio(const char *what)
{
    now = what;
    sim_start(2284u);
    rq_n = rq_at = 0u;
    /* the hook's own memory, as its start function clears it */
    g_task_handle = NULL; g_pk_fast = NULL;
    g_usb_wide = 0u; g_pk_rf_cfg = 0u; g_pk_armed = 0u; g_pk_ant = 0u; g_pk_rd = 0u; g_pk_seq = 0u;
    g_rx_on = g_rx_asked = g_win_old = 0u;
    g_cp_pending = 0u;
    memset(&g_mrc_slow, 0, sizeof(g_mrc_slow));
    memset(&g_win, 0, sizeof(g_win)); memset(&g_pk_gw, 0, sizeof(g_pk_gw)); memset(&g_pk_pwr, 0, sizeof(g_pk_pwr));
}

static void ask(uint32_t cmd, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, const uint32_t *more, uint32_t words)
{
    const uint32_t h[6] = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    memcpy(rq_buf + rq_at, h, sizeof(h));
    if (words) memcpy(rq_buf + rq_at + sizeof(h), more, words * 4u);
    rq_len[rq_n++] = (uint32_t)sizeof(h) + words * 4u;
    rq_at += (uint32_t)sizeof(h) + words * 4u;
}

/* What was asked for since the last run: by the task that the start function made, if that ran, or by the task alone */
static void run(void)
{
    sim.req = rq_buf; sim.req_len = rq_len; sim.req_n = rq_n; sim.req_i = 0u;
    sim.out_len = 0u;
    if (sim.entry) sim_run_task();
    else if (!setjmp(sim.done)) odji_sdr_task(NULL);
    rq_n = rq_at = 0u;
}

/* the answer at *at, and past it with its payload */
static struct odji_rsp answer(size_t *at, uint32_t cmd)
{
    struct odji_rsp r = { 0u, 0u, 0u, 0u };
    CHECK(*at + sizeof(r) <= sim.out_len, "no answer");
    if (*at + sizeof(r) > sim.out_len) return r;
    memcpy(&r, sim.out + *at, sizeof(r));
    CHECK(r.magic == ODJI_MAGIC && r.cmd == cmd, "magic %08x command %u", (unsigned)r.magic, (unsigned)r.cmd);
    *at += sizeof(r) + r.len;
    return r;
}

static uint32_t word(size_t at) { uint32_t v = 0u; if (at + 4u <= sim.out_len) memcpy(&v, sim.out + at, 4); return v; }

/* No register was even looked at that the rule refuses, but for those a receiver needs: the capture engine's, the power
 * meters, the converter clock, and the two of a ping. (Reading is harmless; this shows that nothing else is near.) */
static void registers_ok(void)
{
    for (uint32_t i = 0; i < sim.regs; i++) {
        const uint32_t a = sim.reg_addr[i];
        const int known = (a >= sim.base && a <= sim.base + 0x5cu) || a == AFE_PLL_FBDIV_REG || a == G3_PING_REG0 || a == G3_PING_REG1 ||
                          ((a & 0xffff0fffu) == (TG_RXDFE_TICKS_BASE & 0xffff0fffu)) || ((a & 0xffff0fffu) == (TG_RXDFE_POWER_BASE & 0xffff0fffu));
        CHECK(known || !is_write_forbidden(a), "register 0x%08x", (unsigned)a);
    }
    CHECK(*sim_reg(AFE_PLL_FBDIV_REG) == 0x25u, "the converter clock was changed");
}

/* Follow a stream: every sample against the one the radio made at that time. Returns the samples it said were missing. */
static uint64_t next_k;
static uint32_t stream(size_t at, const struct odji_rsp *r, uint32_t frames, struct iqp_stats *st)
{
    const uint32_t n = r->status & 0xffffu, bytes = (r->len - (uint32_t)sizeof(*st)) / frames;
    uint32_t missing = 0u, wrong = 0u, paused = 0u;
    CHECK(((r->status >> 16) & 0xffu) == IQP_FMT_IQ88_30M, "status %08x", (unsigned)r->status);
    CHECK(n * 2u + 16u == bytes && bytes % 1024u == 0u, "%u samples in %u bytes", (unsigned)n, (unsigned)bytes);
    CHECK(at + r->len == sim.out_len || at + r->len < sim.out_len, "cut short");
    if (at + r->len > sim.out_len) return 0u;
    for (uint32_t f = 0; f < frames; f++) {
        struct iqp_frame_hdr h;
        const uint8_t *const p = sim.out + at + (size_t)f * bytes;
        memcpy(&h, p, sizeof(h));
        CHECK(h.magic == IQP_MAGIC && (h.fmt & 0x7fu) == IQP_FMT_IQ88_30M && h.n <= n && h.shift == OIPC_HOOK_SHIFT, "frame %u", (unsigned)f);
        next_k += h.lost; missing += h.lost;
        if (h.fmt & IQP_FMT_PAUSE) paused++;
        for (uint32_t k = 0; k < h.n && k < n; k++, next_k++) {
            const uint32_t w = sim_sample(next_k), v = iqp_b88_sat(w);
            if (v != ((uint32_t)p[16u + 2u * k] | (uint32_t)p[17u + 2u * k] << 8)) wrong++;
        }
    }
    CHECK(wrong == 0u, "%u samples are not the radio's", (unsigned)wrong);
    memcpy(st, sim.out + at + (size_t)frames * bytes, sizeof(*st));
    CHECK(st->magic == IQP_STATS_MAGIC && st->frames == frames, "trailer: magic %08x frames %u", (unsigned)st->magic, (unsigned)st->frames);
    CHECK(st->lost + st->paused == missing && (st->paused != 0u) == (paused != 0u), "trailer: lost %u paused %u, frames say %u",
          (unsigned)st->lost, (unsigned)st->paused, (unsigned)missing);
    CHECK(st->cp_cycles_lo == 0u && st->cp_cycles_hi == 0u, "the second core");
    for (unsigned i = 0; i < 4; i++) CHECK(st->unused[i] == 0u, "trailer, word %u", i);
    return missing;
}

#define F20 0x30200529u

/* From the firmware's start list on: our data cleared, DJI's start function called, the task made, a stream from it */
static void start(void)
{
    for (int big = 1; big >= 0; big--) {
        radio(big ? "start" : "start without room for the big stack");
        sim.no_big_stack = !big;
        CHECK(odji_omc_hook() == (int)SIM_INIT_SAYS && sim.inits == 1u, "omc_init called %u times", (unsigned)sim.inits);
        CHECK(sim_bss[0] == 0x5a5a5a5au && !sim_bss[1] && !sim_bss[2] && !sim_bss[3] && sim_bss[4] == 0x5a5a5a5au,
              "our data and nothing else is cleared");
        CHECK(sim.creates == (big ? 1u : 2u) && sim.entry == (big ? odji_sdr_task_big : odji_sdr_task), "%u tasks", (unsigned)sim.creates);
        CHECK(sim.stack_size >= 0x1000u + (big ? PK_FAST_LEN : 0u), "a stack of %u bytes", (unsigned)sim.stack_size);
        if (!sim.entry) return;
        ask(CMD_PING, 0, 0, 0, 0, NULL, 0);
        ask(CMD_IQ_STREAM_PACKED, 4u, 4u, 0u, F20, NULL, 0);
        run();
        const uint32_t fast = word(16u + 4u * OIPC_HOOK_PING_FAST);
        CHECK(big ? fast >> 20 == 0x200u && fast % 32u == 0u && fast == (uint32_t)(uintptr_t)g_pk_fast : fast == 0u, "the frame is at %08x", (unsigned)fast);
        size_t at = 0; struct iqp_stats st; next_k = 0u;
        (void)answer(&at, CMD_PING);
        const size_t p = at;
        const struct odji_rsp rs = answer(&at, CMD_IQ_STREAM_PACKED);
        CHECK(stream(p + 16u, &rs, 4u, &st) == 0u, "lost");
        const struct iqp_frame_hdr *const fh = big ? (const void *)g_pk_fast : (const void *)sim_ram(PK_OUT_CACHED);
        CHECK(fh->magic == IQP_MAGIC && fh->seq == 3u, "the last frame was made elsewhere");
    }
}

/* The oscillator's step for each clock the converter can have: half a megahertz in 2^32ths of that clock, in the two
 * instructions that load it. With any other clock nothing is changed and there is no stream. */
static void oscillator(void)
{
    static const uint16_t dji[4] = L1C_NCO_STOCK;
    for (uint32_t div = 0x1fu; div < 0x28u; div++) {
        radio("oscillator");
        *sim_reg(AFE_PLL_FBDIV_REG) = 0xabc000u | div;
        ask(CMD_IQ_STREAM_PACKED, 1u, 4u, 0u, F20, NULL, 0);
        run();
        size_t at = 0;
        const struct odji_rsp r = answer(&at, CMD_IQ_STREAM_PACKED);
        const uint16_t *const c = (const uint16_t *)(const void *)sim_ram(L1C_NCO_PATCH_ADDR);
        if (div != 0x25u && div != 0x21u) {
            CHECK(r.status == 0u && r.len == 0u && !memcmp(c, dji, 8) && sim.arms == 0u, "divider %x: status %08x", (unsigned)div, (unsigned)r.status);
            continue;
        }
        CHECK(r.len == 31744u + 96u, "divider %x: no stream", (unsigned)div);
        CHECK((c[0] & 0xfbf0u) == 0xf240u && (c[2] & 0xfbf0u) == 0xf2c0u && !(c[1] & 0x8f00u) && !(c[3] & 0x8f00u), "movw r0; movt r0");
        uint32_t half[2];
        for (unsigned i = 0; i < 2; i++)
            half[i] = (c[2 * i] & 0xfu) << 12 | (c[2 * i] >> 10 & 1u) << 11 | (c[2 * i + 1] >> 12 & 7u) << 8 | (c[2 * i + 1] & 0xffu);
        const double clock = 52e6 * (div + 1u) / 8.0;
        CHECK((half[1] << 16 | half[0]) == (uint32_t)lround(500e3 / clock * 4294967296.0), "divider %x: step %04x%04x", (unsigned)div, (unsigned)half[1], (unsigned)half[0]);
    }
}

static void ping_and_memory(void)
{
    radio("ping");
    ask(CMD_PING, 0, 0, 0, 0, NULL, 0);
    ask(99u, 0, 0, 0, 0, NULL, 0);
    ask(37u, 0, 0, 0, 0, NULL, 0);          /* the signal processor's requests of the original are unknown here */
    *sim_ram(0x73001000u) = 0x12345678u;
    ask(CMD_READ_MEM, 0x73001000u, 4u, 0, 0, NULL, 0);
    run();
    size_t at = 0;
    struct odji_rsp r = answer(&at, CMD_PING);
    CHECK(r.status == OIPC_HOOK_PROTO && r.len == 36u && word(16u + 4u * OIPC_HOOK_PING_FAST) == 0u, "status %08x", (unsigned)r.status);
    CHECK(word(16u + 4u * OIPC_HOOK_PING_ENGINE) == 0x50020000u && word(16u + 4u * OIPC_HOOK_PING_USB_WIDE) == 1u, "base %08x, wide %u", (unsigned)word(40u), (unsigned)word(44u));
    CHECK(answer(&at, 99u).status == 0xdead0001u, "unknown");
    CHECK(answer(&at, 37u).status == 0xdead0001u, "unknown");
    r = answer(&at, CMD_READ_MEM);
    CHECK(r.status == 0u && r.len == 4u && word(at - 4u) == 0x12345678u, "read");
    registers_ok();

    radio("ping, USB buffers of another size");
    const uint32_t last = *sim_ram(USB_POOL + 4u * (USB_POOL_NODES - 1u));
    *sim_ram(last + 8u) = 0x400u;
    ask(CMD_PING, 0, 0, 0, 0, NULL, 0);
    run();
    at = 0; answer(&at, CMD_PING);
    const uint32_t first = *sim_ram(USB_POOL);
    CHECK(word(16u + 4u * OIPC_HOOK_PING_USB_WIDE) == 0u && *sim_ram(first) == first + 0x34u && *sim_ram(first + 8u) == USB_NODE_CAP, "changed, or said to be");
}

static void writes(void)
{
    radio("batch write");
    static const uint32_t no[] = { 0x5200c814u, 0x5200c817u, 0x52000800u, 0x5200d000u, 0x52009000u, 0x52080000u, 0x480580a0u, 0x400050d0u, 0x50013150u };
    enum { N = sizeof(no) / sizeof(no[0]) };
    static uint32_t kv[2 * 65];
    kv[0] = 0x71277468u; kv[1] = 0x11u;
    kv[2] = 0x7127746fu; kv[3] = 0x22u;
    for (unsigned i = 0; i < N; i++) { kv[2 * i + 4] = no[i]; kv[2 * i + 5] = 0xffffffffu; }
    for (unsigned i = N + 2; i < 65; i++) { kv[2 * i] = 0x73001000u + 4u * i; kv[2 * i + 1] = i; }
    ask(CMD_W32_BATCH, N + 2u, 0, 0, 0, kv, 2u * (N + 2u));
    ask(CMD_W32_BATCH, 3u, 0, 0, 0, kv, 4u);         /* announces more than it brings: nothing is written */
    ask(CMD_W32_BATCH, 64u, 0, 0, 0, kv, 128u);
    ask(CMD_W32_BATCH, 65u, 0, 0, 0, kv, 130u);
    run();
    size_t at = 0;
    CHECK(answer(&at, CMD_W32_BATCH).status == 2u, "only the two that are allowed");
    CHECK(answer(&at, CMD_W32_BATCH).status == 0u, "short");
    CHECK(answer(&at, CMD_W32_BATCH).status == 64u - N, "the most a request may bring");
    CHECK(answer(&at, CMD_W32_BATCH).status == 0u, "one more");
    CHECK(*sim_ram(0x71277468u) == 0x11u && *sim_ram(0x7127746cu) == 0x22u, "written");
    for (unsigned i = 0; i < N; i++) CHECK(!sim_touched(no[i] & ~3u), "0x%08x", (unsigned)no[i]);
}

/* L1C's pointer to the capture engine lies in memory a batch write reaches. A ping shows it; it is never followed, not to the
 * amplifiers, not to the receive front end, not to a page beside the engine's */
static void pointer(void)
{
    static const uint32_t to[] = { 0x5200c000u, 0x5200d000u, 0x52080000u, 0x48059000u, 0x50013000u, 0x40005000u, 0x50020010u, 0x50021000u, 0x5002f000u,
                                    0x52040000u, 0x52041000u, 0x5204f000u, 0xfffff000u, 0u };
    for (unsigned i = 0; i < sizeof(to) / sizeof(to[0]); i++) {
        radio("capture engine's address");
        const uint32_t kv[2] = { TG_RADIO_L1C_DUMP_BASE_PTR, to[i] };
        ask(CMD_W32_BATCH, 1u, 0, 0, 0, kv, 2u);
        ask(CMD_PING, 0, 0, 0, 0, NULL, 0);
        ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20, NULL, 0);
        run();
        size_t at = 0;
        CHECK(answer(&at, CMD_W32_BATCH).status == 1u, "write");
        const size_t p = at;
        (void)answer(&at, CMD_PING);
        CHECK(word(p + 16u + 4u * OIPC_HOOK_PING_ENGINE) == to[i], "0x%08x is shown as 0x%08x", (unsigned)to[i], (unsigned)word(p + 16u + 4u * OIPC_HOOK_PING_ENGINE));
        const struct odji_rsp r = answer(&at, CMD_IQ_STREAM_PACKED);
        CHECK(r.len == 2u * 31744u + 96u && sim.arms == 1u, "no stream");
        CHECK(!sim_touched(to[i] + 0x24u) && !sim_touched(to[i] + 0x5cu), "0x%08x was followed", (unsigned)to[i]);
        registers_ok();
    }
}

static void plain_stream(void)
{
    radio("stream");
    ask(CMD_IQ_STREAM_PACKED, 64u, 2u, 15864u, F20, NULL, 0);
    run();
    size_t at = 0; struct iqp_stats st;
    const struct odji_rsp r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status == (15864u | 12u << 16) && r.len == 64u * 31744u + 96u && at == sim.out_len, "status %08x len %u", (unsigned)r.status, (unsigned)r.len);
    next_k = 0u;
    CHECK(stream(sizeof(r), &r, 64u, &st) == 0u, "samples lost");
    CHECK(st.samples == 64u * 15864u && st.pauses == 0u && (st.ccr >> 16 & 1u) == 1u, "samples %u ccr %08x", (unsigned)st.samples, (unsigned)st.ccr);
    CHECK(st.ant_pwr[0] == 1000u && st.ant_pwr[3] == 1003u, "meters");
    CHECK(sim.held_ms > 25u, "the search was held for %u ms", (unsigned)sim.held_ms);

    /* what it left behind: engine off, search running, cache off */
    CHECK(*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL) == 0u && *sim_reg(sim.base + 0x38u) == 1u, "the engine is on");
    CHECK(*sim_ram(TG_SEARCH_BR) == TG_SEARCH_STOCK, "the search is held");
    CHECK((*sim_reg(0xe000ed14u) >> 16 & 1u) == 0u && *sim_reg(MPU_RASR) == 0u, "the cache is on");
    CHECK(*sim_ram(TG_TUNE_CUR_NF) == (5u << 16 | 2284u), "20 MHz: %08x", (unsigned)*sim_ram(TG_TUNE_CUR_NF));
    CHECK(*sim_ram(L1C_CHFIR_ADDR) == L1C_CHFIR_BYPASS && *(uint16_t *)sim_ram(L1C_NCO_PATCH_ADDR) != 0xf02fu, "the filters and the oscillator");
    registers_ok();

    now = "restore";
    ask(CMD_RESTORE_DIGITAL, 0, 0, 0, 0, NULL, 0);
    run();
    static const uint32_t tune[5] = TG_TUNE_STOCK;
    static const uint16_t nco[4] = L1C_NCO_STOCK;
    CHECK(*sim_ram(TG_TUNE_SCAN_BW) == tune[0] && *sim_ram(TG_TUNE_SLOT_A) == tune[1] && *sim_ram(TG_TUNE_SLOT_BW) == tune[2] &&
          *sim_ram(TG_TUNE_SLOT_B) == tune[3] && *sim_ram(TG_TUNE_SLOT_B_BW) == tune[4], "the search's words");
    CHECK(*sim_ram(L1C_CHFIR_ADDR) == L1C_CHFIR_ON && *sim_ram(L1C_LPF_MULT_ADDR) == L1C_LPF_MULT_STOCK &&
          (*sim_ram(L1C_LPF_SKIP_ADDR) & 0xffffu) == L1C_LPF_SKIP_ON && !memcmp(sim_ram(L1C_NCO_PATCH_ADDR), nco, 8), "the filters and the oscillator");
    CHECK(*sim_ram(TG_SEARCH_RX_COUNT) == TG_SEARCH_RX_COUNT_STOCK && *sim_ram(TG_SEARCH_BR) == TG_SEARCH_STOCK, "L1C's code");
}

/* Wi-Fi comes in packets with silence between them. One that starts within a frame, after a frame of nothing but noise, must
 * come out whole: no sample cut off, and with all of the 8 bits in use. */
static void burst(void)
{
    radio("a packet after silence");
    sim.quiet = 15864u + 5000u;
    ask(CMD_IQ_STREAM_PACKED, 3u, 4u, 0u, F20, NULL, 0);
    run();
    size_t at = 0;
    const struct odji_rsp r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.len == 3u * 31744u + 96u && at == sim.out_len, "no stream");
    if (at != sim.out_len) return;
    uint32_t cut = 0u;
    int least = 0, most = 0;
    for (uint32_t f = 0; f < 3u; f++) {
        struct iqp_frame_hdr h;
        const uint8_t *const p = sim.out + 16u + f * 31744u;
        memcpy(&h, p, sizeof(h));
        CHECK(h.shift == OIPC_HOOK_SHIFT && h.lost == 0u, "frame %u: shift %u, lost %u", (unsigned)f, h.shift, (unsigned)h.lost);
        CHECK(f ? h.peak > 2000u : h.peak <= 4u, "frame %u: level %u", (unsigned)f, h.peak);
        for (uint32_t k = 0; k < 15864u; k++) {
            const uint32_t w = sim_sample(f * 15864u + k);
            const int i = (int16_t)(w & 0xffffu), q = (int16_t)(w >> 16), oi = (int8_t)p[16u + 2u * k], oq = (int8_t)p[17u + 2u * k];
            if (oi != i >> h.shift || oq != q >> h.shift) cut++;
            least = oi < least ? oi : least; most = oi > most ? oi : most;
        }
    }
    CHECK(cut == 0u, "%u samples were cut off", (unsigned)cut);
    CHECK(least == -128 && most == 127, "full scale comes out as %d to %d", least, most);
}

/* Chunks without a gap: the ring stays armed between two requests */
static void chunks(void)
{
    radio("chunks");
    const uint32_t keep = F20 | IQP_F_KEEP, on = keep | IQP_F_CONTINUE;
    ask(CMD_IQ_STREAM_PACKED, 8u, 4u, 0u, keep, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 8u, 4u, 0u, on, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 8u, 8u, 0u, on, NULL, 0);                 /* another antenna: a fresh start */
    ask(CMD_IQ_STREAM_PACKED, 8u, 8u, 0u, on & ~IQP_F_WIDE_RF, NULL, 0); /* other filters: a fresh start */
    run();
    size_t at = 0; struct iqp_stats st; struct odji_rsp r; size_t p;
    r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(stream(16u, &r, 8u, &st) == 0u, "lost");
    p = at; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status >> 24 == 1u, "not carried on");
    CHECK(stream(p + 16u, &r, 8u, &st) == 0u, "lost between the chunks");
    p = at; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status >> 24 == 0u, "another antenna was not heard"); next_k = 0u;
    (void)stream(p + 16u, &r, 8u, &st);
    p = at; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status >> 24 == 0u && sim.arms == 3u, "armed %u times", (unsigned)sim.arms); next_k = 0u;
    (void)stream(p + 16u, &r, 8u, &st);
    CHECK((*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL)) == (0x101u | 8u << 16), "the antenna's bit: %08x", (unsigned)*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL));
    registers_ok();
}

static void trouble(void)
{
    struct iqp_stats st; size_t at; struct odji_rsp r;

    radio("the receiver stops for 6 ms");
    sim.pause_from = 7u; sim.pause_ms = 6u;
    ask(CMD_IQ_STREAM_PACKED, 64u, 4u, 0u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(stream(16u, &r, 64u, &st) == 6u * 30720u && st.paused == 6u * 30720u && st.pauses == 1u, "paused %u in %u", (unsigned)st.paused, (unsigned)st.pauses);

    radio("USB stands for 5 ms");
    sim.stall_at = 20u; sim.stall_ms = 5u;
    ask(CMD_IQ_STREAM_PACKED, 64u, 4u, 0u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.len == 64u * 31744u + 96u && at == sim.out_len, "the stream ended early");
    memcpy(&st, sim.out + at - sizeof(st), sizeof(st));
    CHECK(st.lost > 0u && st.frames == 64u, "an overrun without a word: lost %u", (unsigned)st.lost);

    radio("small frames");
    ask(CMD_IQ_STREAM_PACKED, 40u, 4u, 2000u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK((r.status & 0xffffu) == 1528u, "%u samples", (unsigned)(r.status & 0xffffu));
    CHECK(stream(16u, &r, 40u, &st) == 0u, "lost");

    radio("no cache");
    ask(CMD_IQ_STREAM_PACKED, 8u, 4u, 0u, F20 & ~IQP_F_CACHED, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    (void)stream(16u, &r, 8u, &st);
    CHECK((st.ccr >> 16 & 1u) == 0u, "the cache was turned on");

    radio("the cycle counter stands still");
    sim.no_cycles = 1;
    ask(CMD_IQ_STREAM_PACKED, 64u, 4u, 0u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(stream(16u, &r, 64u, &st) == 0u && st.cycles_per_tick == 620000u && st.pack_cycles_lo == 0u, "lost %u", (unsigned)st.lost);
    CHECK(sim.awake_max <= 18u, "%u frames without letting the other tasks run", (unsigned)sim.awake_max);

    radio("USB no faster than the samples");
    sim.kbps = 60000u;
    ask(CMD_IQ_STREAM_PACKED, 256u, 4u, 0u, F20, NULL, 0);
    run();
    CHECK(sim.awake_max <= 18u, "%u frames without letting the other tasks run", (unsigned)sim.awake_max);

    radio("USB gone in the middle of a stream that is to be carried on");
    sim.dies_at = 5u;
    ask(CMD_IQ_STREAM_PACKED, 8u, 4u, 0u, F20 | IQP_F_KEEP, NULL, 0);
    run();
    CHECK(*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL) == 0u && *sim_ram(TG_SEARCH_BR) == TG_SEARCH_STOCK, "left running");
    CHECK((*sim_reg(0xe000ed14u) >> 16 & 1u) == 0u, "the cache is on");

    radio("USB gone");
    ask(CMD_IQ_STREAM_PACKED, 8u, 4u, 0u, F20, NULL, 0);
    sim.usb_dead = 1;
    run();
    CHECK(*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL) == 0u && *sim_ram(TG_SEARCH_BR) == TG_SEARCH_STOCK, "left running");
}

static void refusals(void)
{
    static const uint32_t rq[][4] = {
        { 64u, 4u, 0u, 0x00000428u },           /* 10 MHz, phase bytes */
        { 64u, 15u, 0u, F20 },                  /* four antennas */
        { 64u, 4u, 0u, F20 | 0x80u },           /* combined */
        { 64u, 0u, 0u, F20 | 0x80u },
        { 64u, 15u, 0u, (F20 | 0x80u) & ~8u },  /* ... too slow without the cache */
        { 64u, 15u, 0u, F20 | 0x80u },          /* ... with no program in the second core */
        { 64u, 4u, 0u, F20 & ~1u },             /* 4 + 4 bits */
        { 200000u, 4u, 0u, F20 } };
    for (unsigned i = 0; i < sizeof(rq) / sizeof(rq[0]); i++) {
        radio("a stream it does not have");
        ask(CMD_IQ_STREAM_PACKED, rq[i][0], rq[i][1], rq[i][2], rq[i][3], NULL, 0);
        run();
        size_t at = 0;
        const struct odji_rsp r = answer(&at, CMD_IQ_STREAM_PACKED);
        CHECK(r.status == 0u && r.len == 0u && at == sim.out_len, "%u: status %08x len %u", i, (unsigned)r.status, (unsigned)r.len);
        CHECK(sim.arms == 0u && !sim_touched(sim.base + 0x38u) && *sim_ram(TG_TUNE_SCAN_BW) == (4u << 16 | 2284u), "%u: the radio was touched", i);
    }

    radio("another firmware's oscillator");
    *sim_ram(L1C_NCO_ANCHOR0_ADDR) = 0u;
    const uint32_t before = *sim_ram(L1C_NCO_PATCH_ADDR);
    ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20, NULL, 0);
    run();
    size_t at = 0;
    struct odji_rsp r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status == 0u && r.len == 0u && sim.arms == 0u, "half a megahertz off without a word");
    CHECK(*sim_ram(L1C_NCO_PATCH_ADDR) == before && *sim_ram(L1C_CHFIR_ADDR) == L1C_CHFIR_ON, "patched");
    ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20 & ~IQP_F_NCO_500K, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.len == 2u * 31744u + 96u, "without it the stream is there");

    radio("another firmware's filters");
    *sim_ram(L1C_LPF_ANCHOR0_ADDR) = 0u;
    ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.len == 2u * 31744u + 96u && *sim_ram(L1C_CHFIR_ADDR) == L1C_CHFIR_ON && *sim_ram(L1C_LPF_MULT_ADDR) == L1C_LPF_MULT_STOCK, "patched, or no stream");

    radio("a calibration of the filters that is none");  /* so big that the filter's setting would wrap to a sensible one */
    *sim_ram(L1C_RFIC_RC_CAL & ~3u) = 52435u << 16;
    *sim_ram((L1C_RFIC_RC_CAL & ~3u) + 4u) = 52435u;
    ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.len == 2u * 31744u + 96u && *sim_ram(L1C_CHFIR_ADDR) == L1C_CHFIR_ON && *sim_ram(L1C_LPF_MULT_ADDR) == L1C_LPF_MULT_STOCK, "patched, or no stream");
}

static void tunes(void)
{
    static const struct { uint32_t nf; int ok; } t[] = {
        { 0x080fu, 0 }, { 0x0810u, 1 }, { 0x0887u, 1 }, { 0x0888u, 0 }, { 0x08ebu, 0 }, { 0x08ecu, 1 }, { 0x0adfu, 1 }, { 0x0ae0u, 0 } };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        radio("tune");
        ask(CMD_TUNE_5G, t[i].nf, 0, 0, 0, NULL, 0);
        run();
        size_t at = 0;
        const struct odji_rsp r = answer(&at, CMD_TUNE_5G);
        CHECK(r.status == (t[i].ok ? 0u : 0xe0000002u), "%x: %08x", (unsigned)t[i].nf, (unsigned)r.status);
        CHECK((*sim_ram(TG_TUNE_CUR_NF) & 0xffffu) == (t[i].ok ? t[i].nf : 2284u), "%x: on %x", (unsigned)t[i].nf, (unsigned)*sim_ram(TG_TUNE_CUR_NF));
        registers_ok();
    }
    radio("tune to where the radio does not go");
    sim.nf_dead = 1;
    ask(CMD_TUNE_5G, 2300u, 0, 0, 0, NULL, 0);
    run();
    size_t at = 0;
    CHECK(answer(&at, CMD_TUNE_5G).status == 0xe0000003u, "it said yes");
}

/* ---- Four antennas ---- */

static uint32_t cp_jobs, cp_last;       /* the second core stops for good before job cp_last (0: never) */
static void second_core(void)
{
    cp_ctrl_t *const c = (cp_ctrl_t *)(uintptr_t)G3_CP_CTRL;
    if (c->magic == CP_CTRL_MAGIC && c->req_seq != c->done_seq) {
        if (cp_last && cp_jobs + 1u >= cp_last) return;
        cp_jobs++;
        SIM_EVENT("second core: job %u, ring %u, samples %u to %u, active %u", (unsigned)c->op, (unsigned)c->rd, (unsigned)c->first,
                  (unsigned)(c->first + c->n), (unsigned)c->active);
    } else if (sim_log_on) return;
    (void)cp_step(c);
}
static void second_core_on(uint32_t last)
{
    cp_jobs = 0u; cp_last = last;
    sim.cp = second_core;
    sim.in_cp = 1;
    cp_start((cp_ctrl_t *)(uintptr_t)G3_CP_CTRL);
    sim.in_cp = 0;
}

/* Follow a stream of the combined antennas: in each burst every sample is the one sent at that time, times one factor for the
 * whole burst. Returns the samples it said were missing. */
static uint32_t four_stream(size_t at, const struct odji_rsp *r, uint32_t frames, struct iqp_stats *st)
{
    const uint32_t n = r->status & 0xffffu, bytes = (r->len - (uint32_t)sizeof(*st)) / frames;
    uint32_t missing = 0u, bursts = 0u, off = 0u, len = 0u;
    CHECK((r->status >> 16 & 0xffu) == IQP_FMT_IQ88_30M && (r->status & OIPC_HOOK_STATUS_FOUR), "status %08x", (unsigned)r->status);
    CHECK(n * 2u + 16u == bytes && bytes % 1024u == 0u, "%u samples in %u bytes", (unsigned)n, (unsigned)bytes);
    CHECK(at + r->len <= sim.out_len, "cut short");
    if (at + r->len > sim.out_len) return 0u;
    static double y[2 * 65536], x[2 * 65536];
    for (uint32_t f = 0; f <= frames; f++) {
        struct iqp_frame_hdr h = { 0 };
        const uint8_t *const p = sim.out + at + (size_t)f * bytes;
        if (f < frames) {
            memcpy(&h, p, sizeof(h));
            CHECK(h.magic == IQP_MAGIC && (h.fmt & 0x7fu) == IQP_FMT_IQ88_30M && h.n <= n && h.shift == OIPC_HOOK_SHIFT, "frame %u", (unsigned)f);
            CHECK(h.peak <= 2047u, "level %u", h.peak);
        }
        for (uint32_t k = 0; k < h.n + 1u; k++, next_k++) {
            /* a burst is over: at its end, at a gap, at the stream's end */
            const int over = k == 0u ? h.lost != 0u || f == frames : !sim_burst(next_k - 1u) || (sim.period && (next_k - sim.quiet % sim.period) % sim.period == 0u) || len == 60000u;
            if (over && len) {
                double cr = 0, ci = 0, e = 0, top = 0;
                for (uint32_t j = 0; j < len; j++) {
                    cr += y[2 * j] * x[2 * j] + y[2 * j + 1] * x[2 * j + 1]; ci += y[2 * j + 1] * x[2 * j] - y[2 * j] * x[2 * j + 1];
                    e += x[2 * j] * x[2 * j] + x[2 * j + 1] * x[2 * j + 1];
                }
                cr /= e; ci /= e;
                for (uint32_t j = 0; j < len; j++) {
                    const double d = hypot(y[2 * j] - cr * x[2 * j] + ci * x[2 * j + 1], y[2 * j + 1] - cr * x[2 * j + 1] - ci * x[2 * j]);
                    if (d > top) top = d;
                    if (d > 12.0) off++;
                }
                if (len > 500u) { bursts++; CHECK(hypot(cr, ci) > 0.4, "burst %u of %u samples: gain %.2f, worst %.1f off", (unsigned)bursts, (unsigned)len, hypot(cr, ci), top); }
                len = 0u;
            }
            if (k == 0u) { next_k += h.lost; missing += h.lost; }
            if (k == h.n) break;
            if (next_k >= sim.quiet && sim_burst(next_k)) {
                int32_t i, q;
                sim_sent(next_k, &i, &q);
                x[2 * len] = i; x[2 * len + 1] = q;
                y[2 * len] = (int8_t)p[16u + 2u * k]; y[2 * len + 1] = (int8_t)p[17u + 2u * k];
                len++;
            }
        }
    }
    CHECK(bursts > 0u && off == 0u, "%u samples in %u bursts are not the ones sent", (unsigned)off, (unsigned)bursts);
    memcpy(st, sim.out + at + (size_t)frames * bytes, sizeof(*st));
    CHECK(st->magic == IQP_STATS_MAGIC && st->frames == frames && st->lost + st->paused == missing, "trailer");
    for (unsigned i = 0; i < 4; i++) CHECK(st->unused[i] == 0u, "trailer, word %u", i);
    return missing;
}

#define FOUR (F20 | IQP_F_FOUR)

static void four(void)
{
    struct iqp_stats st; size_t at, p; struct odji_rsp r;

    radio("four antennas");
    second_core_on(0u);
    ask(CMD_IQ_STREAM_PACKED, 64u, 15u, 0u, FOUR, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(r.status == (15864u | 12u << 16 | 1u << 26) && r.len == 64u * 31744u + 96u && at == sim.out_len, "status %08x len %u", (unsigned)r.status, (unsigned)r.len);
    CHECK(four_stream(16u, &r, 64u, &st) == 0u, "lost");
    CHECK(cp_jobs == 65u && st.cp_cycles_lo > 0u, "%u jobs", (unsigned)cp_jobs);
    CHECK(((const cp_ctrl_t *)(uintptr_t)G3_CP_CTRL)->active == 0u, "the second core is not let go");
    CHECK(*sim_reg(0xe010eda0u) == 0u || *sim_reg(0xe010ed98u) != 10u, "the ring stays in the second core's cache");
    CHECK((*sim_reg(0xe000ed14u) >> 16 & 1u) == 0u && *sim_reg(MPU_RASR) == 0u, "the cache is on");
    registers_ok();

    /* the bursts of two transmitters, 0.29 of the time, that begin and end anywhere in a frame */
    for (int fast = 1; fast >= 0; fast--) {             /* one antenna's whole frame lay in the same buffer before */
        radio(fast ? "four antennas, from the start on" : "four antennas, from the start on, without fast RAM");
        sim.no_big_stack = !fast;
        (void)odji_omc_hook();
        second_core_on(0u);
        sim.quiet = 20000u; sim.period = 9001u; sim.on = 2600u;
        ask(CMD_IQ_STREAM_PACKED, 3u, 4u, 0u, F20, NULL, 0);
        ask(CMD_IQ_STREAM_PACKED, 40u, 15u, 0u, FOUR, NULL, 0);
        run();
        at = 0; (void)answer(&at, CMD_IQ_STREAM_PACKED); p = at; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
        CHECK((g_pk_fast != NULL) == (fast != 0), "the frame is elsewhere");
        CHECK(four_stream(p + 16u, &r, 40u, &st) == 0u, "lost");
    }

    radio("four antennas, two transmitters in turn");
    second_core_on(0u);
    sim.quiet = 20000u; sim.period = 9001u; sim.on = 2600u;
    ask(CMD_IQ_STREAM_PACKED, 64u, 15u, 0u, FOUR | IQP_F_KEEP, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 40u, 15u, 0u, FOUR | IQP_F_KEEP | IQP_F_CONTINUE, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 8u, 4u, 0u, F20 | IQP_F_KEEP | IQP_F_CONTINUE, NULL, 0);     /* back to one: a fresh start */
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(four_stream(16u, &r, 64u, &st) == 0u, "lost");
    p = at; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status >> 24 == 5u, "not carried on");
    CHECK(four_stream(p + 16u, &r, 40u, &st) == 0u, "lost between the chunks");
    p = at; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u; sim.quiet = 0u;
    CHECK(r.status >> 24 == 0u && sim.arms == 2u, "armed %u times", (unsigned)sim.arms);
    sim.quiet = 20000u;
    CHECK(stream(p + 16u, &r, 8u, &st) == 0u, "one antenna after it");
    registers_ok();

    static const uint32_t size[] = { 2000u, 8000u, 9000u };     /* within the first core's part, and little past it */
    for (unsigned i = 0; i < 3; i++) {
        radio("four antennas, small frames");
        second_core_on(0u);
        ask(CMD_IQ_STREAM_PACKED, 60u, 15u, size[i], FOUR, NULL, 0);
        run();
        at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
        CHECK(four_stream(16u, &r, 60u, &st) == 0u, "lost");
        CHECK(cp_jobs == (i < 2 ? 1u : 61u), "%u jobs", (unsigned)cp_jobs);
    }

    radio("four antennas, the receiver stops for 6 ms");
    second_core_on(0u);
    sim.pause_from = 7u; sim.pause_ms = 6u;
    ask(CMD_IQ_STREAM_PACKED, 64u, 15u, 0u, FOUR, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(four_stream(16u, &r, 64u, &st) == 6u * 30720u && st.pauses == 1u, "paused %u in %u", (unsigned)st.paused, (unsigned)st.pauses);

    /* the second core stops in the middle: the stream ends as it does without USB, nothing is left on, no second try hangs on
     * it, and one antenna is still there */
    radio("four antennas, the second core falls silent");
    second_core_on(6u);
    ask(CMD_IQ_STREAM_PACKED, 64u, 15u, 0u, FOUR | IQP_F_KEEP, NULL, 0);
    run();
    CHECK(sim.out_len > 16u + 4u * 31744u && sim.out_len < 16u + 6u * 31744u, "%u bytes", (unsigned)sim.out_len);
    CHECK(*sim_ram(TG_RADIO_L1C_RXDFE_DUMP_CTL) == 0u && *sim_ram(TG_SEARCH_BR) == TG_SEARCH_STOCK, "left running");
    CHECK((*sim_reg(0xe000ed14u) >> 16 & 1u) == 0u && *sim_reg(MPU_RASR) == 0u, "the cache is on");
    const uint32_t arms = sim.arms, asked = ((const cp_ctrl_t *)(uintptr_t)G3_CP_CTRL)->req_seq;
    ask(CMD_IQ_STREAM_PACKED, 64u, 15u, 0u, FOUR, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 4u, 4u, 0u, F20, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status == 0u && r.len == 0u && arms == 1u, "status %08x", (unsigned)r.status);
    CHECK(((const cp_ctrl_t *)(uintptr_t)G3_CP_CTRL)->req_seq == asked, "a job written over the one it may still be reading");
    p = at; r = answer(&at, CMD_IQ_STREAM_PACKED); next_k = 0u;
    CHECK(stream(p + 16u, &r, 4u, &st) == 0u && sim.arms == 2u, "one antenna after it");

    radio("four antennas, started afresh twice");
    second_core_on(0u);
    sim.quiet = 3000u; sim.period = 9001u; sim.on = 2600u;
    ask(CMD_IQ_STREAM_PACKED, 2u, 15u, 0u, FOUR, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 2u, 15u, 0u, FOUR, NULL, 0);
    run();
    at = 0; (void)answer(&at, CMD_IQ_STREAM_PACKED); p = at; (void)answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(at == sim.out_len && !memcmp(sim.out + 32u, sim.out + p + 32u, 31728u), "the second one goes on with the first one's weights");

    static const uint32_t no[][2] = { { 0u, FOUR }, { 7u, FOUR }, { 4u, FOUR }, { 31u, FOUR }, { 15u, FOUR & ~IQP_F_CACHED }, { 15u, F20 } };
    for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        radio("four antennas, asked for in another way");
        second_core_on(0u);
        ask(CMD_IQ_STREAM_PACKED, 4u, no[i][0], 0u, no[i][1], NULL, 0);
        run();
        at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
        CHECK(r.status == 0u && r.len == 0u && sim.arms == 0u && cp_jobs == 0u, "%u: status %08x", i, (unsigned)r.status);
    }

    /* its page says it is there, from before a restart, but it is not */
    radio("four antennas, a second core that only looks ready");
    second_core_on(1u);
    ask(CMD_IQ_STREAM_PACKED, 4u, 15u, 0u, FOUR, NULL, 0);
    run();
    at = 0; r = answer(&at, CMD_IQ_STREAM_PACKED);
    CHECK(r.status == 0u && r.len == 0u && sim.arms == 0u && *sim_ram(TG_TUNE_SCAN_BW) == (4u << 16 | 2284u), "status %08x", (unsigned)r.status);
}

/* All four receivers have to delay by the same number of samples, or the records are not of one moment */
static void delays(void)
{
    radio("the receivers' delays");
    second_core_on(0u);
    for (uint32_t a = 0; a < 4u; a++) {
        uint32_t *const t = sim_ram(TG_CAL_MODE_G2 + a * 0x1cu), *const c = sim_ram(TG_CAL_RESULT_G2 + a * 0x24u);
        t[0] = (a == 1u ? 2u : 3u) << 16 | (a == 3u ? 1u : 0u);         /* the second as it should be, the fourth not calibrated */
        t[1] = 0x0005fffdu; t[2] = 0x000401f0u;                         /* -3, 5, 496, 4 */
        c[0x24u] = 0xab00u | (a == 1u ? 2u : 3u); c[0x2cu] = 1u;
    }
    ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20, NULL, 0);
    run();
    CHECK(sim_ram(TG_CAL_MODE_G2)[0] == 3u << 16, "one antenna needs no such thing");
    ask(CMD_IQ_STREAM_PACKED, 2u, 15u, 0u, FOUR, NULL, 0);
    run();
    for (uint32_t a = 0; a < 4u; a++) {
        const uint32_t *const t = sim_ram(TG_CAL_MODE_G2 + a * 0x1cu), *const c = sim_ram(TG_CAL_RESULT_G2 + a * 0x24u);
        if (a == 1u || a == 3u) { CHECK(t[1] == 0x0005fffdu && t[2] == 0x000401f0u && (t[0] >> 16) == (a == 1u ? 2u : 3u), "antenna %u was changed", (unsigned)a); continue; }
        /* a mode less and the filter a tap later: 0, -3, 5, 500 */
        CHECK(t[0] == 2u << 16 && t[1] == 0xfffd0000u && t[2] == 0x01f40005u, "antenna %u: %08x %08x %08x", (unsigned)a, (unsigned)t[0], (unsigned)t[1], (unsigned)t[2]);
        CHECK(c[0x24u] == 0xab02u && c[0x25u] == 0u && c[0x26u] == 0xfffffffdu && c[0x27u] == 5u && c[0x28u] == 500u, "antenna %u: the result it is copied from", (unsigned)a);
    }
}

/* The page is in memory a batch write reaches: a job that is not one is not done, and is answered */
static void jobs(void)
{
    static const struct { const char *what; uint32_t rd, first, n, segs, end; int ok; } t[] = {
        { "as it should be", 16u, 7928u, 7936u, 2u, 15864u, 1 }, { "past the ring", CP_RING_LEN, 7928u, 7936u, 2u, 15864u, 0 },
        { "within a record", 8u, 7928u, 7936u, 2u, 15864u, 0 },  { "past the frame", 16u, 7930u, 7936u, 2u, 15866u, 0 },
        { "far past it", 16u, 0xfffffff0u, 0x20u, 2u, 15864u, 0 }, { "odd", 16u, 7928u, 7935u, 2u, 15864u, 0 }, { "odd first", 16u, 7927u, 7936u, 2u, 15864u, 0 },
        { "nothing", 16u, 7928u, 0u, 2u, 15864u, 0 }, { "no parts", 16u, 7928u, 7936u, 0u, 15864u, 0 },
        { "too many parts", 16u, 7928u, 7936u, AP_MRC4_SEGS + 1u, 15864u, 0 }, { "samples without weights", 16u, 7928u, 7936u, 2u, 15862u, 0 },
        { "an odd part", 16u, 7928u, 7936u, 3u, 9001u, 0 } };
    radio("the second core's jobs");
    second_core_on(0u);
    cp_ctrl_t *const c = (cp_ctrl_t *)(uintptr_t)G3_CP_CTRL;
    uint8_t *const o = (uint8_t *)sim_ram(G3_CP_OUT);
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        for (uint32_t k = 0; k < CP_RING_LEN / 4u; k++) sim_ram(PK_RING_BASE)[k] = 0x01010101u;
        memset(o - 64, 0x55, 0x8000 + 128);
        c->op = CP_OP_MRC4; c->rd = t[i].rd; c->first = t[i].first; c->n = t[i].n; c->segs = t[i].segs; c->shift = 3u;
        for (uint32_t k = 0; k < AP_MRC4_SEGS; k++) { c->seg[k].end = 15864u; for (uint32_t j = 0; j < 6u; j++) c->seg[k].w[j] = 0x00400040u; }
        c->seg[0].end = 8000u;
        c->seg[1].end = t[i].end;
        c->magic = CP_CTRL_MAGIC;
        c->req_seq = i + 1u;
        sim_cp();
        CHECK(c->done_seq == i + 1u, "%s: no answer", t[i].what);
        uint32_t written = 0u;
        for (uint32_t k = 0; k < 0x8000u + 128u; k++) written += o[(int32_t)k - 64] != 0x55u;
        CHECK(written == (t[i].ok ? 2u * t[i].n : 0u), "%s: %u bytes written", t[i].what, (unsigned)written);
        CHECK(!t[i].ok || (o[0] != 0x55u && o[-1] == 0x55u), "%s: elsewhere", t[i].what);
    }
}

/* ---- The log ---- */

static void show(void)
{
    printf("\n== %s ==\n", now);
    sim_log_print();
}

static void log_all(void)
{
    const uint32_t keep = F20 | IQP_F_KEEP;
    /* (USB's buffers are in the first part only) */
    static const uint32_t gain[4] = { 0x71248f40u, 1u, 0x71277468u, 5u };
    sim_log_on = 1;
    puts("# What fw/hook/hook.c does to the radio, in its order: registers and L1C's memory (address = what it holds afterwards),\n"
         "# barriers, delays, calls of the firmware, transfers over USB. Made on the simulated radio by test/hook/hook_sim_test.c, not\n"
         "# recorded on goggles. The addresses are those of fw/hook/g3_fw.h, which names their origin.\n"
         "# To renew it: bash test/lane-o-hook.sh --renew-log. Read the difference first: each line is something the radio's hardware\n"
         "# or DJI's firmware sees, and nothing else in the tests would notice that it went or moved.");

    radio("the start, a ping, a tune, a stream with the frame in fast RAM, DJI's settings again");
    (void)odji_omc_hook();
    ask(CMD_PING, 0, 0, 0, 0, NULL, 0);
    ask(CMD_TUNE_5G, 2300u, 0, 0, 0, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 2u, 4u, 0u, F20, NULL, 0);
    ask(CMD_RESTORE_DIGITAL, 0, 0, 0, 0, NULL, 0);
    run();
    show();

    radio("the start without room for the big stack");
    sim.no_big_stack = 1;
    (void)odji_omc_hook();
    show();

    radio("the frame in shared RAM; carried on after a tune and a gain; other filters; the last stream not to be kept");
    g_usb_wide = 1u;
    ask(CMD_IQ_STREAM_PACKED, 2u, 2u, 0u, keep, NULL, 0);
    ask(CMD_TUNE_5G, 2300u, 0, 0, 0, NULL, 0);
    ask(CMD_W32_BATCH, 2u, 0, 0, 0, gain, 4u);
    ask(CMD_IQ_STREAM_PACKED, 2u, 2u, 0u, keep | IQP_F_CONTINUE, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 1u, 2u, 0u, keep & ~IQP_F_WIDE_RF, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 1u, 2u, 0u, F20 & ~IQP_F_WIDE_RF, NULL, 0);
    run();
    show();

    radio("without the cache, the search not held but closed, the converter's other clock");
    g_usb_wide = 1u;
    *sim_reg(AFE_PLL_FBDIV_REG) = 0x21u;
    *sim_ram(L1C_SEARCH_STATE_REG) = 2u;
    ask(CMD_IQ_STREAM_PACKED, 1u, 1u, 0u, F20 & ~(IQP_F_CACHED | IQP_F_HOLD), NULL, 0);
    run();
    show();

    radio("a converter clock it does not know");
    g_usb_wide = 1u;
    *sim_reg(AFE_PLL_FBDIV_REG) = 0x20u;
    ask(CMD_IQ_STREAM_PACKED, 1u, 1u, 0u, F20, NULL, 0);
    run();
    show();
}

static void log_four(void)
{
    sim_log_on = 1;
    puts("# What fw/hook/hook.c does to the radio with all four antennas, and what the second core's program does (its own registers\n"
         "# are at 0xe01xxxxx here). Made and renewed as hook_log.txt.");
    radio("the start, four antennas, carried on once");
    (void)odji_omc_hook();
    g_usb_wide = 1u;
    for (uint32_t a = 0; a < 4u; a++) sim_ram(TG_CAL_MODE_G2 + a * 0x1cu)[0] = 3u << 16;
    second_core_on(0u);
    ask(CMD_IQ_STREAM_PACKED, 2u, 15u, 0u, FOUR | IQP_F_KEEP, NULL, 0);
    ask(CMD_IQ_STREAM_PACKED, 2u, 15u, 0u, FOUR | IQP_F_CONTINUE, NULL, 0);
    run();
    show();
    radio("four antennas without the second core's program");
    g_usb_wide = 1u;
    ask(CMD_IQ_STREAM_PACKED, 2u, 15u, 0u, FOUR, NULL, 0);
    run();
    show();
}

int main(int argc, char **argv)
{
    if (argc > 1) { if (strcmp(argv[1], "--log-four")) log_all(); else log_four(); return 0; }
    start();
    oscillator();
    ping_and_memory();
    writes();
    pointer();
    plain_stream();
    burst();
    chunks();
    trouble();
    refusals();
    tunes();
    four();
    delays();
    jobs();
    if (bad) { printf("hook_sim_test: %d failed\n", bad); return 1; }
    printf("hook_sim_test: ok\n");
    return 0;
}
