/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Pictures in strips through oipc_rtp: each strip by itself, late packets, holes, another beginning, garbage. */
#include "oipc_rtp.h"
#include "oipc_strip_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PACKETS 5u /* of each strip */
#define PART 20u   /* bytes of the slice in each */
#define GOT_MAX 4096
#define FEC_K 8u /* data packets of a block, as OpenIPC sends them */

static int failures;

static void expect(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

struct got {
    uint64_t picture;
    int strip;
    int begins;
    int right; /* the bytes are those that were sent */
    struct oipc_strips form;
};

static struct got g_got[GOT_MAX];
static int g_n;
static int g_whole; /* pictures that came the usual way */

/* A strip has PACKETS packets, or as many as this says */
static unsigned (*g_parts)(unsigned picture, int strip);

static unsigned parts(unsigned picture, int strip) { return g_parts != NULL ? g_parts(picture, strip) : PACKETS; }

static uint8_t part_byte(unsigned picture, int strip, unsigned packet) { return (uint8_t)(1u + picture * 31u + (unsigned)strip * 7u + packet); }

static void on_strip(void *ctx, const struct oipc_rtp_strip *s, const uint8_t *data, size_t len)
{
    struct got *g = &g_got[g_n < GOT_MAX ? g_n++ : GOT_MAX - 1];

    (void)ctx;
    g->picture = s->picture;
    g->strip = s->strip;
    g->begins = s->begins;
    g->form = s->form;
    const unsigned n = parts((unsigned)(s->picture & 0xffffu), s->strip);

    g->right = len == 4u + 2u + n * PART && data[3] == 1 && data[4] == 0x02;
    for (unsigned i = 0; g->right && i < n * PART; i++) {
        g->right = data[6u + i] == part_byte((unsigned)(s->picture & 0xffffu), s->strip, i / PART);
    }
}

static void on_whole(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    (void)ctx;
    (void)data;
    (void)len;
    (void)keyframe;
    g_whole++;
}

static struct oipc_rtp *begin(enum oipc_rtp_codec codec, int strips)
{
    const struct oipc_rtp_cfg cfg = {
        .codec = codec, .on_access_unit = on_whole, .reorder_depth = 1, .damaged_run_max = 4, .on_strip = strips ? on_strip : NULL};

    g_n = 0;
    g_whole = 0;
    return oipc_rtp_create(&cfg);
}

struct packet {
    uint8_t b[256];
    size_t len;
};

static uint16_t g_seq0;

/* Packet `i` of a strip: one slice in an H.265 fragmentation unit */
static struct packet make(unsigned picture, int strip, unsigned i)
{
    const struct oipc_strip_ext e = {4, strip, i == PACKETS - 1u, (uint16_t)i, (uint16_t)picture, 896, {0, 208, 432, 656}};
    const uint16_t seq = (uint16_t)(g_seq0 + (picture * 4u + (unsigned)strip) * PACKETS + i);
    struct packet p = {{0x90, (uint8_t)(96 | (strip == 3 && i == PACKETS - 1u ? 0x80 : 0)), (uint8_t)(seq >> 8), (uint8_t)seq}, 0};
    uint8_t *pay = p.b + 12 + OIPC_STRIP_EXT_SIZE;

    p.b[6] = (uint8_t)(picture >> 4);
    p.b[7] = (uint8_t)(picture << 4);
    oipc_strip_ext_write(p.b + 12, &e);
    pay[0] = 49 << 1;
    pay[1] = 1;
    pay[2] = (uint8_t)((i == 0u ? 0x80 : 0) | (e.last ? 0x40 : 0) | 1);
    memset(pay + 3, part_byte(picture & 0xffffu, strip, i), PART);
    p.len = 12 + OIPC_STRIP_EXT_SIZE + 3 + PART;
    return p;
}

static void give(struct oipc_rtp *r, unsigned picture, int strip, unsigned i)
{
    const struct packet p = make(picture, strip, i);

    expect(oipc_rtp_input(r, p.b, p.len) == 0, "a good packet is taken");
}

static void give_strip(struct oipc_rtp *r, unsigned picture, int strip)
{
    for (unsigned i = 0; i < PACKETS; i++) {
        give(r, picture, strip, i);
    }
}

static int came(int at, unsigned picture, int strip)
{
    return at < g_n && (uint16_t)g_got[at].picture == (uint16_t)picture && g_got[at].strip == strip && g_got[at].right;
}

static void test_in_order(void)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);

    g_seq0 = 65500; /* both wrap on the way */
    for (unsigned n = 65530; n < 65550; n++) {
        for (int k = 0; k < 4; k++) {
            give_strip(r, n, k);
            expect(g_n == (int)(4u * (n - 65530u)) + k + 1, "a strip comes out with its last packet, not later");
            expect(came(g_n - 1, n, k), "the right one, with the right bytes");
        }
    }
    expect(g_got[0].begins && !g_got[1].begins, "only the first begins");
    expect(g_got[0].picture >= 1u, "pictures count from 1 on");
    for (int i = 4; i < g_n; i++) {
        expect(g_got[i].picture == g_got[i - 4].picture + 1u, "one up for each picture, over the wrap as well");
    }
    expect(g_got[5].form.count == 4 && g_got[5].form.rows == 896 && g_got[5].form.top[1] == 208 && g_got[5].form.top[3] == 656,
           "where the strips belong");
    expect(g_whole == 0, "nothing comes the usual way");
    oipc_rtp_destroy(r);
}

static void test_late(void)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);

    g_seq0 = 100;
    give_strip(r, 1, 0);
    /* Strip 1 loses a packet, which the repair brings after strip 3: 2 and 3 do not wait. */
    for (unsigned i = 0; i < PACKETS; i++) {
        if (i != 2u) {
            give(r, 1, 1, i);
        }
    }
    give_strip(r, 1, 2);
    give_strip(r, 1, 3);
    expect(g_n == 3 && came(1, 1, 2) && came(2, 1, 3), "the others do not wait");
    give(r, 1, 1, 2);
    expect(g_n == 4 && came(3, 1, 1), "the late one comes out with the repaired packet");
    give(r, 1, 1, 2);
    give(r, 1, 3, 4);
    expect(g_n == 4, "twice the same packet changes nothing");

    /* all packets of a picture backwards, with each strip's first packet last */
    for (int k = 3; k >= 0; k--) {
        for (unsigned i = PACKETS; i-- > 0u;) {
            give(r, 2, k, i);
        }
    }
    expect(g_n == 8 && came(4, 2, 3) && came(7, 2, 0), "in any order");

    /* too late: the next picture's strip 0 is out */
    for (unsigned i = 0; i < PACKETS; i++) {
        if (i != 0u) {
            give(r, 3, 0, i);
        }
    }
    give_strip(r, 4, 0);
    give(r, 3, 0, 0);
    expect(g_n == 9 && came(8, 4, 0), "not behind a newer one of the same strip");
    give_strip(r, 3, 1);
    expect(g_n == 10 && came(9, 3, 1), "but behind a newer one of another strip");
    oipc_rtp_destroy(r);
}

static void test_holes(void)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);

    g_seq0 = 7;
    for (unsigned n = 1; n < 60; n++) {
        for (int k = 0; k < 4; k++) {
            for (unsigned i = 0; i < PACKETS; i++) {
                /* a first, a middle and a last packet, a whole strip, a whole picture, and an outage longer than the window */
                if (!((n == 3 && k == 1 && i == 0) || (n == 5 && k == 2 && i == 3) || (n == 7 && k == 3 && i == 4) || (n == 9 && k == 0) ||
                      n == 11 || (n >= 20 && n < 50))) {
                    give(r, n, k, i);
                }
            }
        }
    }
    expect(g_n == 4 * (59 - 31) - 4, "only what has a hole is missing");
    for (int i = 0; i < g_n; i++) {
        expect(g_got[i].right && g_got[i].picture - g_got[0].picture == (uint16_t)g_got[i].picture - 1u, "the number says what is missing");
        expect(g_got[i].begins == (i == 0), "a hole is no beginning");
    }
    oipc_rtp_destroy(r);
}

/* What the sender puts in place of a last strip that will not come: the marker, and no payload */
static struct packet closing(unsigned picture, int strip, uint16_t seq, int last)
{
    const struct oipc_strip_ext e = {4, strip, last, 0, (uint16_t)picture, 896, {0, 224, 448, 672}};
    struct packet p = make(picture, strip, 0);

    p.b[1] |= 0x80;
    p.b[2] = (uint8_t)(seq >> 8);
    p.b[3] = (uint8_t)seq;
    oipc_strip_ext_write(p.b + 12, &e);
    p.len = 12 + OIPC_STRIP_EXT_SIZE;
    return p;
}

static void test_closing_packet(void)
{
    /* the second example of docs/strips.md, from the extension on */
    static const uint8_t known[OIPC_STRIP_EXT_SIZE] = {0x51, 0x53, 0x00, 0x04, 0x14, 0x30, 0x00, 0x00, 0x00, 0x07,
                                                       0x03, 0x80, 0x00, 0x00, 0x00, 0xe0, 0x01, 0xc0, 0x02, 0xa0};
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);
    struct packet p = closing(7, 3, 0, 0);

    expect(p.len == 32u && memcmp(p.b + 12, known, sizeof known) == 0, "the closing packet, as others know it");

    g_seq0 = 65400;
    for (unsigned n = 1; n < 40; n++) {
        for (int k = 0; k < 3; k++) {
            give_strip(r, n, k);
            expect(came(g_n - 1, n, k), "a strip beside one that is missing");
        }
        if (n % 10u != 0u) {
            give_strip(r, n, 3);
            expect(came(g_n - 1, n, 3), "the last strip");
        } else {
            const int before = g_n;

            p = closing(n, 3, (uint16_t)(g_seq0 + (n * 4u + 3u) * PACKETS), 0);
            (void)oipc_rtp_input(r, p.b, p.len);
            expect(g_n == before, "the closing packet is no strip");
            g_seq0 = (uint16_t)(g_seq0 - (PACKETS - 1u)); /* one number used, not five */
        }
    }
    expect(g_n == 39 * 4 - 3, "only the strips that were not sent are missing");
    for (int i = 1; i < g_n; i++) {
        expect(!g_got[i].begins, "and nothing begins anew");
    }

    /* Even marked as the strip's last packet it does not pass for an empty strip, which would shut out the real one. */
    p = closing(40, 3, (uint16_t)(g_seq0 + (40u * 4u + 3u) * PACKETS), 1);
    (void)oipc_rtp_input(r, p.b, p.len);
    give_strip(r, 40, 3);
    expect(came(g_n - 1, 40, 3), "a packet without payload says nothing about the strip");
    oipc_rtp_destroy(r);
}

static void test_beginning(void)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);
    uint64_t last;
    int n;

    g_seq0 = 0;
    for (unsigned p = 1000; p < 1003; p++) {
        give_strip(r, p, 0);
    }
    last = g_got[g_n - 1].picture;
    oipc_rtp_reset(r);
    n = g_n;
    give_strip(r, 5, 0);
    expect(g_n == n + 1 && g_got[n].begins && g_got[n].picture > last, "after a reset: a beginning, and the number still rises");

    /* the sender starts again, and nobody noticed: the same SSRC, other numbers */
    for (unsigned p = 2000; p < 2003; p++) {
        give_strip(r, p, 0);
    }
    last = g_got[g_n - 1].picture;
    n = g_n;
    g_seq0 = 30000;
    for (unsigned p = 1; p < 4; p++) {
        give_strip(r, p, 0);
        give_strip(r, p, 1);
    }
    expect(g_n == n + 6 && g_got[n].begins && came(n, 1, 0), "its first strip is not lost");
    expect(g_n > n && g_got[n].picture > last, "the number still rises");

    /* a single old packet is not a beginning */
    n = g_n;
    g_seq0 = 0;
    give(r, 1000, 0, 0);
    g_seq0 = 30000;
    give_strip(r, 4, 0);
    expect(g_n == n + 1 && !g_got[n].begins, "one stray packet changes nothing");
    oipc_rtp_destroy(r);
}

static void test_usual_way(void)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);
    uint8_t b[64] = {0x80, 0xe0, 0, 1};
    struct packet p;

    /* no extension, another one, and ours with a single strip: whole pictures */
    memcpy(b + 12, "\x40\x01\x0c", 3);
    (void)oipc_rtp_input(r, b, 15);
    b[3] = 2;
    memcpy(b + 12, "\x26\x01\xaf\x11", 4);
    (void)oipc_rtp_input(r, b, 16);
    b[0] = 0x90;
    b[3] = 3;
    memcpy(b + 12, "\xbe\xde\x00\x01\x10\x00\x00\x00\x26\x01\xaf\x11", 12);
    (void)oipc_rtp_input(r, b, 24);
    b[3] = 4;
    oipc_strip_ext_write(b + 12, &(struct oipc_strip_ext){.count = 1, .last = 1, .picture = 1, .rows = 720});
    memcpy(b + 32, "\x26\x01\xaf\x11", 4);
    (void)oipc_rtp_input(r, b, 36);
    expect(g_whole == 3 && g_n == 0, "whole pictures come as before");
    oipc_rtp_destroy(r);

    /* nobody asked for strips, or there are none of that codec */
    for (int i = 0; i < 2; i++) {
        r = begin(i == 0 ? OIPC_RTP_H265 : OIPC_RTP_H264, i);
        give_strip(r, 1, 0);
        expect(g_n == 0 && g_whole == 0, "strips that cannot be used are dropped");
        oipc_rtp_destroy(r);
    }

    r = begin(OIPC_RTP_H265, 1);
    g_seq0 = 0;
    for (int i = 0; i < 7; i++) {
        static const struct { int at; uint8_t v; } wrong[7] = {{16, 0x24}, {16, 0x15}, {16, 0x10}, {17, 0x40}, {25, 1}, {27, 0}, {30, 9}};

        p = make(1, 0, 0);
        p.b[wrong[i].at] = wrong[i].v;
        expect(oipc_rtp_input(r, p.b, p.len) == -1, "a wrong extension is refused");
    }
    p = make(1, 0, 0);
    expect(oipc_rtp_input(r, p.b, 12 + OIPC_STRIP_EXT_SIZE) == -1 && oipc_rtp_input(r, p.b, 20) == -1, "cut off");
    oipc_rtp_destroy(r);
}

/* ---- with a repair that brings packets back behind their neighbours ---- */

static uint16_t g_next; /* sequence number of the next packet that the air unit sends */

static unsigned one_part(unsigned picture, int strip)
{
    (void)picture;
    (void)strip;
    return 1u;
}

/* 5, 5, 5 and 4 packets in the three strips of a picture: about 4 Mbit/s at 100 pictures a second */
static unsigned few_parts(unsigned picture, int strip)
{
    static const unsigned char n[4][3] = {{2, 2, 1}, {1, 2, 2}, {2, 1, 2}, {1, 2, 1}};

    return n[picture % 4u][strip % 3];
}

/* As make(), with `count` strips of parts() packets, and the sequence numbers one after the other */
static struct packet next(unsigned picture, int count, int strip, unsigned i)
{
    const unsigned n = parts(picture, strip);
    struct oipc_strip_ext e = {count, strip, i == n - 1u, (uint16_t)i, (uint16_t)picture, 224 * count, {0, 0, 0, 0}};
    struct packet p = make(picture, strip, 0);
    const uint16_t seq = g_next++;

    for (int k = 0; k < count; k++) {
        e.top[k] = 224 * k;
    }
    p.b[2] = (uint8_t)(seq >> 8);
    p.b[3] = (uint8_t)seq;
    oipc_strip_ext_write(p.b + 12, &e);
    p.b[12 + OIPC_STRIP_EXT_SIZE + 2] = (uint8_t)((i == 0u ? 0x80 : 0) | (e.last ? 0x40 : 0) | 1);
    memset(p.b + 12 + OIPC_STRIP_EXT_SIZE + 3, part_byte(picture & 0xffffu, strip, i), PART);
    return p;
}

static void take(struct oipc_rtp *r, struct packet p) { expect(oipc_rtp_input(r, p.b, p.len) == 0, "a good packet is taken"); }

/* As begin(), and strips of one packet each */
static struct oipc_rtp *begin_small(unsigned fec_k)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);

    oipc_rtp_strips_repaired(r, fec_k);
    g_parts = one_part;
    g_next = 65530;
    return r;
}

/* A picture of four small strips without `gone` (-1: all there), which is returned */
static struct packet small_picture(struct oipc_rtp *r, unsigned picture, int gone)
{
    struct packet lost = {{0}, 0};

    for (int k = 0; k < 4; k++) {
        const struct packet p = next(picture, 4, k, 0);

        if (k == gone) {
            lost = p;
        } else {
            take(r, p);
        }
    }
    return lost;
}

/* A packet of every `each`th block, the one at `place`, comes with the repair, behind the block. The receiver is told `fec_k`.
 * -> strips that did not come */
static int lost_of_film(unsigned block, unsigned fec_k, unsigned place, unsigned offset, unsigned each)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);
    struct packet repaired = {{0}, 0};
    unsigned at = offset; /* in the blocks: the film begins anywhere in one */
    uint64_t newest[3] = {0, 0, 0};
    int came_out;

    oipc_rtp_strips_repaired(r, fec_k);
    g_parts = few_parts;
    g_next = (uint16_t)(65500u + offset);
    for (unsigned n = 1; n <= 24; n++) {
        for (int k = 0; k < 3; k++) {
            for (unsigned i = 0; i < parts(n, k); i++, at++) {
                const struct packet p = next(n, 3, k, i);

                if (at % block == place && at / block % each == 0u && at != offset) {
                    repaired = p;
                } else {
                    take(r, p);
                }
                if (at % block == block - 1u && repaired.len != 0u) {
                    take(r, repaired);
                    repaired.len = 0;
                }
            }
        }
    }
    if (repaired.len != 0u) {
        take(r, repaired);
    }
    oipc_rtp_flush(r);
    came_out = g_n;
    for (int i = 0; i < g_n; i++) {
        expect(g_got[i].right && g_got[i].picture > newest[g_got[i].strip], "whole, and never behind a newer one of its place");
        newest[g_got[i].strip] = g_got[i].picture;
    }
    oipc_rtp_destroy(r);
    g_parts = NULL;
    return 24 * 3 - came_out;
}

static void test_repair_in_time(void)
{
    for (unsigned each = 1; each <= 4; each += 3) {
        int without = 0;
        int with = 0;

        for (unsigned place = 0; place < FEC_K; place++) {
            for (unsigned offset = 0; offset < 5; offset++) {
                without += lost_of_film(FEC_K, 0, place, offset, each);
                with += lost_of_film(FEC_K, FEC_K, place, offset, each);
            }
        }
        printf("one packet repaired in every %u. block: of 2880 strips %d are lost without a wait, %d with it\n", each, without, with);
        expect(without > 0, "the film shows what the wait is for");
        expect(with == 0, "no strip is lost that the repair brought back");
    }
}

/* Air units send other blocks, too: 4, 9 or 12 packets, as their mode says. The receiver has to know how many. */
static void test_other_blocks(void)
{
    static const unsigned char blocks[] = {4, 9, 12};
    int too_short = 0;

    for (size_t b = 0; b < sizeof blocks; b++) {
        for (unsigned place = 0; place < blocks[b]; place++) {
            for (unsigned offset = 0; offset < 5; offset++) {
                expect(lost_of_film(blocks[b], blocks[b], place, offset, 1) == 0, "no strip is lost, whatever the block");
                too_short += lost_of_film(12, 8, place, offset, 1);
            }
        }
    }
    expect(too_short > 0, "the film shows what a wrong number costs");
}

/* The block changes while it runs, and strips wait. */
static void test_block_changes(void)
{
    struct oipc_rtp *r = begin_small(12);
    struct packet p;

    (void)small_picture(r, 1, -1);
    p = small_picture(r, 2, 1);
    (void)small_picture(r, 3, -1);
    expect(g_n == 10, "one waits, 7 packets behind the hole is not enough");
    take(r, p);
    expect(g_n == 12 && came(11, 3, 1), "a repair in time");
    p = small_picture(r, 4, 1);
    (void)small_picture(r, 5, -1);
    expect(g_n == 18, "one waits again");
    oipc_rtp_strips_repaired(r, 4);
    take(r, next(6, 4, 0, 0));
    expect(g_n == 20 && came(18, 5, 1), "with a block of 4 that hole is lost");
    take(r, p);
    expect(g_n == 20, "for good");
    for (int k = 1; k < 4; k++) {
        take(r, next(6, 4, k, 0));
    }
    oipc_rtp_strips_repaired(r, 12);
    p = small_picture(r, 7, 2);
    (void)small_picture(r, 8, -1);
    take(r, next(9, 4, 0, 0));
    take(r, next(9, 4, 1, 0));
    expect(g_n == 31, "and with one of 12 a strip waits again");
    take(r, p);
    expect(g_n == 33 && came(31, 7, 2) && came(32, 8, 2), "for its repair");
    oipc_rtp_destroy(r);
    g_parts = NULL;
}

static void test_wait_for_repair(void)
{
    struct oipc_rtp *r = begin_small(FEC_K);
    struct packet p;

    (void)small_picture(r, 1, -1);
    p = small_picture(r, 2, 1);
    expect(g_n == 7 && came(4, 2, 0) && came(5, 2, 2) && came(6, 2, 3), "the other places do not wait");
    take(r, next(3, 4, 0, 0));
    take(r, next(3, 4, 1, 0));
    expect(g_n == 8 && came(7, 3, 0), "the next one of that place does");
    take(r, next(3, 4, 2, 0));
    expect(g_n == 9 && came(8, 3, 2), "and nobody waits for it");
    take(r, p);
    expect(g_n == 11 && came(9, 2, 1) && came(10, 3, 1), "the repaired one, and the one that waited for it");
    take(r, next(3, 4, 3, 0));
    expect(g_n == 12 && came(11, 3, 3), "and on");

    /* lost for good: known when a packet of the next block is there */
    (void)small_picture(r, 4, 1);
    (void)small_picture(r, 5, -1);
    expect(g_n == 18 && came(17, 5, 3), "it still may come");
    take(r, next(6, 4, 0, 0));
    expect(g_n == 19 && came(18, 6, 0), "still");
    take(r, next(6, 4, 1, 0));
    expect(g_n == 21 && came(19, 5, 1) && came(20, 6, 1), "now it cannot, and both go, in order");
    oipc_rtp_destroy(r);

    /* two places, and two pictures of one of them, wait for the same block */
    r = begin_small(16);
    (void)small_picture(r, 1, -1);
    take(r, next(2, 4, 0, 0));
    p = next(2, 4, 1, 0);
    (void)next(2, 4, 2, 0);
    take(r, next(2, 4, 3, 0));
    (void)small_picture(r, 3, -1);
    (void)small_picture(r, 4, -1);
    expect(g_n == 10, "places 1 and 2 wait");
    take(r, p);
    expect(g_n == 13 && came(10, 2, 1) && came(11, 3, 1) && came(12, 4, 1), "one place comes, and does not take the other with it");
    oipc_rtp_flush(r);
    expect(g_n == 15 && came(13, 3, 2) && came(14, 4, 2), "at the end the rest comes out");
    oipc_rtp_flush(r);
    expect(g_n == 15, "once");
    oipc_rtp_destroy(r);
    g_parts = NULL;
}

/* Where every number came, or nothing says that one is missing, there is nothing to wait for. */
static void test_no_wait_without_a_hole(void)
{
    struct oipc_rtp *r = begin_small(FEC_K);
    struct packet p;

    /* begins in the middle of a picture: what was before it will not come */
    g_next++;
    take(r, next(1, 4, 2, 0));
    take(r, next(1, 4, 3, 0));
    (void)small_picture(r, 2, -1);
    expect(g_n == 6, "nobody waits for what was before the first packet");

    /* not sent, and nothing in its place */
    take(r, next(3, 4, 0, 0));
    take(r, next(3, 4, 2, 0));
    take(r, next(3, 4, 3, 0));
    (void)small_picture(r, 4, -1);
    expect(g_n == 13, "nobody waits for a strip that was not sent");

    /* nor for one in whose place the closing packet came */
    for (int k = 0; k < 3; k++) {
        take(r, next(5, 4, k, 0));
    }
    p = closing(5, 3, g_next++, 0);
    expect(oipc_rtp_input(r, p.b, p.len) == -1, "the closing packet is none of a strip");
    (void)small_picture(r, 6, -1);
    expect(g_n == 20 && came(19, 6, 3), "nor for one that the closing packet says will not come");

    /* the closing packet can itself be what shows that a missing one is lost */
    (void)small_picture(r, 7, 3);
    (void)small_picture(r, 8, -1);
    expect(g_n == 26, "strip 3 waits");
    for (int k = 0; k < 3; k++) {
        take(r, next(9, 4, k, 0));
    }
    expect(g_n == 29, "still");
    p = closing(9, 3, g_next++, 0);
    (void)oipc_rtp_input(r, p.b, p.len);
    expect(g_n == 30 && came(29, 8, 3), "its number counts as received");
    oipc_rtp_destroy(r);
    g_parts = NULL;
}

/* The packets stop while a strip waits: it does not wait for ever. */
static void test_wait_ends(void)
{
    struct oipc_rtp *r = begin_small(FEC_K);
    struct packet p;

    expect(oipc_rtp_strips_due(r, 5) == 0u, "nothing came, nothing waits");
    (void)small_picture(r, 1, -1);
    expect(oipc_rtp_strips_due(r, 1000) == 0u, "nothing waits");
    p = small_picture(r, 2, 1);
    (void)small_picture(r, 3, -1);
    expect(g_n == 10 && oipc_rtp_strips_due(r, 2000) == 2000u + OIPC_RTP_STRIP_WAIT_US, "one waits, and says until when");
    expect(oipc_rtp_strips_due(r, 1999u + OIPC_RTP_STRIP_WAIT_US) != 0u && g_n == 10, "not yet");
    expect(oipc_rtp_strips_due(r, 2000u + OIPC_RTP_STRIP_WAIT_US) == 0u && g_n == 11 && came(10, 3, 1), "now it goes");
    take(r, p);
    expect(g_n == 11, "after that the repair comes too late");

    /* a larger block takes longer */
    oipc_rtp_strips_repaired(r, 2u * FEC_K);
    (void)small_picture(r, 4, 1);
    (void)small_picture(r, 5, -1);
    expect(g_n == 17 && oipc_rtp_strips_due(r, 1000000) == 1000000u + 2u * OIPC_RTP_STRIP_WAIT_US, "twice the block, twice the time");
    expect(oipc_rtp_strips_due(r, 999999u + 2u * OIPC_RTP_STRIP_WAIT_US) != 0u && g_n == 17, "not yet");
    expect(oipc_rtp_strips_due(r, 1000000u + 2u * OIPC_RTP_STRIP_WAIT_US) == 0u && g_n == 18, "now");
    oipc_rtp_strips_repaired(r, FEC_K);

    /* the stream ends, or begins anew */
    for (int i = 0; i < 2; i++) {
        const int n = g_n;

        (void)small_picture(r, 6u + 2u * (unsigned)i, 2);
        (void)small_picture(r, 7u + 2u * (unsigned)i, -1);
        expect(g_n == n + 6, "one waits, also right after a beginning");
        if (i == 0) {
            oipc_rtp_reset(r);
        } else {
            g_next = (uint16_t)(g_next - 30000u); /* another beginning, with older numbers, that nobody told */
            (void)small_picture(r, 2000, -1);
        }
        expect(g_n >= n + 7 && came(n + 6, 7u + 2u * (unsigned)i, 2) && !g_got[n + 6].begins, "it belongs to what was before");
    }
    expect(came(g_n - 4, 2000, 0) && g_got[g_n - 4].begins, "then the new one");
    oipc_rtp_destroy(r);
    g_parts = NULL;
}

/* Any bytes in the header and the extension: nothing but the sanitizers to say that it went well, and then it works again */
static void test_garbage(unsigned fec_k)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);
    int n;

    oipc_rtp_strips_repaired(r, fec_k);
    srand(1);
    g_seq0 = 0;
    for (unsigned i = 0; i < 60000u; i++) {
        struct packet p = make(i / 20u, (int)(i / 5u % 4u), i % 5u);
        uint8_t *exact;

        for (int k = rand() % 4; k > 0; k--) {
            p.b[rand() % (int)p.len] ^= (uint8_t)(1 << rand() % 8);
        }
        if (rand() % 10 == 0) {
            p.len = (size_t)rand() % (p.len + 1u);
        }
        exact = malloc(p.len + 1u); /* so that a step beyond it is seen */
        if (exact == NULL) {
            abort();
        }
        memcpy(exact + 1, p.b, p.len);
        (void)oipc_rtp_input(r, exact + 1, p.len);
        free(exact);
        if (fec_k != 0u) {
            (void)oipc_rtp_strips_due(r, i * 1000u);
        }
        if (rand() % 2000 == 0) {
            rand() % 2 ? oipc_rtp_reset(r) : oipc_rtp_flush(r);
        }
        g_n %= GOT_MAX / 2;
    }
    g_seq0 = 9;
    for (unsigned p = 100; p < 110; p++) {
        give_strip(r, p, 0);
        (void)oipc_rtp_strips_due(r, 100000000u + p * 100000u);
    }
    n = g_n;
    give_strip(r, 110, 0);
    expect(g_n == n + 1 && came(n, 110, 0), "after all that a good stream comes through");
    oipc_rtp_destroy(r);
}

/* Others are written against these bytes. The first is the example of docs/strips.md; if this fails, the code is wrong, not the test. */
static void test_frozen(void)
{
    static const struct {
        uint8_t packet[34];
        struct oipc_strip_ext e;
    } known[] = {
        {{0x90, 0x60, 0x12, 0x34, 0x00, 0x01, 0x5f, 0x90, 0xaa, 0xbb, 0xcc, 0xdd, 0x51, 0x53, 0x00, 0x04, 0x14,
          0x22, 0x00, 0x00, 0x00, 0x07, 0x03, 0x80, 0x00, 0x00, 0x00, 0xe0, 0x01, 0xc0, 0x02, 0xa0, 0x02, 0x01},
         {4, 2, 1, 0, 7, 896, {0, 224, 448, 672}}},
        {{0x90, 0xe0, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0x51, 0x53, 0x00, 0x04, 0x12,
          0x10, 0x01, 0x02, 0xfe, 0xdc, 0x02, 0xc0, 0x00, 0x00, 0x01, 0x60, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01},
         {2, 1, 0, 0x0102, 0xfedc, 704, {0, 352, 0, 0}}},
    };

    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        const struct oipc_strip_ext *e = &known[i].e;
        struct oipc_strip_ext got;
        uint8_t out[OIPC_STRIP_EXT_SIZE];

        memset(&got, 0, sizeof got);
        oipc_strip_ext_write(out, e);
        expect(sizeof out == 20u && memcmp(out, known[i].packet + 12, sizeof out) == 0, "the extension's bytes, as others know them");
        expect(oipc_strip_ext_read(known[i].packet, sizeof known[i].packet, &got) == 1 && got.count == e->count && got.strip == e->strip &&
                   got.last == e->last && got.packet == e->packet && got.picture == e->picture && got.rows == e->rows &&
                   memcmp(got.top, e->top, sizeof got.top) == 0,
               "and what they mean");
    }
}

int main(void)
{
    test_frozen();
    test_in_order();
    test_late();
    test_holes();
    test_closing_packet();
    test_beginning();
    test_usual_way();
    test_repair_in_time();
    test_other_blocks();
    test_block_changes();
    test_wait_for_repair();
    test_no_wait_without_a_hole();
    test_wait_ends();
    test_garbage(0);
    test_garbage(FEC_K);
    if (failures == 0) {
        puts("oipc_rtp_strips_test: OK");
    }
    return failures != 0;
}
