/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* What a lost packet, and a stream without periodic keyframes, do to the pictures that come out of oipc_rtp. */
#undef NDEBUG
#include "oipc_rtp.h"

#include <stdio.h>
#include <string.h>

#define PACKETS 12
#define FRAME_TICKS 1500u
#define NAL_P 1
#define NAL_IDR 19

static struct oipc_rtp *g_rtp;
static int g_pictures;
static int g_first_nal;
static uint16_t g_seq;
static int g_sent;
static int g_drop_at;
static int g_lose_from;
static int g_lose_to;
static int failures;

static void on_picture(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    (void)ctx;
    (void)keyframe;
    if (g_pictures == 0 && len > 4u) {
        g_first_nal = (data[4] >> 1) & 0x3f;
    }
    g_pictures++;
    if (g_pictures >= g_lose_from && g_pictures < g_lose_to) {
        oipc_rtp_picture_lost(g_rtp);
    }
}

static void begin(unsigned damaged_max, unsigned keyframe_wait)
{
    struct oipc_rtp_cfg cfg = {
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_picture,
        .reorder_depth = 8,
        .damaged_run_max = damaged_max,
        .keyframe_wait_max = keyframe_wait,
    };

    g_pictures = 0;
    g_first_nal = -1;
    g_seq = 65000; /* wraps on the way */
    g_sent = 0;
    g_drop_at = -1;
    g_lose_from = 0;
    g_lose_to = 0;
    g_rtp = oipc_rtp_create(&cfg);
}

static void end(const char *what, int low, int high)
{
    oipc_rtp_flush(g_rtp);
    oipc_rtp_destroy(g_rtp);
    if (g_pictures < low || g_pictures > high) {
        fprintf(stderr, "FAIL: %s: %d pictures, expected %d to %d\n", what, g_pictures, low, high);
        failures++;
    }
}

static void packet(uint32_t ts, int marker, const uint8_t *pay, size_t len)
{
    uint8_t b[256] = {0x80, (uint8_t)(97 | (marker ? 0x80 : 0))};

    b[2] = (uint8_t)(g_seq >> 8);
    b[3] = (uint8_t)g_seq;
    g_seq++;
    b[4] = (uint8_t)(ts >> 24);
    b[5] = (uint8_t)(ts >> 16);
    b[6] = (uint8_t)(ts >> 8);
    b[7] = (uint8_t)ts;
    memcpy(b + 12, pay, len);
    if (g_sent++ != g_drop_at) {
        (void)oipc_rtp_input(g_rtp, b, 12 + len);
    }
}

static void parameter_sets(uint32_t ts)
{
    static const uint8_t vps[] = {0x40, 1, 1, 1};
    static const uint8_t sps[] = {0x42, 1, 1, 1};
    static const uint8_t pps[] = {0x44, 1, 1, 1};

    packet(ts, 0, vps, sizeof vps);
    packet(ts, 0, sps, sizeof sps);
    packet(ts, 0, pps, sizeof pps);
}

static void picture(int number, int nal)
{
    for (int i = 0; i < PACKETS; i++) {
        uint8_t b[100] = {49 << 1, 1};

        b[2] = (uint8_t)(nal | (i == 0 ? 0x80 : 0) | (i == PACKETS - 1 ? 0x40 : 0));
        b[3] = i == 0 ? 0x80 : 0x20;
        packet((uint32_t)number * FRAME_TICKS, i == PACKETS - 1, b, sizeof b);
    }
}

/* `idr_every` 0: a single one at the start; `ps` as well */
static void stream(int from, int to, int idr_every, int damage_from, int damage_to)
{
    for (int n = from; n < to; n++) {
        const int idr = n == 0 || (idr_every && n % idr_every == 0);

        if (idr) {
            parameter_sets((uint32_t)n * FRAME_TICKS);
        }
        if (n >= damage_from && n < damage_to) {
            g_drop_at = g_sent + 5;
        }
        picture(n, idr ? NAL_IDR : NAL_P);
    }
}

int main(void)
{
    /* the default: nothing after a damaged picture until a keyframe */
    begin(0, 0);
    stream(0, 600, 60, 121, 122);
    end("default policy", 541, 541);

    begin(4, 30);
    stream(0, 600, 60, 121, 122);
    end("keyframes every 60, one picture damaged", 599, 599);

    begin(4, 30);
    stream(0, 600, 0, 100, 101);
    end("a single keyframe, one picture damaged", 599, 599);

    begin(4, 30);
    stream(0, 600, 60, 160, 164);
    end("four damaged in a row wait for the keyframe", 580, 580);

    begin(4, 30);
    stream(0, 600, 0, 100, 104);
    end("four damaged in a row, no keyframe to come", 560, 570);

    /* joined in the middle: parameter sets are repeated, keyframes are not */
    begin(4, 30);
    for (int n = 1; n < 600; n++) {
        if (n % 60 == 1) {
            parameter_sets((uint32_t)n * FRAME_TICKS);
        }
        picture(n, NAL_P);
    }
    end("joined without a keyframe", 560, 575);
    if (g_first_nal != 32) {
        fprintf(stderr, "FAIL: joined without a keyframe: starts with NAL type %d, not with the parameter sets\n",
                g_first_nal);
        failures++;
    }

    begin(4, 30);
    stream(1, 600, 0, 0, 0);
    end("no parameter sets at all", 0, 0);

    /* a picture the decoder refused counts as damaged */
    begin(1, 0);
    g_lose_from = 10;
    g_lose_to = 11;
    stream(0, 120, 60, 0, 0);
    end("refused by the decoder", 70, 70);

    /* four of them in a row count like four damaged ones: nothing after them until the keyframe */
    begin(4, 0);
    g_lose_from = 10;
    g_lose_to = 14;
    stream(0, 120, 60, 0, 0);
    end("refused four times in a row", 73, 73);

    if (failures == 0) {
        puts("oipc_rtp_loss_test: OK");
    }
    return failures != 0;
}
