/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_rtp.h"

#include <stdio.h>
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

typedef struct {
    const uint8_t *data;
    size_t len;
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
    if (s->got) {
        fprintf(stderr, "unexpected extra AU\n");
        failures++;
        return;
    }
    s->data = data;
    s->len = len;
    s->keyframe = keyframe;
    s->got = 1;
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
}

static void test_h264_fu_a(void)
{
    static const uint8_t idr[] = {0x65, 0x10, 0x20, 0x30, 0x40, 0x50};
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
}

static void test_h264_loss_then_key(void)
{
    static const uint8_t idr[] = {0x65, 0x01, 0x02};
    static const uint8_t p1[] = {0x41, 0x9a, 0x10};
    static const uint8_t p2[] = {0x41, 0x9a, 0x20};
    static const uint8_t idr2[] = {0x65, 0xaa, 0xbb};
    uint8_t rtp[64];
    au_sink sink = {0};
    struct oipc_rtp *r = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .on_ctx = &sink,
    });

    size_t n = make_rtp(rtp, 0, 1, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "k0");
    expect(sink.got, "first key");

    sink.got = 0;
    n = make_rtp(rtp, 1, 2, 0, p1, sizeof p1);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p part1");
    /* skip seq 2 (lost) */
    n = make_rtp(rtp, 3, 2, 1, p2, sizeof p2);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p part2 gap");
    expect(!sink.got, "damaged p dropped");

    sink.got = 0;
    n = make_rtp(rtp, 4, 3, 1, idr2, sizeof idr2);
    expect(oipc_rtp_input(r, rtp, n) == 0, "k1");
    expect(sink.got && sink.keyframe, "resync key");
    oipc_rtp_destroy(r);
}

static void test_h264_reorder(void)
{
    static const uint8_t idr[] = {0x65, 0xde, 0xad};
    static const uint8_t chunk_a[] = {0x41, 0x00, 0xaa};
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

    sink.got = 0;
    n = make_rtp(rtp, 1, 20, 0, chunk_a, sizeof chunk_a);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p0");
    n = make_rtp(rtp, 3, 20, 1, chunk_b, sizeof chunk_b);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p2 early");
    n = make_rtp(rtp, 2, 20, 0, chunk_a, sizeof chunk_a);
    expect(oipc_rtp_input(r, rtp, n) == 0, "p1 late");
    expect(sink.got && !sink.keyframe, "p frame ok");
    oipc_rtp_destroy(r);
}

static void test_malformed(void)
{
    static const uint8_t idr[] = {0x65, 0x01, 0x02};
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

    sink.got = 0;
    expect(oipc_rtp_input(r, rtp, 3) == -1, "short rtp");
    expect(oipc_rtp_input(r, NULL, 10) == -1, "null");
    rtp[0] = 0x00;
    expect(oipc_rtp_input(r, rtp, n) == -1, "bad version");

    uint8_t bad_stap[] = {0x78, 0x00, 0xff};
    n = make_rtp(rtp, 1, 2, 1, bad_stap, sizeof bad_stap);
    expect(oipc_rtp_input(r, rtp, n) == 0, "bad stap accepted rtp");
    expect(!sink.got, "bad stap no au");

    sink.got = 0;
    n = make_rtp(rtp, 2, 3, 1, idr, sizeof idr);
    expect(oipc_rtp_input(r, rtp, n) == 0, "recover idr");
    expect(sink.got, "recover after bad");
    oipc_rtp_destroy(r);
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
        if (read_u32(f, &ignore_aus) != 0) {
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
            expect(memcmp(sink.data, exp, au_len) == 0, "vector au bytes");
            free(exp);
        } else {
            expect(!sink.got, "vector no au");
        }
        oipc_rtp_destroy(r);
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
    test_h264_loss_then_key();
    test_h264_reorder();
    test_malformed();
    test_h265_ap();
    test_h265_fu();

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