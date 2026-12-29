// SPDX-License-Identifier: AGPL-3.0-or-later
/* What the radio hook refuses to write, at its boundaries, and that it still writes what the client needs. */
#include <stdint.h>
#include <stdio.h>

#include "write_rule.h"

static int bad;

static void expect(uint32_t addr, int refused, const char *what)
{
    if (!!is_write_forbidden(addr) != refused) {
        printf("FAIL 0x%08x (%s): %s\n", (unsigned)addr, what, refused ? "written" : "refused");
        bad++;
    }
}

/* the first and the last word inside, their neighbours outside, and an address that is not a word's */
static void range(uint32_t first, uint32_t end, const char *what)
{
    expect(first, 1, what);
    expect(first + 1u, 1, what);
    expect(first + 3u, 1, what);
    expect(end - 4u, 1, what);
    expect(end - 1u, 1, what);
    expect(first - 1u, 0, what);
    expect(first - 4u, 0, what);
    expect(end, 0, what);
}

int main(void)
{
    range(0x40005000u, 0x40006000u, "pads");
    range(0x48058000u, 0x4805a000u, "converters");
    range(0x50013150u, 0x50013160u, "release of the other cores");
    range(0x52000000u, 0x53000000u, "modem");

    /* the power amplifiers, one by one: their enable bits, the pins' banks, the output drivers, the timed sequencer and
     * its memory, the buses to the radio chip, the transmit front end, the transmit converters */
    static const uint32_t amplifier[] = {
        0x5200c810u, 0x5200c814u, 0x5200c818u, 0x5200c82cu, 0x5200c834u, 0x5200c868u, 0x5200c86cu, 0x5200c870u,
        0x52000800u, 0x5200d000u, 0x5200d7fcu, 0x5200d800u, 0x52000c10u, 0x52000c14u, 0x52008800u, 0x52009000u,
        0x5200b800u, 0x52100000u, 0x52080000u, 0x5209fffcu, 0x480580a0u, 0x48059400u, 0x480597fcu, 0x400050d0u,
        0x400051dcu };
    for (unsigned i = 0; i < sizeof(amplifier) / sizeof(amplifier[0]); i++) expect(amplifier[i], 1, "amplifier");

    /* what service/onboard/iq_cap_radio.c writes: gain tables, offsets, the search's words */
    static const uint32_t gain[] = { 0x71277468u, 0x712775a4u, 0x712776e0u, 0x7127781cu, 0x71277958u };
    for (unsigned i = 0; i < 5; i++) { expect(gain[i], 0, "gain"); expect(gain[i] + 4u, 0, "gain"); }
    for (uint32_t a = 0x7120ebd4u; a <= 0x7120ec98u; a += 0x1cu) expect(a, 0, "offset");
    static const uint32_t park[] = { 0x7302a690u, 0x71248f40u, 0x71286ab0u, 0x71286ab8u, 0x71286ac4u, 0x71286ac8u };
    for (unsigned i = 0; i < 6; i++) expect(park[i], 0, "park");
    expect(0u, 0, "0"); expect(0xffffffffu, 0, "last");

    /* the registers the ring is armed through: two windows, whole pages, no transmitter in them */
    static const struct { uint32_t p; int ok; } base[] = {
        { 0x50020000u, 1 }, { 0x5002f000u, 1 }, { 0x52040000u, 1 }, { 0x5204f000u, 1 },
        { 0x5001f000u, 0 }, { 0x50030000u, 0 }, { 0x5203f000u, 0 }, { 0x52050000u, 0 },
        { 0x50020004u, 0 }, { 0x50020800u, 0 }, { 0x5200c000u, 0 }, { 0x5200d000u, 0 }, { 0x52080000u, 0 },
        { 0x50013000u, 0 }, { 0x48059000u, 0 }, { 0x40005000u, 0 }, { 0u, 0 }, { 0xfffff000u, 0 } };
    for (unsigned i = 0; i < sizeof(base) / sizeof(base[0]); i++)
        if (!!is_dump_base(base[i].p) != base[i].ok) { printf("FAIL base 0x%08x\n", (unsigned)base[i].p); bad++; }

    if (bad) { printf("write_rule_test: %d failed\n", bad); return 1; }
    printf("write_rule_test: ok\n");
    return 0;
}
