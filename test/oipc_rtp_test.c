/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_rtp.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void expect(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static const uint8_t annexb[4] = {0, 0, 0, 1};

static size_t make_rtp(uint8_t *out, uint16_t seq, uint32_t ts, int marker, const uint8_t *pay,
                       size_t pay_len)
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

static size_t make_rtp_padded(uint8_t *out, uint16_t seq, uint32_t ts, int marker, const uint8_t *pay,
                              size_t pay_len, uint8_t pad_len)
{
    out[0] = 0xa0;
    out[1] = (uint8_t)((marker ? 0x80 : 0) | 96);
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)(seq);
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)(ts);
    memset(out + 8, 0x22, 4);
    memcpy(out + 12, pay, pay_len);
    if (pad_len > 1u) {
        memset(out + 12 + pay_len, 0, (size_t)pad_len - 1u);
    }
    out[12 + pay_len + (size_t)pad_len - 1u] = pad_len;
    return 12u + pay_len + pad_len;
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    int keyframe;
    int got;
    int au_count;
    unsigned ignore_before;
} au_sink;

#define OIPC_ANNEXB_LEN 4u

static void on_au(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    au_sink *s = ctx;
    s->au_count++;
    if ((unsigned)s->au_count <= s->ignore_before) {
        return;
    }
    if (len > s->cap) {
        uint8_t *p = realloc(s->data, len);
        if (!p) {
            failures++;
            return;
        }
        s->data = p;
        s->cap = len;
    }
    memcpy(s->data, data, len);
    s->len = len;
    s->keyframe = keyframe;
    s->got = 1;
}

static void sink_reset_capture(au_sink *sink)
{
    sink->got = 0;
    sink->len = 0;
    sink->keyframe = 0;
    sink->au_count = 0;
}

static void sink_free(au_sink *sink)
{
    free(sink->data);
    sink->data = NULL;
    sink->len = 0;
    sink->cap = 0;
    sink->got = 0;
}

static int nal_has(const uint8_t *au, size_t au_len, const uint8_t *nal, size_t nal_len)
{
    for (size_t i = 0; i + OIPC_ANNEXB_LEN + nal_len <= au_len; i++) {
        if (memcmp(au + i, annexb, 4) == 0 && memcmp(au + i + 4, nal, nal_len) == 0) {
            return 1;
        }
    }
    return 0;
}

static void test_h264_single_idr(void)
{
    static const uint8_t idr[] = {0x65, 0x88, 0x84, 0x00, 0x10};
    uint8_t rtp[64];
    size_t n = make_rtp(rtp, 0, 9000, 1, idr, sizeof idr);

    au_sink sink = {0};
    struct oipc_rtp_cfg cfg = {
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    };
    struct oipc_rtp *r = oipc_rtp_create(&cfg);
    expect(r != NULL, "create");
    expect(oipc_rtp_input(r, rtp, n) == 0, "input");
    expect(sink.got, "idr au");
    expect(sink.keyframe, "idr key");
    expect(sink.len == 4u + sizeof idr, "idr len");
    expect(memcmp(sink.data, annexb, 4) == 0, "idr annexb");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_ps_before_idr(void)
{
    static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x1f};
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t idr[] = {0x65, 0x88, 0x01, 0x02};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n;

    n = make_rtp(rtp, 0, 100, 1, sps, sizeof sps);
    expect(oipc_rtp_input(r, rtp, n) == 0, "sps");
    expect(!sink.got, "sps no au");

    sink.got = 0;
    n = make_rtp(rtp, 1, 200, 1, pps, sizeof pps);
    expect(oipc_rtp_input(r, rtp, n) == 0, "pps");
    expect(!sink.got, "pps no au");

    sink.got = 0;
    n = make_rtp(rtp, 2, 300, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "idr");
    expect(sink.got, "idr au");
    expect(sink.keyframe, "idr key");
    expect(nal_has(sink.data, sink.len, sps, sizeof sps), "idr has sps");
    expect(nal_has(sink.data, sink.len, pps, sizeof pps), "idr has pps");
    expect(nal_has(sink.data, sink.len, idr, sizeof idr), "idr has slice");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_stap_a(void)
{
    static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x1f};
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t idr[] = {0x65, 0x88, 0xaa, 0xbb};
    uint8_t stap[64];
    size_t off = 1;
    stap[0] = 0x78;
    stap[off++] = 0;
    stap[off++] = (uint8_t)sizeof sps;
    memcpy(stap + off, sps, sizeof sps);
    off += sizeof sps;
    stap[off++] = 0;
    stap[off++] = (uint8_t)sizeof pps;
    memcpy(stap + off, pps, sizeof pps);
    off += sizeof pps;
    stap[off++] = 0;
    stap[off++] = (uint8_t)sizeof idr;
    memcpy(stap + off, idr, sizeof idr);
    off += sizeof idr;

    uint8_t rtp[128];
    size_t n = make_rtp(rtp, 0, 1, 1, stap, off);
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    expect(oipc_rtp_input(r, rtp, n) == 0, "stap");
    expect(sink.got && sink.keyframe, "stap idr");
    expect(nal_has(sink.data, sink.len, idr, sizeof idr), "stap idr nal");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_fu_a(void)
{
    static const uint8_t idr[] = {0x65, 0x90, 0x20, 0x30, 0x40, 0x50};
    uint8_t fu1[32];
    uint8_t fu2[32];
    fu1[0] = 0x7c;
    fu1[1] = 0x85;
    fu1[2] = idr[1];
    fu1[3] = idr[2];
    fu2[0] = 0x7c;
    fu2[1] = 0x45;
    fu2[2] = idr[3];
    fu2[3] = idr[4];
    fu2[4] = idr[5];

    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n = make_rtp(rtp, 0, 42, 0, fu1, 4);
    expect(oipc_rtp_input(r, rtp, n) == 0, "fu start");
    expect(!sink.got, "fu wait");
    n = make_rtp(rtp, 1, 42, 1, fu2, 5);
    expect(oipc_rtp_input(r, rtp, n) == 0, "fu end");
    expect(sink.got && sink.keyframe, "fu idr");
    expect(nal_has(sink.data, sink.len, idr, sizeof idr), "fu payload");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_loss_waits_for_key(void)
{
    static const uint8_t idr[] = {0x65, 0x81, 0x02};
    static const uint8_t p1[] = {0x41, 0x9a, 0x10};
    static const uint8_t p2[] = {0x41, 0x9a, 0x20};
    static const uint8_t p3[] = {0x41, 0x9a, 0x30};
    static const uint8_t idr2[] = {0x65, 0xaa, 0xbb};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 1,
    });

    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "k0");
    expect(sink.got, "first key");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1, 2, 0, p1, sizeof p1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p part1");
    /* skip seq 2 (lost) */
    n = make_rtp(rtp, 3, 2, 1, p2, sizeof p2);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p part2 gap");
    n = make_rtp(rtp, 4, 3, 1, p3, sizeof p3);
    expect(oipc_rtp_input(r, rtp, n) == 0, "next p");
    expect(!sink.got, "drop non-key after damage");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 5, 4, 1, idr2, sizeof idr2);
    expect(oipc_rtp_input(r, rtp, n) == 0, "k1");
    expect(sink.got && sink.keyframe, "resync key");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_reorder(void)
{
    static const uint8_t idr[] = {0x65, 0xde, 0xad};
    static const uint8_t chunk_a[] = {0x41, 0x00, 0xaa};
    static const uint8_t chunk_mid[] = {0x41, 0x00, 0xcc};
    static const uint8_t chunk_b[] = {0x41, 0x00, 0xbb};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 16,
    });

    size_t n = make_rtp(rtp, 0, 10, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "key");
    expect(sink.got, "key au");
    expect(sink.au_count == 1, "key au count");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1, 20, 0, chunk_a, sizeof chunk_a);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p0");
    n = make_rtp(rtp, 3, 20, 1, chunk_b, sizeof chunk_b);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p2 early");
    expect(!sink.got, "p2 waits for p1");
    n = make_rtp(rtp, 2, 20, 0, chunk_mid, sizeof chunk_mid);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p1 late");
    expect(sink.got && !sink.keyframe, "p frame ok");
    expect(sink.au_count == 1, "p frame single au");
    expect(nal_has(sink.data, sink.len, chunk_a, sizeof chunk_a), "p has a");
    expect(nal_has(sink.data, sink.len, chunk_mid, sizeof chunk_mid), "p has mid");
    expect(nal_has(sink.data, sink.len, chunk_b, sizeof chunk_b), "p has b");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_malformed(void)
{
    static const uint8_t idr[] = {0x65, 0x81, 0x02};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "good");
    expect(sink.got, "good au");

    sink_reset_capture(&sink);
    expect(oipc_rtp_input(r, rtp, 3) == -1, "short rtp");
    expect(oipc_rtp_input(r, rtp, 0) == -1, "zero len");
    expect(oipc_rtp_input(r, NULL, 10) == -1, "null");
    rtp[0] = 0x00;
    expect(oipc_rtp_input(r, rtp, n) == -1, "bad version");

    uint8_t bad_stap[] = {0x78, 0x00, 0xff};
    n = make_rtp(rtp, 1, 2, 1, bad_stap, sizeof bad_stap);
    expect(oipc_rtp_input(r, rtp, n) == 0, "bad stap accepted rtp");
    expect(!sink.got, "bad stap no au");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 2, 3, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "recover idr");
    expect(sink.got, "recover after bad");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h265_ap(void)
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
    size_t n = make_rtp(rtp, 0, 7, 1, ap, off);
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    expect(oipc_rtp_input(r, rtp, n) == 0, "h265 ap");
    expect(sink.got && sink.keyframe, "h265 key");
    expect(nal_has(sink.data, sink.len, vps, sizeof vps), "h265 vps");
    expect(nal_has(sink.data, sink.len, idr, sizeof idr), "h265 idr");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h265_fu(void)
{
    static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x10, 0x20, 0x30};
    uint8_t fu1[32];
    uint8_t fu2[32];
    fu1[0] = 0x62;
    fu1[1] = 0x01;
    fu1[2] = 0x93;
    fu1[3] = idr[2];
    fu1[4] = idr[3];
    fu2[0] = 0x62;
    fu2[1] = 0x01;
    fu2[2] = 0x53;
    fu2[3] = idr[4];
    fu2[4] = idr[5];

    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n = make_rtp(rtp, 0, 1, 0, fu1, 5);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 fu a");
    n = make_rtp(rtp, 1, 1, 1, fu2, 5);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 fu b");
    expect(sink.got && sink.keyframe, "265 fu key");
    expect(nal_has(sink.data, sink.len, idr, sizeof idr), "265 fu nal");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h265_loss_waits_for_key(void)
{
    static const uint8_t idr[] = {0x26, 0x01, 0x80, 0x10};
    static const uint8_t nonkey[] = {0x02, 0x01, 0x55, 0x66};
    uint8_t rtp[128];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });

    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "h265 key");
    expect(sink.got && sink.keyframe, "h265 key out");

    sink_reset_capture(&sink);
    /* Malformed AP damages sync state. */
    static const uint8_t bad_ap[] = {0x60, 0x01, 0x00, 0xff};
    n = make_rtp(rtp, 1, 2, 1, bad_ap, sizeof bad_ap);
    expect(oipc_rtp_input(r, rtp, n) == 0, "h265 bad ap");
    expect(!sink.got, "h265 damaged dropped");

    n = make_rtp(rtp, 2, 3, 1, nonkey, sizeof nonkey);
    expect(oipc_rtp_input(r, rtp, n) == 0, "h265 nonkey after loss");
    expect(!sink.got, "h265 wait key");

    n = make_rtp(rtp, 3, 4, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "h265 key resync");
    expect(sink.got && sink.keyframe, "h265 key recovers");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_large_fu(void)
{
    const size_t body_len = 5000u;
    uint8_t *body = malloc(body_len);
    uint8_t *nal = malloc(body_len + 1u);
    uint8_t *exp = malloc(body_len + 5u);
    uint8_t *rtp = malloc(12u + 2u + 2000u);
    expect(body && nal && exp && rtp, "alloc h264 large fu");
    if (!body || !nal || !exp || !rtp) {
        free(body);
        free(nal);
        free(exp);
        free(rtp);
        return;
    }
    for (size_t i = 0; i < body_len; i++) {
        body[i] = (uint8_t)(i & 0xffu);
    }
    body[0] = 0x80;
    nal[0] = 0x65;
    memcpy(nal + 1, body, body_len);
    memcpy(exp, annexb, 4);
    memcpy(exp + 4, nal, body_len + 1u);

    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });

    size_t chunks[3] = {1700u, 1700u, 1600u};
    size_t offset = 0;
    for (size_t i = 0; i < 3u; i++) {
        uint8_t pay[2002];
        pay[0] = 0x7c;
        pay[1] = 0x05;
        if (i == 0u) {
            pay[1] |= 0x80;
        }
        if (i == 2u) {
            pay[1] |= 0x40;
        }
        memcpy(pay + 2, body + offset, chunks[i]);
        size_t n = make_rtp(rtp, (uint16_t)i, 99, i == 2u, pay, chunks[i] + 2u);
        expect(oipc_rtp_input(r, rtp, n) == 0, "h264 large fu input");
        offset += chunks[i];
    }

    expect(sink.got && sink.keyframe, "h264 large fu got");
    expect(sink.len == body_len + 5u, "h264 large fu len");
    expect(memcmp(sink.data, exp, body_len + 5u) == 0, "h264 large fu bytes");
    oipc_rtp_destroy(r);
    sink_free(&sink);
    free(body);
    free(nal);
    free(exp);
    free(rtp);
}

static void test_h265_large_fu(void)
{
    const size_t body_len = 5000u;
    uint8_t *body = malloc(body_len);
    uint8_t *nal = malloc(body_len + 2u);
    uint8_t *exp = malloc(body_len + 6u);
    uint8_t *rtp = malloc(12u + 3u + 2000u);
    expect(body && nal && exp && rtp, "alloc h265 large fu");
    if (!body || !nal || !exp || !rtp) {
        free(body);
        free(nal);
        free(exp);
        free(rtp);
        return;
    }
    for (size_t i = 0; i < body_len; i++) {
        body[i] = (uint8_t)((i * 3u) & 0xffu);
    }
    body[0] = 0x80;
    nal[0] = 0x26;
    nal[1] = 0x01;
    memcpy(nal + 2, body, body_len);
    memcpy(exp, annexb, 4);
    memcpy(exp + 4, nal, body_len + 2u);

    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });

    size_t chunks[3] = {1700u, 1700u, 1600u};
    size_t offset = 0;
    for (size_t i = 0; i < 3u; i++) {
        uint8_t pay[2003];
        pay[0] = 0x62;
        pay[1] = 0x01;
        pay[2] = 0x13;
        if (i == 0u) {
            pay[2] |= 0x80;
        }
        if (i == 2u) {
            pay[2] |= 0x40;
        }
        memcpy(pay + 3, body + offset, chunks[i]);
        size_t n = make_rtp(rtp, (uint16_t)i, 88, i == 2u, pay, chunks[i] + 3u);
        expect(oipc_rtp_input(r, rtp, n) == 0, "h265 large fu input");
        offset += chunks[i];
    }

    expect(sink.got && sink.keyframe, "h265 large fu got");
    expect(sink.len == body_len + 6u, "h265 large fu len");
    expect(memcmp(sink.data, exp, body_len + 6u) == 0, "h265 large fu bytes");
    oipc_rtp_destroy(r);
    sink_free(&sink);
    free(body);
    free(nal);
    free(exp);
    free(rtp);
}

static void test_flush_completes_frame(void)
{
    static const uint8_t idr[] = {0x65, 0xaa, 0xbb};
    static const uint8_t p[] = {0x41, 0x77, 0x88};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "flush key");
    expect(sink.got, "flush key out");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1, 2, 0, p, sizeof p);
    expect(oipc_rtp_input(r, rtp, n) == 0, "flush p");
    oipc_rtp_flush(r);
    expect(sink.got && !sink.keyframe, "flush emits frame");
    expect(nal_has(sink.data, sink.len, p, sizeof p), "flush p bytes");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_padding_ignored(void)
{
    static const uint8_t idr[] = {0x65, 0x91, 0x22};
    uint8_t rtp[128];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n = make_rtp_padded(rtp, 0, 1, 1, idr, sizeof idr, 4);
    expect(oipc_rtp_input(r, rtp, n) == 0, "padding input");
    expect(sink.got && sink.keyframe, "padding output");
    expect(sink.len == 4u + sizeof idr, "padding stripped");
    expect(nal_has(sink.data, sink.len, idr, sizeof idr), "padding payload");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_reorder_across_timestamps(void)
{
    static const uint8_t idr[] = {0x65, 0x90, 0x90};
    static const uint8_t a1[] = {0x41, 0x01, 0x01};
    static const uint8_t a2[] = {0x41, 0x01, 0x02};
    static const uint8_t b1[] = {0x41, 0x02, 0x01};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 8,
    });

    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "x-ts key");
    expect(sink.au_count == 1, "x-ts key count");

    n = make_rtp(rtp, 2, 2, 1, a2, sizeof a2);
    expect(oipc_rtp_input(r, rtp, n) == 0, "x-ts a2");
    n = make_rtp(rtp, 3, 3, 1, b1, sizeof b1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "x-ts b1");
    expect(sink.au_count == 1, "x-ts hold reorder");
    n = make_rtp(rtp, 1, 2, 0, a1, sizeof a1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "x-ts a1 late");
    expect(sink.au_count == 3, "x-ts release both frames");
    expect(nal_has(sink.data, sink.len, b1, sizeof b1), "x-ts latest frame");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_sender_restart(void)
{
    static const uint8_t idr[] = {0x65, 0xb3, 0x44};
    static const uint8_t p[] = {0x41, 0x55, 0x66};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 8,
    });

    size_t n = make_rtp(rtp, 1000, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "restart key0");
    expect(sink.got, "restart key0 out");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 100, 2, 1, p, sizeof p);
    expect(oipc_rtp_input(r, rtp, n) == 0, "restart nonkey");
    expect(!sink.got, "restart waits key");
    n = make_rtp(rtp, 101, 3, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "restart key1");
    expect(sink.got && sink.keyframe, "restart recovered");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_stale_packet_ignored(void)
{
    static const uint8_t idr[] = {0x65, 0xb3, 0x44};
    static const uint8_t p1[] = {0x41, 0x10, 0x01};
    static const uint8_t p2[] = {0x41, 0x10, 0x02};
    static const uint8_t stale_key[] = {0x65, 0xfe, 0xed};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 8,
    });

    size_t n = make_rtp(rtp, 1000, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "stale key0");
    expect(sink.got && sink.keyframe, "stale key0 out");

    n = make_rtp(rtp, 1001, 2, 1, p1, sizeof p1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "stale p1");
    expect(sink.au_count == 2, "stale p1 count");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 900, 3, 1, stale_key, sizeof stale_key);
    expect(oipc_rtp_input(r, rtp, n) == 0, "stale old packet");
    expect(sink.au_count == 0, "stale old ignored");

    n = make_rtp(rtp, 1002, 3, 1, p2, sizeof p2);
    expect(oipc_rtp_input(r, rtp, n) == 0, "stale p2");
    expect(sink.got && !sink.keyframe, "stale stream continues");
    expect(sink.au_count == 1, "stale no phantom keyframe");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_ps_bytes_with_startcode_pattern(void)
{
    /* SPS body contains bytes that look like an Annex-B start code prefix. */
    static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x00, 0x00, 0x00, 0x01, 0x55};
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t idr[] = {0x65, 0x81, 0x02};
    uint8_t rtp[96];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n;

    n = make_rtp(rtp, 0, 1, 1, sps, sizeof sps);
    expect(oipc_rtp_input(r, rtp, n) == 0, "ps sc sps");
    n = make_rtp(rtp, 1, 2, 1, pps, sizeof pps);
    expect(oipc_rtp_input(r, rtp, n) == 0, "ps sc pps");
    n = make_rtp(rtp, 2, 3, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "ps sc idr");
    expect(sink.got && sink.keyframe, "ps sc key out");
    expect(nal_has(sink.data, sink.len, sps, sizeof sps), "ps sc full sps");
    expect(nal_has(sink.data, sink.len, pps, sizeof pps), "ps sc pps");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_flush_with_reorder_buffer(void)
{
    static const uint8_t idr[] = {0x65, 0x81, 0x02};
    static const uint8_t p1[] = {0x41, 0xaa, 0x01};
    static const uint8_t p3[] = {0x41, 0xaa, 0x03};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 8,
    });
    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "fr key");
    expect(sink.au_count == 1, "fr key count");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1, 2, 0, p1, sizeof p1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "fr p1");
    n = make_rtp(rtp, 3, 2, 1, p3, sizeof p3);
    expect(oipc_rtp_input(r, rtp, n) == 0, "fr p3 early");
    oipc_rtp_flush(r);
    expect(sink.au_count == 0, "fr damaged flush drops au");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 4, 3, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "fr idr2");
    expect(sink.got && sink.keyframe, "fr recovers");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_restart_with_open_frame(void)
{
    static const uint8_t idr[] = {0x65, 0xc4, 0x55};
    static const uint8_t p[] = {0x41, 0x66, 0x77};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 8,
    });

    size_t n = make_rtp(rtp, 1000, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "of key0");
    expect(sink.got, "of key0 out");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1001, 2, 0, p, sizeof p);
    expect(oipc_rtp_input(r, rtp, n) == 0, "of partial");
    expect(!sink.got, "of partial no au");
    n = make_rtp(rtp, 5, 3, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "of restart key probe");
    expect(!sink.got, "of restart needs confirm");
    n = make_rtp(rtp, 6, 4, 0, p, sizeof p);
    expect(oipc_rtp_input(r, rtp, n) == 0, "of restart confirm");
    expect(sink.got && sink.keyframe, "of restart out");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_ts_gap_marks_next_picture(void)
{
    static const uint8_t idr[] = {0x26, 0x01, 0x80, 0x22};
    static const uint8_t a_end[] = {0x02, 0x01, 0xaa};
    static const uint8_t b_body[] = {0x26, 0x01, 0x33, 0x44};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 1,
    });

    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "tg key");
    expect(sink.au_count == 1, "tg key count");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1, 2, 0, a_end, sizeof a_end);
    expect(oipc_rtp_input(r, rtp, n) == 0, "tg a part");
    /* seq 2 lost (would carry end of A / start of B) */
    n = make_rtp(rtp, 3, 3, 1, b_body, sizeof b_body);
    expect(oipc_rtp_input(r, rtp, n) == 0, "tg b pkt");
    expect(sink.au_count == 0, "tg no good au after gap");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 4, 4, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "tg key2");
    expect(sink.got && sink.keyframe, "tg key2 out");
    expect(sink.au_count == 1, "tg no extra pre-key au");
    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h264_join_mid_idr_slice(void)
{
    static const uint8_t idr_s0[] = {0x65, 0x88, 0x01, 0x02};
    static const uint8_t idr_s1[] = {0x65, 0x08, 0x03, 0x04};
    uint8_t rtp[64];
    uint8_t exp_au[32];
    size_t exp_len = 0;
    memcpy(exp_au + exp_len, annexb, 4);
    exp_len += 4;
    memcpy(exp_au + exp_len, idr_s0, sizeof idr_s0);
    exp_len += sizeof idr_s0;
    memcpy(exp_au + exp_len, annexb, 4);
    exp_len += 4;
    memcpy(exp_au + exp_len, idr_s1, sizeof idr_s1);
    exp_len += sizeof idr_s1;

    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n;

    n = make_rtp(rtp, 0, 1, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr join");
    expect(!sink.got, "mid idr join drop");
    expect(sink.au_count == 0, "mid idr join count");

    n = make_rtp(rtp, 1, 2, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr s0");
    n = make_rtp(rtp, 2, 2, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr s1");
    expect(sink.got && sink.keyframe, "mid idr full key");
    expect(sink.len == exp_len, "mid idr full len");
    expect(memcmp(sink.data, exp_au, exp_len) == 0, "mid idr full bytes");

    sink_reset_capture(&sink);
    static const uint8_t p[] = {0x41, 0x9a, 0x11};
    n = make_rtp(rtp, 3, 3, 1, p, sizeof p);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr p after");
    expect(sink.got && !sink.keyframe, "mid idr p passes");

    sink_reset_capture(&sink);
    oipc_rtp_reset(r);
    n = make_rtp(rtp, 10, 10, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr after reset");
    expect(!sink.got, "mid idr reset drop");

    n = make_rtp(rtp, 11, 11, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr reset s0");
    n = make_rtp(rtp, 12, 11, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr reset s1");
    expect(sink.got && sink.keyframe, "mid idr reset key");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1000, 20, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr gap skip");
    expect(!sink.got, "mid idr gap no au");
    n = make_rtp(rtp, 1001, 21, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr anchor s0");
    n = make_rtp(rtp, 1002, 21, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr anchor s1");
    expect(sink.got && sink.keyframe, "mid idr anchor key");
    expect(memcmp(sink.data, exp_au, exp_len) == 0, "mid idr anchor bytes");

    sink_reset_capture(&sink);
    static const uint8_t p_confirm[] = {0x41, 0x9a, 0x11};
    n = make_rtp(rtp, 100, 30, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr restart probe");
    expect(!sink.got, "mid idr restart probe drop");
    n = make_rtp(rtp, 101, 31, 1, p_confirm, sizeof p_confirm);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr restart confirm p");
    expect(sink.au_count == 0, "mid idr restart no bad au");
    n = make_rtp(rtp, 102, 32, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr restart s0");
    n = make_rtp(rtp, 103, 32, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "mid idr restart s1");
    expect(sink.got && sink.keyframe, "mid idr restart key");
    expect(sink.au_count == 1, "mid idr restart one au");
    expect(memcmp(sink.data, exp_au, exp_len) == 0, "mid idr restart bytes");

    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_h265_join_mid_idr_slice(void)
{
    static const uint8_t idr_s0[] = {0x26, 0x01, 0x80, 0x10};
    static const uint8_t idr_s1[] = {0x26, 0x01, 0x10, 0x20};
    uint8_t rtp[64];
    uint8_t exp_au[32];
    size_t exp_len = 0;
    memcpy(exp_au + exp_len, annexb, 4);
    exp_len += 4;
    memcpy(exp_au + exp_len, idr_s0, sizeof idr_s0);
    exp_len += sizeof idr_s0;
    memcpy(exp_au + exp_len, annexb, 4);
    exp_len += 4;
    memcpy(exp_au + exp_len, idr_s1, sizeof idr_s1);
    exp_len += sizeof idr_s1;

    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .on_ctx = &sink,
        .reorder_depth = 8,
    });
    size_t n;

    n = make_rtp(rtp, 0, 1, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid idr join");
    expect(!sink.got, "265 mid idr join drop");

    n = make_rtp(rtp, 1, 2, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid idr s0");
    n = make_rtp(rtp, 2, 2, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid idr s1");
    expect(sink.got && sink.keyframe, "265 mid idr full");
    expect(memcmp(sink.data, exp_au, exp_len) == 0, "265 mid idr full bytes");

    sink_reset_capture(&sink);
    oipc_rtp_reset(r);
    n = make_rtp(rtp, 5, 10, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid reset join");
    expect(!sink.got, "265 mid reset drop");
    n = make_rtp(rtp, 6, 11, 1, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid reset s0");
    expect(sink.got && sink.keyframe, "265 mid reset key");

    sink_reset_capture(&sink);
    n = make_rtp(rtp, 1000, 20, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid gap skip");
    expect(!sink.got, "265 mid gap no au");
    n = make_rtp(rtp, 1001, 21, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid anchor s0");
    n = make_rtp(rtp, 1002, 21, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid anchor s1");
    expect(sink.got && sink.keyframe, "265 mid anchor key");
    expect(memcmp(sink.data, exp_au, exp_len) == 0, "265 mid anchor bytes");

    sink_reset_capture(&sink);
    static const uint8_t p265[] = {0x02, 0x01, 0x30};
    n = make_rtp(rtp, 100, 30, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid restart probe");
    expect(!sink.got, "265 mid restart probe drop");
    n = make_rtp(rtp, 101, 31, 1, p265, sizeof p265);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid restart confirm p");
    expect(sink.au_count == 0, "265 mid restart no bad au");
    n = make_rtp(rtp, 102, 32, 0, idr_s0, sizeof idr_s0);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid restart s0");
    n = make_rtp(rtp, 103, 32, 1, idr_s1, sizeof idr_s1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "265 mid restart s1");
    expect(sink.got && sink.keyframe, "265 mid restart key");
    expect(sink.au_count == 1, "265 mid restart one au");
    expect(memcmp(sink.data, exp_au, exp_len) == 0, "265 mid restart bytes");

    oipc_rtp_destroy(r);
    sink_free(&sink);
}

static void test_large_single_packet(void)
{
    const size_t nal_len = 3000u;
    uint8_t *nal = malloc(nal_len);
    uint8_t *rtp = malloc(12u + nal_len);
    expect(nal && rtp, "alloc large single");
    if (!nal || !rtp) {
        free(nal);
        free(rtp);
        return;
    }
    nal[0] = 0x65;
    nal[1] = 0x80;
    for (size_t i = 2; i < nal_len; i++) {
        nal[i] = (uint8_t)(i & 0xffu);
    }
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });
    size_t n = make_rtp(rtp, 0, 1, 1, nal, nal_len);
    expect(oipc_rtp_input(r, rtp, n) == 0, "large single input");
    expect(sink.got && sink.keyframe, "large single output");
    expect(sink.len == 4u + nal_len, "large single len");
    oipc_rtp_destroy(r);
    sink_free(&sink);
    free(nal);
    free(rtp);
}

static int read_u32(FILE *f, uint32_t *v)
{
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) {
        return -1;
    }
    *v = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    return 0;
}

static int run_vectors(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return -1;
    }
    char magic[4];
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "ORTP", 4) != 0) {
        fclose(f);
        return -1;
    }
    uint32_t version, cases;
    if (read_u32(f, &version) != 0 || read_u32(f, &cases) != 0 || version != 1u) {
        fclose(f);
        return -1;
    }
    for (uint32_t c = 0; c < cases; c++) {
        uint8_t codec;
        if (fread(&codec, 1, 1, f) != 1) {
            fclose(f);
            return -1;
        }
        uint8_t pad[3];
        if (fread(pad, 1, 3, f) != 3) {
            fclose(f);
            return -1;
        }
        uint32_t n_in;
        if (read_u32(f, &n_in) != 0) {
            fclose(f);
            return -1;
        }
        uint8_t **pkt_bufs = NULL;
        uint16_t *pkt_lens = NULL;
        if (n_in) {
            pkt_bufs = calloc(n_in, sizeof *pkt_bufs);
            pkt_lens = calloc(n_in, sizeof *pkt_lens);
            if (!pkt_bufs || !pkt_lens) {
                free(pkt_bufs);
                free(pkt_lens);
                fclose(f);
                return -1;
            }
        }
        for (uint32_t i = 0; i < n_in; i++) {
            uint8_t lh[2];
            if (fread(lh, 1, 2, f) != 2) {
                for (uint32_t j = 0; j < i; j++) {
                    free(pkt_bufs[j]);
                }
                free(pkt_bufs);
                free(pkt_lens);
                fclose(f);
                return -1;
            }
            uint16_t plen = (uint16_t)(((uint16_t)lh[0] << 8) | lh[1]);
            uint8_t *pkt = malloc(plen);
            if (!pkt || fread(pkt, 1, plen, f) != plen) {
                free(pkt);
                for (uint32_t j = 0; j < i; j++) {
                    free(pkt_bufs[j]);
                }
                free(pkt_bufs);
                free(pkt_lens);
                fclose(f);
                return -1;
            }
            pkt_bufs[i] = pkt;
            pkt_lens[i] = plen;
        }
        uint32_t ignore_aus;
        uint32_t expect_au_count;
        if (read_u32(f, &ignore_aus) != 0) {
            for (uint32_t i = 0; i < n_in; i++) {
                free(pkt_bufs[i]);
            }
            free(pkt_bufs);
            free(pkt_lens);
            fclose(f);
            return -1;
        }
        if (read_u32(f, &expect_au_count) != 0) {
            for (uint32_t i = 0; i < n_in; i++) {
                free(pkt_bufs[i]);
            }
            free(pkt_bufs);
            free(pkt_lens);
            fclose(f);
            return -1;
        }
        au_sink sink = {0};
        sink.ignore_before = ignore_aus;
        struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
            .codec = codec ? OIPC_RTP_H265 : OIPC_RTP_H264,
            .on_access_unit = on_au,
            .on_ctx = &sink,
            .reorder_depth = 64,
        });
        if (!r) {
            for (uint32_t i = 0; i < n_in; i++) {
                free(pkt_bufs[i]);
            }
            free(pkt_bufs);
            free(pkt_lens);
            fclose(f);
            return -1;
        }
        for (uint32_t i = 0; i < n_in; i++) {
            oipc_rtp_input(r, pkt_bufs[i], pkt_lens[i]);
        }
        oipc_rtp_flush(r);
        for (uint32_t i = 0; i < n_in; i++) {
            free(pkt_bufs[i]);
        }
        free(pkt_bufs);
        free(pkt_lens);
        uint8_t expect_out;
        if (fread(&expect_out, 1, 1, f) != 1) {
            oipc_rtp_destroy(r);
            fclose(f);
            return -1;
        }
        if (expect_au_count) {
            char tag_count[64];
            snprintf(tag_count, sizeof tag_count, "vector case %u au count", (unsigned)c);
            expect(sink.au_count == (int)expect_au_count, tag_count);
        }
        if (expect_out) {
            uint8_t key;
            uint8_t pad2[3];
            if (fread(&key, 1, 1, f) != 1 || fread(pad2, 1, 3, f) != 3) {
                oipc_rtp_destroy(r);
                fclose(f);
                return -1;
            }
            uint32_t au_len;
            if (read_u32(f, &au_len) != 0) {
                oipc_rtp_destroy(r);
                fclose(f);
                return -1;
            }
            uint8_t *exp = malloc(au_len);
            if (!exp || fread(exp, 1, au_len, f) != au_len) {
                free(exp);
                oipc_rtp_destroy(r);
                fclose(f);
                return -1;
            }
            char tag[64];
            snprintf(tag, sizeof tag, "vector case %u au", (unsigned)c);
            expect(sink.got, tag);
            expect(sink.keyframe == (int)key, "vector keyflag");
            expect(sink.len == au_len, "vector au len");
            if (sink.got && sink.len == au_len) {
                expect(memcmp(sink.data, exp, au_len) == 0, "vector au bytes");
            }
            free(exp);
        } else {
            expect(!sink.got, "vector no au");
        }
        oipc_rtp_destroy(r);
        sink_free(&sink);
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    test_h264_single_idr();
    test_h264_ps_before_idr();
    test_h264_stap_a();
    test_h264_fu_a();
    test_h264_loss_waits_for_key();
    test_h264_reorder();
    test_malformed();
    test_h265_ap();
    test_h265_fu();
    test_h265_loss_waits_for_key();
    test_h264_large_fu();
    test_h265_large_fu();
    test_flush_completes_frame();
    test_padding_ignored();
    test_reorder_across_timestamps();
    test_sender_restart();
    test_stale_packet_ignored();
    test_ps_bytes_with_startcode_pattern();
    test_flush_with_reorder_buffer();
    test_restart_with_open_frame();
    test_ts_gap_marks_next_picture();
    test_h264_join_mid_idr_slice();
    test_h265_join_mid_idr_slice();
    test_large_single_packet();

    if (argc == 3 && strcmp(argv[1], "--vectors") == 0) {
        expect(run_vectors(argv[2]) == 0, "vector file read");
    }

    if (failures) {
        fprintf(stderr, "%d test failures\n", failures);
        return 1;
    }
    fputs("oipc_rtp_test ok\n", stdout);
    return 0;
}