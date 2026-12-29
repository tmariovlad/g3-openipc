/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _DEFAULT_SOURCE
#include "oipc_video.h"
#include "video_out.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void oipc_video_hal_fake_reset(void);
unsigned oipc_video_hal_fake_submit_count(void);
int oipc_video_hal_fake_submit_get(unsigned i, const uint8_t **data, size_t *len, uint32_t *codec);

static int failures;

static const uint8_t annexb[4] = {0, 0, 0, 1};

static void expect(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static size_t make_rtp(uint8_t *out, uint16_t seq, uint32_t ts, int marker, const uint8_t *pay, size_t pay_len)
{
    out[0] = 0x80;
    out[1] = (uint8_t)((marker ? 0x80 : 0) | 96);
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)(seq);
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)(ts);
    memset(out + 8, 0x22, 4);
    if (pay_len) {
        memcpy(out + 12, pay, pay_len);
    }
    return 12u + pay_len;
}

static size_t build_h265_key_annexb_au(uint8_t *out)
{
    static const uint8_t vps[] = {0x40, 0x01, 0x0c, 0x01};
    static const uint8_t sps[] = {0x42, 0x01, 0x01, 0x01};
    static const uint8_t pps[] = {0x44, 0x01, 0xc0, 0x00};
    static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x09};
    const uint8_t *nals[] = {vps, sps, pps, idr};
    const size_t nlens[] = {sizeof vps, sizeof sps, sizeof pps, sizeof idr};
    size_t off = 0;
    for (size_t k = 0; k < 4; k++) {
        memcpy(out + off, annexb, sizeof annexb);
        off += sizeof annexb;
        memcpy(out + off, nals[k], nlens[k]);
        off += nlens[k];
    }
    return off;
}

static void feed_h265_key_ap(struct oipc_video *pipe)
{
    static const uint8_t vps[] = {0x40, 0x01, 0x0c, 0x01};
    static const uint8_t sps[] = {0x42, 0x01, 0x01, 0x01};
    static const uint8_t pps[] = {0x44, 0x01, 0xc0, 0x00};
    static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x09};
    uint8_t ap[128];
    ap[0] = 0x60;
    ap[1] = 0x01;
    size_t off = 2;
    const uint8_t *nals[] = {vps, sps, pps, idr};
    const size_t nlens[] = {sizeof vps, sizeof sps, sizeof pps, sizeof idr};
    for (size_t k = 0; k < 4; k++) {
        ap[off++] = (uint8_t)(nlens[k] >> 8);
        ap[off++] = (uint8_t)nlens[k];
        memcpy(ap + off, nals[k], nlens[k]);
        off += nlens[k];
    }
    uint8_t rtp[256];
    size_t n = make_rtp(rtp, 1, 100, 1, ap, off);
    expect(oipc_video_rtp_input(pipe, rtp, n) == 0, "rtp key ap in");
}

static void test_rtp_to_fake_decoder(void)
{
    uint8_t exp[128];
    const size_t exp_len = build_h265_key_annexb_au(exp);

    oipc_video_hal_fake_reset();
    struct oipc_video *pipe = oipc_video_create(OIPC_RTP_H265, 1920, 1080, 0, 0, 0);
    expect(pipe != NULL, "oipc_video_create");
    if (!pipe) {
        return;
    }

    feed_h265_key_ap(pipe);
    usleep(200000);

    expect(oipc_video_hal_fake_submit_count() == 1u, "exactly one decoder submit");

    const uint8_t *got = NULL;
    size_t got_len = 0;
    uint32_t codec = 0xffu;
    expect(oipc_video_hal_fake_submit_get(0, &got, &got_len, &codec) == 0, "submit readback");
    expect(got_len == exp_len, "submit length");
    expect(got && memcmp(got, exp, exp_len) == 0, "submit annex-b bytes");
    expect(codec == 1u, "hevc codec tag");

    struct fpvos_video_out *dec = oipc_video_decoder(pipe);
    uint32_t decoded = 0, pushed = 0, errors = 0;
    fpvos_video_stats(dec, &decoded, &pushed, NULL, &errors);
    expect(decoded == 1u, "fake decoder decoded once");
    expect(pushed >= 1u, "fake decoder pushed");
    expect(errors == 0u, "no decoder errors");

    oipc_video_destroy(pipe);
}

static void test_nonkey_before_key_no_submit(void)
{
    static const uint8_t nonkey[] = {0x02, 0x01, 0x55, 0x66};
    uint8_t rtp[128];

    oipc_video_hal_fake_reset();
    struct oipc_video *pipe = oipc_video_create(OIPC_RTP_H265, 1920, 1080, 0, 0, 0);
    expect(pipe != NULL, "oipc_video_create nonkey");
    if (!pipe) {
        return;
    }

    size_t n = make_rtp(rtp, 1, 50, 1, nonkey, sizeof nonkey);
    expect(oipc_video_rtp_input(pipe, rtp, n) == 0, "rtp nonkey in");
    usleep(100000);

    expect(oipc_video_hal_fake_submit_count() == 0u, "nonkey submits nothing");

    struct fpvos_video_out *dec = oipc_video_decoder(pipe);
    uint32_t decoded = 0, errors = 0;
    fpvos_video_stats(dec, &decoded, NULL, NULL, &errors);
    expect(decoded == 0u, "no decode without key");
    expect(errors == 0u, "no errors on dropped nonkey");

    oipc_video_destroy(pipe);
}

int main(void)
{
    test_rtp_to_fake_decoder();
    test_nonkey_before_key_no_submit();
    if (failures) {
        fprintf(stderr, "oipc_video_test: %d failure(s)\n", failures);
        return 1;
    }
    puts("oipc_video_test: OK");
    return 0;
}