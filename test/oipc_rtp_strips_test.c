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

static uint8_t part_byte(unsigned picture, int strip, unsigned packet) { return (uint8_t)(1u + picture * 31u + (unsigned)strip * 7u + packet); }

static void on_strip(void *ctx, const struct oipc_rtp_strip *s, const uint8_t *data, size_t len)
{
    struct got *g = &g_got[g_n < GOT_MAX ? g_n++ : GOT_MAX - 1];

    (void)ctx;
    g->picture = s->picture;
    g->strip = s->strip;
    g->begins = s->begins;
    g->form = s->form;
    g->right = len == 4u + 2u + PACKETS * PART && data[3] == 1 && data[4] == 0x02;
    for (unsigned i = 0; g->right && i < PACKETS * PART; i++) {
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

/* Any bytes in the header and the extension: nothing but the sanitizers to say that it went well, and then it works again */
static void test_garbage(void)
{
    struct oipc_rtp *r = begin(OIPC_RTP_H265, 1);
    int n;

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
        if (rand() % 2000 == 0) {
            rand() % 2 ? oipc_rtp_reset(r) : oipc_rtp_flush(r);
        }
        g_n %= GOT_MAX / 2;
    }
    g_seq0 = 9;
    for (unsigned p = 100; p < 110; p++) {
        give_strip(r, p, 0);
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
    test_garbage();
    if (failures == 0) {
        puts("oipc_rtp_strips_test: OK");
    }
    return failures != 0;
}
