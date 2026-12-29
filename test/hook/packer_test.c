// SPDX-License-Identifier: AGPL-3.0-or-later
/* The packer, the choice of its shift and the parsing of a stream request, each against a plain reference. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "iq_pack.h"
#include "stream_req.h"

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

static uint32_t rng = 1u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* floor(v / 2^sh), held to what an int8 can be */
static int reference(int v, unsigned sh)
{
    const int div = 1 << sh;
    int q = v / div;
    if (v % div != 0 && v < 0) q--;
    return q < -128 ? -128 : q > 127 ? 127 : q;
}

#define MAX 700u
static void packer(void)
{
    static uint32_t ring[2u * MAX];
    static uint32_t room[MAX / 2u + 8u];
    uint8_t *const out = (uint8_t *)room;
    unsigned clipped = 0u, rounds = 0u;
    for (unsigned sh = 0u; sh <= 8u; sh++) {
        for (unsigned t = 0u; t < 300u; t++, rounds++) {
            const unsigned n = t < 40u ? t : 1u + rnd() % MAX, at = (rnd() & 1u) * 2u;
            const unsigned small = rnd() % 3u;
            uint32_t peak = 0u;
            for (unsigned k = 0u; k < n; k++) {
                int16_t i = (int16_t)rnd(), q = (int16_t)rnd();
                if (small) { i = (int16_t)(i >> (3u * small)); q = (int16_t)(q >> (3u * small)); }
                if (rnd() % 23u == 0u) i = (rnd() & 1u) ? INT16_MIN : INT16_MAX;
                if (rnd() % 23u == 0u) q = (rnd() & 1u) ? INT16_MIN : INT16_MAX;
                ring[2u * k] = (uint16_t)i | (uint32_t)(uint16_t)q << 16;
                ring[2u * k + 1u] = rnd();      /* the word of the other antenna is never looked at */
            }
            memset(room, 0xa5, sizeof(room));
            const uint32_t got = iqp_pack_iq88(ring, n, sh, out + at);
            for (unsigned k = 0u; k < n; k++) {
                const int i = (int16_t)(ring[2u * k] & 0xffffu), q = (int16_t)(ring[2u * k] >> 16);
                const int ri = reference(i, sh), rq = reference(q, sh);
                if (ri != i >> sh || rq != q >> sh) clipped++;
                CHECK((int8_t)out[at + 2u * k] == ri && (int8_t)out[at + 2u * k + 1u] == rq,
                      "shift %u n %u sample %u: %d %d, not %d %d", sh, n, k, (int8_t)out[at + 2u * k],
                      (int8_t)out[at + 2u * k + 1u], ri, rq);
                if (bad > 5) return;
            }
            for (unsigned b = 0u; b < at; b++) CHECK(out[b] == 0xa5u, "written before the start");
            for (unsigned b = at + 2u * n; b < at + 2u * n + 8u; b++) CHECK(out[b] == 0xa5u, "written past the end, n %u", n);
            /* the level: of every 16th sample, counted from the first word-aligned one */
            const unsigned lead = (at && n) ? 1u : 0u;
            for (unsigned k = 0u; k < n; k++) {
                if (k >= lead && ((k - lead) & 15u) != 0u) continue;
                const int i = (int16_t)(ring[2u * k] & 0xffffu), q = (int16_t)(ring[2u * k] >> 16);
                const uint32_t a = (uint32_t)(i < 0 ? -i : i), b = (uint32_t)(q < 0 ? -q : q);
                if (a > peak) peak = a;
                if (b > peak) peak = b;
            }
            CHECK(got == peak, "level %u, not %u", (unsigned)got, (unsigned)peak);
        }
    }
    CHECK(clipped > 1000u, "only %u clipped samples were tried", clipped);
    CHECK(rounds == 9u * 300u, "%u rounds", rounds);
    iqp_pack_iq88(ring, 0u, 0u, out);           /* nothing to do is no error */

    /* a shift past the last one is the last one */
    uint32_t one[2] = { 0x7fff8000u, 0u }, a = 0u, b = 0u;
    iqp_pack_iq88(one, 1u, 8u, (uint8_t *)&a); iqp_pack_iq88(one, 1u, 99u, (uint8_t *)&b);
    CHECK(a == 0x7f80u && b == a, "%x %x", (unsigned)a, (unsigned)b);
}

static void shifts(void)
{
    for (uint32_t peak = 0u; peak <= 32768u; peak++) {
        const uint32_t s = iqp_pick_shift(peak, 99u);
        CHECK(s <= 8u, "peak %u", (unsigned)peak);
        CHECK((peak >> s) <= 105u || s == 8u, "peak %u is clipped at %u", (unsigned)peak, (unsigned)s);
        CHECK(s == 0u || (peak >> (s - 1u)) > 105u, "peak %u: %u is too coarse", (unsigned)peak, (unsigned)s);
        for (uint32_t cur = 0u; cur <= 8u; cur++) {
            const uint32_t t = iqp_pick_shift(peak, cur), v = peak >> cur;
            CHECK(t == ((v >= 42u && v <= 122u) ? cur : s), "peak %u from %u to %u", (unsigned)peak, (unsigned)cur, (unsigned)t);
        }
        if (bad > 5) return;
    }
}

static void requests(void)
{
    struct stream_req r;
    const uint32_t base = OIPC_HOOK_F_STREAM, all = 0x30200529u;

    CHECK(stream_req_parse(&r, 64u, 0x02u, 15864u, all) == 1, "the request of a 20 MHz client");
    CHECK(r.frames == 64u && r.ant == 2u && r.n == 15864u && r.frame_bytes == 31744u && r.flags == all, "fields");
    CHECK(stream_req_bytes(&r) == 64u * 31744u + 96u, "length");

    CHECK(stream_req_parse(&r, 0u, 0u, 0u, base) == 1 && r.frames == 256u && r.ant == 4u && r.n == 15864u, "defaults");
    CHECK(stream_req_parse(&r, 1u, 1u, 0xffffffffu, base) && r.n == 15864u && r.frame_bytes == 31744u, "a frame larger than the buffer");
    CHECK(stream_req_parse(&r, 1u, 1u, 15865u, base) && r.frame_bytes == 31744u, "one sample more");
    CHECK(stream_req_parse(&r, 1u, 1u, 32752u, base) && r.frame_bytes == 31744u, "what the original has as its default");
    CHECK(stream_req_parse(&r, 1u, 1u, 15863u, base) && r.frame_bytes == 30720u && r.n == 15352u, "one sample fewer");
    CHECK(stream_req_parse(&r, 1u, 1u, 1u, base) && r.frame_bytes == 1024u && r.n == 504u, "the smallest frame");

    for (uint32_t ant = 0u; ant < 64u; ant++) {
        const int ok = ant == 0u || ant == 1u || ant == 2u || ant == 4u || ant == 8u;
        CHECK(stream_req_parse(&r, 1u, ant, 0u, base) == ok, "antenna mask %u", (unsigned)ant);
    }
    CHECK(!stream_req_parse(&r, 1u, 0x10004u, 0u, base), "fields above the mask");

    CHECK(stream_req_parse(&r, 135300u, 1u, 0u, base) && stream_req_bytes(&r) == 135300u * 31744u + 96u, "the longest stream");
    CHECK(!stream_req_parse(&r, 135301u, 1u, 0u, base), "a length past 32 bits");
    CHECK(!stream_req_parse(&r, 0xffffffffu, 1u, 1u, base), "the largest count");

    /* every flag by itself: the six that may be there, or not */
    const uint32_t may = 0x3000002eu;
    for (uint32_t b = 0u; b < 32u; b++) {
        const uint32_t f = 1u << b;
        const int ok = (base & f) ? 0 : (may & f) != 0u;
        CHECK(stream_req_parse(&r, 1u, 1u, 0u, base ^ f) == ok, "flag 0x%08x", (unsigned)f);
    }
    for (uint32_t code = 0u; code < 16u; code++)
        CHECK(stream_req_parse(&r, 1u, 1u, 0u, (all & ~IQP_F_BW(15u)) | IQP_F_BW(code)) == (code == 5u), "bandwidth code %u", (unsigned)code);
    /* what the 10 MHz client sends: phase bytes, four bits, and with the ring kept */
    CHECK(!stream_req_parse(&r, 64u, 4u, 0u, 0x00000428u) && !stream_req_parse(&r, 64u, 4u, 0u, 0x0000042du), "10 MHz");
}

static void shared_numbers(void)
{
    CHECK(OIPC_HOOK_FMT == IQP_FMT_IQ88_30M, "format");
    CHECK(OIPC_HOOK_F_STREAM == (IQP_F_BW(5u) | IQP_F_OFDM30 | IQP_F_IQ88), "stream");
    CHECK(OIPC_HOOK_F_CACHED == IQP_F_CACHED && OIPC_HOOK_F_HOLD == IQP_F_HOLD && OIPC_HOOK_F_KEEP == IQP_F_KEEP &&
          OIPC_HOOK_F_CONTINUE == IQP_F_CONTINUE && OIPC_HOOK_F_NCO_500K == IQP_F_NCO_500K &&
          OIPC_HOOK_F_WIDE_RF == IQP_F_WIDE_RF, "flags");
    CHECK(sizeof(struct iqp_stats) == OIPC_HOOK_STATS_BYTES, "%u", (unsigned)sizeof(struct iqp_stats));
    CHECK(sizeof(struct iqp_frame_hdr) == 16u, "%u", (unsigned)sizeof(struct iqp_frame_hdr));
    CHECK(OIPC_HOOK_FRAME_BYTES == OIPC_HOOK_FRAME_SAMPLES * 2u + 16u, "frame");
    CHECK(OIPC_HOOK_PROTO == 0x4f490001u, "protocol");
}

int main(void)
{
    packer();
    shifts();
    requests();
    shared_numbers();
    if (bad) { printf("packer_test: %d failed\n", bad); return 1; }
    printf("packer_test: ok\n");
    return 0;
}
