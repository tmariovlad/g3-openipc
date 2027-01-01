/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _DEFAULT_SOURCE
#include "fpvos_enlarge.h"
#include "oipc_h264_sps.h"
#include "oipc_stream.h"
#include "oipc_video.h"
#include "video_out.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void oipc_video_hal_fake_reset(void);
void oipc_video_hal_fake_set_stalled(int stalled);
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
    struct oipc_video *pipe = oipc_video_create(OIPC_RTP_H265, 1920, 1080, 0, 0);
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
    struct oipc_video *pipe = oipc_video_create(OIPC_RTP_H265, 1920, 1080, 0, 0);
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

static const uint8_t h265_vps[] = {0x40, 0x01, 0x0c, 0x01};
static const uint8_t h265_pps[] = {0x44, 0x01, 0xc0, 0x00};
/* sequence parameter sets as x265 and x264 write them */
static const uint8_t h265_720[] = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03,
                                   0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x02, 0x80, 0x80, 0x2d, 0x16, 0x59, 0x59,
                                   0xa4, 0x93, 0x2b, 0xc0, 0x5a, 0x02, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00,
                                   0x03, 0x00, 0x78, 0x10};
static const uint8_t h265_1080[] = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00,
                                    0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x7b, 0xa0, 0x03, 0xc0, 0x80,
                                    0x10, 0xe5, 0x96, 0x56, 0x69, 0x24, 0xca, 0xf0, 0x16, 0x80, 0x80,
                                    0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x1e, 0x04};

static void feed_h265_key(struct oipc_video *pipe, uint16_t seq, const uint8_t *sps, size_t sps_len)
{
    static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x09};
    const uint8_t *nals[] = {h265_vps, sps, h265_pps, idr};
    const size_t lens[] = {sizeof h265_vps, sps_len, sizeof h265_pps, sizeof idr};
    uint8_t rtp[256];

    for (unsigned i = 0; i < 4; i++) {
        size_t n = make_rtp(rtp, (uint16_t)(seq + i), 1000u * seq, i == 3, nals[i], lens[i]);
        expect(oipc_video_rtp_input(pipe, rtp, n) == 0, "key packet in");
    }
}

static void test_size_from_stream(void)
{
    struct oipc_video *pipe;
    int w = 0;
    int h = 0;

    oipc_video_hal_fake_reset();
    pipe = oipc_video_create(OIPC_RTP_H265, 0, 0, 0, 0);
    expect(pipe != NULL, "create without a size");
    if (!pipe) {
        return;
    }
    expect(oipc_video_decoder(pipe) == NULL, "no decoder before the first picture");
    feed_h265_key(pipe, 1, h265_720, sizeof h265_720);
    expect(oipc_video_decoder(pipe) != NULL, "decoder opened by the first picture");
    expect(oipc_video_size(pipe, &w, &h) == 1 && w == 1280 && h == 720, "720p from the stream");
    expect(oipc_video_state(pipe) == OIPC_VIDEO_RUNNING, "running");
    usleep(100000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "first picture decoded");

    /* the decoder cannot be opened a second time in one process */
    feed_h265_key(pipe, 5, h265_1080, sizeof h265_1080);
    expect(oipc_video_state(pipe) == OIPC_VIDEO_SIZE_CHANGED, "size change reported");
    usleep(100000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "other size not given to this decoder");
    oipc_video_destroy(pipe);
}

static void test_h264_size(void)
{
    static const struct {
        const char *hex;
        int w, h;
    } cases[] = {
        {"6742c020d9005005bb0110000003001000000780f1832480", 1280, 720},
        {"674d4020eca02802dd8088000003000800000303c078c18cb0", 1280, 720},
        {"67640020acd9405005bb0110000003001000000780f1831960", 1280, 720},
        {"6742c02ad900780227e5c044000003000400000301e03c60c920", 1920, 1080},
        {"6764002aacd940780227e5c044000003000400000301e03c60c658", 1920, 1080},
        {"674d402aeca02d0113f2e022000003000200000300f01e30632c", 1440, 1080},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint8_t au[80] = {0, 0, 0, 1};
        size_t n = 4;
        int w = 0;
        int h = 0;
        unsigned b;

        for (const char *p = cases[i].hex; sscanf(p, "%2x", &b) == 1; p += 2) {
            au[n++] = (uint8_t)b;
        }
        expect(oipc_h264_size(au, n, &w, &h) == 1 && w == cases[i].w && h == cases[i].h, cases[i].hex);
        for (size_t cut = 0; cut < 12; cut++) {
            (void)oipc_h264_size(au, cut, &w, &h);
            expect(oipc_h264_size(au, cut, &w, &h) == 0, "cut short");
        }
    }
}

static void test_refused_picture_is_a_loss(void)
{
    static const uint8_t p[] = {0x02, 0x01, 0xd0, 0x66};
    static uint8_t big[4000];
    uint8_t rtp[4096];
    struct oipc_video *pipe;
    uint16_t seq = 5;

    oipc_video_hal_fake_reset();
    pipe = oipc_video_create(OIPC_RTP_H265, 0, 0, 0, 0);
    expect(pipe != NULL, "create refused");
    if (!pipe) {
        return;
    }
    feed_h265_key(pipe, 1, h265_1080, sizeof h265_1080);
    /* a picture above the 1 MiB of a decoder buffer */
    memset(big, 0x55, sizeof big);
    big[0] = 0x02;
    big[1] = 0x01;
    for (int i = 0; i < 270; i++, seq++) {
        size_t n = make_rtp(rtp, seq, 90000u, i == 269, big, sizeof big);
        (void)oipc_video_rtp_input(pipe, rtp, n);
    }
    expect(oipc_video_refused(pipe) == 1u, "refusal counted");
    expect(oipc_video_rtp_input(pipe, rtp, make_rtp(rtp, seq, 91500u, 1, p, sizeof p)) == 0, "next picture in");
    usleep(100000);
    expect(oipc_video_hal_fake_submit_count() == 2u, "the picture after it is decoded");
    oipc_video_destroy(pipe);
}

/* 640x480 and 2560x1440 */
static const uint8_t h264_480[] = {0x67, 0x42, 0xc0, 0x32, 0xda, 0x02, 0x80, 0xf6, 0x40};
static const uint8_t h264_1440[] = {0x67, 0x42, 0xc0, 0x32, 0xda, 0x00, 0xa0, 0x02, 0xd6, 0x40};

static void test_too_large(void)
{
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t idr[] = {0x65, 0x88, 0xaa, 0xbb};
    const uint8_t *nals[] = {h264_1440, pps, idr};
    const size_t lens[] = {sizeof h264_1440, sizeof pps, sizeof idr};
    uint8_t rtp[64];
    struct oipc_video *pipe;
    int w = 0;
    int h = 0;

    oipc_video_hal_fake_reset();
    pipe = oipc_video_create(OIPC_RTP_H264, 0, 0, 0, 0);
    expect(pipe != NULL, "create too large");
    if (!pipe) {
        return;
    }
    for (unsigned i = 0; i < 3; i++) {
        (void)oipc_video_rtp_input(pipe, rtp, make_rtp(rtp, (uint16_t)(1u + i), 100u, i == 2, nals[i], lens[i]));
    }
    expect(oipc_video_state(pipe) == OIPC_VIDEO_TOO_LARGE, "a picture the decoder cannot take is named");
    expect(oipc_video_size(pipe, &w, &h) == 1 && w == 2560 && h == 1440, "and its size");
    expect(oipc_video_decoder(pipe) == NULL, "no decoder for it");
    oipc_video_destroy(pipe);
}

static void test_stalled_decoder(void)
{
    struct oipc_video *pipe;
    unsigned i = 0;

    oipc_video_hal_fake_reset();
    oipc_video_hal_fake_set_stalled(1);
    pipe = oipc_video_create(OIPC_RTP_H265, 0, 0, 0, 0);
    expect(pipe != NULL, "create stalled");
    if (!pipe) {
        return;
    }
    for (; i < 60u && oipc_video_state(pipe) == OIPC_VIDEO_RUNNING; i++) {
        feed_h265_key(pipe, (uint16_t)(1u + 4u * i), h265_720, sizeof h265_720);
    }
    expect(oipc_video_state(pipe) == OIPC_VIDEO_STALLED, "a decoder that gives no buffer back is noticed");
    oipc_video_hal_fake_set_stalled(0);
    oipc_video_destroy(pipe);
}

static void test_small_picture_is_enlarged(void)
{
    uint8_t au[4 + sizeof h264_480] = {0, 0, 0, 1};
    int w = 0;
    int h = 0;

    memcpy(au + 4, h264_480, sizeof h264_480);
    expect(oipc_h264_size(au, sizeof au, &w, &h) == 1 && w == 640 && h == 480, "640x480 read");
    expect(fpvos_enlarge_width(640, 480) == 1440, "640x480 fills the height");
    expect(fpvos_enlarge_width(1280, 720) == 1920 && fpvos_enlarge_width(1920, 1080) == 0, "the others as before");
}

/* Several streams on one port: only the one with parameter sets is the video. */
static void test_stream_choice(void)
{
    static const uint8_t slice[] = {0x02, 0x01, 0xd0, 0x66};
    static const uint8_t sound[] = {0xfc, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t frag_h265[] = {0x62, 0x01, 0x81, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00};
    struct oipc_stream s;
    uint8_t p[128];
    size_t n;

    expect(oipc_stream_payload_codec(h265_720, sizeof h265_720) == OIPC_RTP_H265, "an H.265 SPS");
    expect(oipc_stream_payload_codec(h264_480, sizeof h264_480) == OIPC_RTP_H264, "an H.264 SPS");
    expect(oipc_stream_payload_codec(slice, sizeof slice) == OIPC_STREAM_UNKNOWN, "a slice says nothing");
    expect(oipc_stream_payload_codec(pps, sizeof pps) == OIPC_STREAM_UNKNOWN, "nor does a PPS");
    expect(oipc_stream_payload_codec(sound, sizeof sound) == OIPC_STREAM_UNKNOWN, "nor sound");
    expect(oipc_stream_payload_codec(frag_h265, sizeof frag_h265) == OIPC_STREAM_UNKNOWN, "nor a fragment");

    oipc_stream_init(&s);
    expect(oipc_stream_look(&s, p, 5, 0) == OIPC_STREAM_OTHER, "not RTP");
    n = make_rtp(p, 1, 1, 0, slice, sizeof slice);
    expect(oipc_stream_look(&s, p, n, 1000) == OIPC_STREAM_UNDECIDED, "nothing known yet");
    n = make_rtp(p, 2, 1, 0, h265_720, sizeof h265_720);
    expect(oipc_stream_look(&s, p, n, 2000) == OIPC_STREAM_VIDEO_NEW && s.codec == OIPC_RTP_H265, "found");
    expect(oipc_stream_look(&s, p, n, 3000) == OIPC_STREAM_VIDEO, "once");
    n = make_rtp(p, 3, 1, 0, slice, sizeof slice);
    expect(oipc_stream_look(&s, p, n, 4000) == OIPC_STREAM_VIDEO, "its slices");
    n = make_rtp(p, 4, 1, 0, slice, 0);
    expect(oipc_stream_look(&s, p, n, 4500) == OIPC_STREAM_VIDEO, "a packet without payload, whose number counts");
    p[1] ^= 1u;
    expect(oipc_stream_look(&s, p, n, 4600) == OIPC_STREAM_OTHER, "but not one of another stream");
    n = make_rtp(p, 900, 1, 0, sound, sizeof sound);
    p[1] = 98;
    p[8] = 0x77;
    expect(oipc_stream_look(&s, p, n, 5000) == OIPC_STREAM_OTHER, "sound beside it");
    /* the air unit's program started again: another SSRC */
    n = make_rtp(p, 70, 1, 0, h265_720, sizeof h265_720);
    p[8] = 0x55;
    expect(oipc_stream_look(&s, p, n, 6000) == OIPC_STREAM_VIDEO_NEW, "a new start");
    /* a second picture stream with a type of its own, first beside the video, then alone */
    n = make_rtp(p, 5, 1, 0, h264_480, sizeof h264_480);
    p[1] = 97;
    p[8] = 0x99;
    expect(oipc_stream_look(&s, p, n, 7000) == OIPC_STREAM_OTHER, "a second one beside it");
    expect(oipc_stream_look(&s, p, n, 6000 + OIPC_STREAM_SILENT_US) == OIPC_STREAM_VIDEO_NEW && s.codec == OIPC_RTP_H264, "and alone");
}

int main(void)
{
    test_too_large();
    test_stalled_decoder();
    test_small_picture_is_enlarged();
    test_stream_choice();
    test_size_from_stream();
    test_h264_size();
    test_refused_picture_is_a_loss();
    test_rtp_to_fake_decoder();
    test_nonkey_before_key_no_submit();
    if (failures) {
        fprintf(stderr, "oipc_video_test: %d failure(s)\n", failures);
        return 1;
    }
    puts("oipc_video_test: OK");
    return 0;
}