/*
 * oipc_fuzz.c — deterministic ASan/UBSan fuzz of wire parsers, oipc_rx and RTP depacketiser.
 *
 * oipc_fuzz [corpus.bin] [rounds_per_seed]
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#undef NDEBUG
#include "oipc_crypto.h"
#include "oipc_fuzz.h"
#include "oipc_rtp.h"
#include "oipc_rx.h"
#include "oipc_wire.h"

#include <sodium.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROUNDS_DEFAULT 2000u
#define SEEDS 3
#define CORPUS_MAGIC 0x4f46435au /* "OFCZ" */
#define OIPC_FUZZ_MAX_PKT (OIPC_WIFI_MTU - OIPC_IEEE80211_HDR_LEN)
#define OIPC_FUZZ_RTP_MAX 4096u

static uint32_t g_rng;
static unsigned g_au_sink;

enum { RX_FEC_K = 8, RX_FEC_N = 12 };

static uint32_t rnd32(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static uint32_t rnd(uint32_t n) { return n ? rnd32() % n : 0u; }

static void fill_bytes(uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        b[i] = (uint8_t)rnd(256u);
    }
}

static uint8_t *exact_buf(size_t n)
{
    uint8_t *p = malloc(n ? n : 1u);
    assert(p);
    return p;
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void on_au(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    (void)ctx;
    (void)keyframe;
    for (size_t i = 0; i < len; i++) {
        g_au_sink ^= data[i];
    }
}

static void fuzz_wire_slop(size_t round)
{
    uint8_t buf[OIPC_WIFI_MTU + 64];
    size_t len = 1u + rnd((uint32_t)sizeof buf);
    fill_bytes(buf, len);
    const uint32_t ch = oipc_channel_id((uint32_t)rnd(0x10000u), (uint8_t)rnd(256u));

    (void)oipc_channel_id((uint32_t)rnd(0xffffffffu), (uint8_t)rnd(256u));
    (void)oipc_ieee80211_match(buf, len, ch);
    (void)oipc_ieee80211_payload(buf, len, ch, NULL, NULL);
    uint32_t parsed = 0;
    (void)oipc_ieee80211_read_channel_id(buf, len, &parsed);

    oipc_wrxfwd fwd;
    (void)oipc_wrxfwd_decode(buf, len, &fwd);
    const uint8_t *pay = NULL;
    size_t plen = 0;
    (void)oipc_fwd_datagram(buf, len, &fwd, &pay, &plen);

    oipc_wsession_hdr sh;
    (void)oipc_wsession_hdr_decode(buf, len, &sh);
    oipc_wsession_data sd;
    size_t tags = 0;
    (void)oipc_wsession_data_decode(buf, len, &sd, &tags);
    oipc_wblock_hdr bh;
    (void)oipc_wblock_hdr_decode(buf, len, &bh);
    oipc_wpacket_hdr ph;
    (void)oipc_wpacket_hdr_decode(buf, len, &ph);

    (void)round;
}

static void fuzz_wire_branches(void)
{
    const uint32_t ch = oipc_channel_id(1, 2);
    uint8_t frame[28];
    memset(frame, 0, sizeof frame);
    frame[0] = OIPC_IEEE80211_FC0_DATA;
    frame[1] = OIPC_IEEE80211_FC1_TODS;
    memset(frame + 4, 0xff, 6);
    frame[10] = OIPC_IEEE80211_MAC_PREFIX_0;
    frame[11] = OIPC_IEEE80211_MAC_PREFIX_1;
    write_be32(frame + 12, ch);
    write_be32(frame + 18, ch);

    assert(oipc_ieee80211_match(frame, 8, ch) == OIPC_WIRE_TRUNCATED);
    frame[11] = 0;
    frame[10] = OIPC_IEEE80211_MAC_PREFIX_0;
    write_be32(frame + 12, ch);
    write_be32(frame + 18, ch);
    assert(oipc_ieee80211_match(frame, sizeof frame, ch) == OIPC_WIRE_BAD_MAC);
    frame[10] = OIPC_IEEE80211_MAC_PREFIX_0;
    frame[11] = OIPC_IEEE80211_MAC_PREFIX_1;
    frame[1] = 0x02;
    assert(oipc_ieee80211_match(frame, sizeof frame, ch) == OIPC_WIRE_BAD_FRAME);
    frame[1] = OIPC_IEEE80211_FC1_TODS;
    write_be32(frame + 18, ch + 1u);
    assert(oipc_ieee80211_match(frame, sizeof frame, ch) == OIPC_WIRE_BAD_CHANNEL);
    write_be32(frame + 12, ch);
    write_be32(frame + 18, ch);
    assert(oipc_ieee80211_payload(frame, OIPC_IEEE80211_HDR_LEN, ch, NULL, NULL) ==
           OIPC_WIRE_BAD_FRAME);

    uint8_t fwd[20];
    memset(fwd, 0, sizeof fwd);
    assert(oipc_wrxfwd_decode(fwd, 4, NULL) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wsession_hdr_decode(fwd, 4, NULL) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wsession_data_decode(fwd, 8, NULL, NULL) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wblock_hdr_decode(fwd, 4, NULL) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wpacket_hdr_decode(fwd, 2, NULL) == OIPC_WIRE_TRUNCATED);
}

static void fuzz_wire_valid_frame(void)
{
    const uint32_t ch = oipc_channel_id(0xaabbu, 0xccu);
    uint8_t frame[32];
    memset(frame, 0, sizeof frame);
    frame[0] = OIPC_IEEE80211_FC0_DATA;
    frame[1] = OIPC_IEEE80211_FC1_TODS;
    memset(frame + 4, 0xff, 6);
    frame[10] = OIPC_IEEE80211_MAC_PREFIX_0;
    frame[11] = OIPC_IEEE80211_MAC_PREFIX_1;
    write_be32(frame + 12, ch);
    write_be32(frame + 18, ch);
    memcpy(frame + 24, "fuzz", 4);
    assert(oipc_ieee80211_match(frame, sizeof frame, ch) == OIPC_WIRE_OK);
    const uint8_t *payload = NULL;
    size_t plen = 0;
    assert(oipc_ieee80211_payload(frame, sizeof frame, ch, &payload, &plen) == OIPC_WIRE_OK);
}

static int write_keypair_file(const char *path, const unsigned char *sk_rx,
                              const unsigned char *pk_tx)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return -1;
    }
    if (fwrite(sk_rx, OIPC_CRYPTO_BOX_SECRETKEYBYTES, 1, fp) != 1 ||
        fwrite(pk_tx, OIPC_CRYPTO_BOX_PUBLICKEYBYTES, 1, fp) != 1) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

static size_t pack_session(uint8_t *out, const unsigned char *pk_rx, const unsigned char *sk_tx,
                           uint64_t epoch, uint32_t channel_id, const unsigned char *session_key,
                           int fec_k, int fec_n)
{
    uint8_t plain[64];
    uint8_t nonce[crypto_box_NONCEBYTES];
    memset(plain, 0, sizeof plain);
    for (size_t i = 0; i < 8u; i++) {
        plain[i] = (uint8_t)(epoch >> (56 - 8 * (int)i));
    }
    write_be32(plain + 8, channel_id);
    plain[12] = OIPC_WFB_FEC_VDM_RS;
    plain[13] = (uint8_t)fec_k;
    plain[14] = (uint8_t)fec_n;
    memcpy(plain + 15, session_key, OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES);

    out[0] = OIPC_WFB_PACKET_SESSION;
    memset(nonce, 0, sizeof nonce);
    memcpy(out + 1, nonce, sizeof nonce);

    assert(crypto_box_easy(out + 1 + crypto_box_NONCEBYTES, plain,
                           oipc_wsession_data_wire_size(), nonce, pk_rx, sk_tx) == 0);
    return 1u + crypto_box_NONCEBYTES + oipc_wsession_data_wire_size() + crypto_box_MACBYTES;
}

static size_t pack_data(uint8_t *out, const unsigned char *session_key, uint64_t block_idx,
                        uint8_t frag_idx, const uint8_t *payload, uint16_t payload_size,
                        uint8_t flags)
{
    struct __attribute__((packed)) {
        uint8_t packet_type;
        uint64_t data_nonce;
    } hdr;

    hdr.packet_type = OIPC_WFB_PACKET_DATA;
    hdr.data_nonce = (block_idx << 8) | (uint64_t)frag_idx;
    memcpy(out, &hdr, sizeof hdr);

    uint8_t plain[OIPC_FUZZ_MAX_PKT];
    assert((size_t)payload_size + oipc_wpacket_hdr_wire_size() < sizeof plain);
    plain[0] = flags;
    plain[1] = (uint8_t)(payload_size >> 8);
    plain[2] = (uint8_t)payload_size;
    memcpy(plain + oipc_wpacket_hdr_wire_size(), payload, payload_size);

    const size_t plen = oipc_wpacket_hdr_wire_size() + payload_size;
    unsigned long long ct_len = 0;
    assert(crypto_aead_chacha20poly1305_encrypt(
               out + sizeof hdr, &ct_len, plain, plen, out, sizeof hdr, NULL,
               (unsigned char *)&hdr.data_nonce, session_key) == 0);
    return sizeof hdr + (size_t)ct_len;
}

static void scenario_rx_valid(const char *keypath, uint32_t channel_id)
{
    oipc_wrxfwd fwd;
    memset(&fwd, 0, sizeof fwd);
    struct sockaddr_in sender;
    memset(&sender, 0, sizeof sender);

    unsigned char session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    randombytes_buf(session_key, sizeof session_key);

    unsigned char sk_rx[OIPC_CRYPTO_BOX_SECRETKEYBYTES];
    unsigned char pk_tx[OIPC_CRYPTO_BOX_PUBLICKEYBYTES];
    unsigned char pk_rx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_tx[crypto_box_SECRETKEYBYTES];
    crypto_box_keypair(pk_tx, sk_tx);
    crypto_box_keypair(pk_rx, sk_rx);
    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);

    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", 5600);
    assert(rx);
    oipc_rx_set_block_timeout(rx, 0);

    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    size_t slen = pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N);
    oipc_rx_process_packet(rx, pkt, slen, &fwd, &sender);

    uint8_t pay[1200];
    for (int i = 0; i < RX_FEC_K; i++) {
        memset(pay, (uint8_t)i, sizeof pay);
        size_t dlen = pack_data(pkt, session_key, 0, (uint8_t)i, pay, 64u, 0);
        oipc_rx_process_packet(rx, pkt, dlen, &fwd, &sender);
    }
    oipc_rx_flush(rx);
    oipc_rx_destroy(rx);
}

static void regression_rx_short_packet_size(const char *keypath, uint32_t channel_id)
{
    oipc_wrxfwd fwd;
    memset(&fwd, 0, sizeof fwd);
    struct sockaddr_in sender;
    memset(&sender, 0, sizeof sender);

    unsigned char session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    memset(session_key, 0xab, sizeof session_key);

    unsigned char sk_rx[OIPC_CRYPTO_BOX_SECRETKEYBYTES];
    unsigned char pk_tx[OIPC_CRYPTO_BOX_PUBLICKEYBYTES];
    unsigned char pk_rx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_tx[crypto_box_SECRETKEYBYTES];
    crypto_box_keypair(pk_tx, sk_tx);
    crypto_box_keypair(pk_rx, sk_rx);
    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);

    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", 5601);
    assert(rx);

    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    size_t slen = pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N);
    oipc_rx_process_packet(rx, pkt, slen, &fwd, &sender);

    uint8_t pay[8] = {0};
    size_t dlen = pack_data(pkt, session_key, 0, 0, pay, 4u, 0);
    /* Corrupt wpacket length field after encrypt: claims 2000 bytes, buffer is short. */
    pkt[oipc_wblock_hdr_wire_size() + 1] ^= 0x7u;
    oipc_rx_process_packet(rx, pkt, dlen, &fwd, &sender);
    oipc_rx_flush(rx);
    oipc_rx_destroy(rx);
}

static void fuzz_rx_random(const char *keypath, uint32_t channel_id, unsigned rounds)
{
    oipc_wrxfwd fwd;
    memset(&fwd, 0, sizeof fwd);
    struct sockaddr_in sender;
    memset(&sender, 0, sizeof sender);

    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", 5602);
    if (!rx) {
        return;
    }
    oipc_rx_set_block_timeout(rx, rnd(50) ? 0 : (int)(1 + rnd(200)));

    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    oipc_rx_process_packet(rx, pkt, 0, &fwd, &sender);
    oipc_rx_process_packet(rx, pkt, (size_t)OIPC_FUZZ_MAX_PKT + 64u, &fwd, &sender);
    pkt[0] = OIPC_WFB_PACKET_DATA;
    oipc_rx_process_packet(rx, pkt, 12, &fwd, &sender);
    pkt[0] = OIPC_WFB_PACKET_SESSION;
    fill_bytes(pkt + 1, 80);
    oipc_rx_process_packet(rx, pkt, 90, &fwd, &sender);
    for (unsigned r = 0; r < rounds; r++) {
        size_t n = rnd((uint32_t)sizeof pkt);
        if (n == 0u) {
            n = 1u;
        }
        fill_bytes(pkt, n);
        oipc_rx_process_packet(rx, pkt, n, &fwd, &sender);
        if ((r & 0x3fu) == 0u) {
            oipc_rx_flush(rx);
        }
    }
    oipc_rx_flush(rx);
    oipc_rx_destroy(rx);
}

static void fuzz_rtp_round(struct oipc_rtp *h264, struct oipc_rtp *h265)
{
    uint8_t buf[OIPC_FUZZ_RTP_MAX + 8];
    size_t len = rnd((uint32_t)sizeof buf);
    if (len < 1u) {
        len = 1u;
    }
    fill_bytes(buf, len);
    (void)oipc_rtp_input(h264, buf, len);
    (void)oipc_rtp_input(h265, buf, len);
}

static size_t rtp_pack(uint8_t *out, uint16_t seq, uint32_t ts, int marker, const uint8_t *pay,
                       size_t pay_len)
{
    out[0] = 0x80;
    out[1] = (uint8_t)((marker ? 0x80 : 0) | 96);
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)seq;
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)ts;
    memset(out + 8, 0x11, 4);
    if (pay_len) {
        memcpy(out + 12, pay, pay_len);
    }
    return 12u + pay_len;
}

static void scenario_rtp_h264_idr(struct oipc_rtp *rtp)
{
    const uint8_t idr[] = {0x65, 0x88, 0xaa};
    uint8_t pkt[64];
    size_t n = rtp_pack(pkt, 1, 1000, 1, idr, sizeof idr);
    assert(oipc_rtp_input(rtp, pkt, n) == 0);
    oipc_rtp_flush(rtp);
}

static void scenario_rtp_h264_stap(struct oipc_rtp *rtp)
{
    oipc_rtp_reset(rtp);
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
    uint8_t pkt[128];
    size_t n = rtp_pack(pkt, 1, 1500, 1, stap, off);
    assert(oipc_rtp_input(rtp, pkt, n) == 0);
    oipc_rtp_flush(rtp);
}

static void scenario_rtp_h264_fu(struct oipc_rtp *rtp)
{
    uint8_t pay0[] = {0x7c, 0x85, 0x88, 0xaa, 0xbb};
    uint8_t pay1[] = {0x7c, 0x05, 0xcc};
    uint8_t pkt[64];
    /* Fresh seq base so both FU fragments are processed (no reorder gap / frame_gap skip). */
    oipc_rtp_reset(rtp);
    size_t n0 = rtp_pack(pkt, 1, 2000, 0, pay0, sizeof pay0);
    size_t n1 = rtp_pack(pkt, 2, 2000, 1, pay1, sizeof pay1);
    assert(oipc_rtp_input(rtp, pkt, n0) == 0);
    assert(oipc_rtp_input(rtp, pkt, n1) == 0);
    oipc_rtp_flush(rtp);
}

static void scenario_rtp_h265_idr(struct oipc_rtp *h265)
{
    oipc_rtp_reset(h265);
    const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x00};
    uint8_t pkt[64];
    size_t n = rtp_pack(pkt, 1, 3000, 1, idr, sizeof idr);
    assert(oipc_rtp_input(h265, pkt, n) == 0);
    oipc_rtp_flush(h265);
}

static void scenario_rtp_h265_fu(struct oipc_rtp *h265)
{
    uint8_t pay0[] = {0x62, 0x01, 0x93, 0xaa, 0xbb};
    uint8_t pay1[] = {0x62, 0x01, 0x53, 0xcc};
    uint8_t pkt[64];
    oipc_rtp_reset(h265);
    size_t n0 = rtp_pack(pkt, 1, 3100, 0, pay0, sizeof pay0);
    size_t n1 = rtp_pack(pkt, 2, 3100, 1, pay1, sizeof pay1);
    assert(oipc_rtp_input(h265, pkt, n0) == 0);
    assert(oipc_rtp_input(h265, pkt, n1) == 0);
    oipc_rtp_flush(h265);
}

static void scenario_rtp_reorder(struct oipc_rtp *rtp)
{
    static const uint8_t idr[] = {0x65, 0x88, 0xaa};
    const uint8_t p[] = {0x41, 0x9a, 0x01};
    uint8_t pkt[64];
    oipc_rtp_reset(rtp);
    size_t nk = rtp_pack(pkt, 1, 4000, 1, idr, sizeof idr);
    assert(oipc_rtp_input(rtp, pkt, nk) == 0);
    size_t n1 = rtp_pack(pkt, 2, 4010, 0, p, sizeof p);
    size_t n2 = rtp_pack(pkt, 4, 4010, 1, p, sizeof p);
    size_t n0 = rtp_pack(pkt, 3, 4010, 0, p, sizeof p);
    assert(oipc_rtp_input(rtp, pkt, n1) == 0);
    assert(oipc_rtp_input(rtp, pkt, n2) == 0);
    assert(oipc_rtp_input(rtp, pkt, n0) == 0);
    oipc_rtp_flush(rtp);
}

static void run_corpus(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    uint8_t magic[4];
    if (fread(magic, 1, 4, f) != 4) {
        fclose(f);
        return;
    }
    uint32_t m = (uint32_t)magic[0] << 24 | (uint32_t)magic[1] << 16 | (uint32_t)magic[2] << 8 |
                 (uint32_t)magic[3];
    if (m != CORPUS_MAGIC) {
        fclose(f);
        return;
    }
    uint8_t hdr[8];
    if (fread(hdr, 1, 8, f) != 8) {
        fclose(f);
        return;
    }
    uint32_t n_chunks = (uint32_t)hdr[4] << 24 | (uint32_t)hdr[5] << 16 | (uint32_t)hdr[6] << 8 |
                        (uint32_t)hdr[7];
    for (uint32_t i = 0; i < n_chunks; i++) {
        uint8_t lh[4];
        if (fread(lh, 1, 4, f) != 4) {
            break;
        }
        uint32_t len =
            (uint32_t)lh[0] << 24 | (uint32_t)lh[1] << 16 | (uint32_t)lh[2] << 8 | (uint32_t)lh[3];
        if (len > 1u << 20) {
            break;
        }
        uint8_t *blob = exact_buf(len);
        if (fread(blob, 1, len, f) != len) {
            free(blob);
            break;
        }
        uint8_t kind = blob[0];
        const uint8_t *body = blob + 1;
        size_t blen = len > 0 ? len - 1u : 0u;
        if (kind == 1 && blen > 0) {
            const uint32_t ch = oipc_channel_id(0x100u, 2u);
            (void)oipc_ieee80211_match(body, blen, ch);
        } else if (kind == 2 && blen > 0) {
            oipc_wrxfwd fwd;
            (void)oipc_fwd_datagram(body, blen, &fwd, NULL, NULL);
        } else if (kind == 3) {
            struct oipc_rtp *rtp = oipc_rtp_create(&(struct oipc_rtp_cfg){
                .codec = (blob[1] & 1) ? OIPC_RTP_H265 : OIPC_RTP_H264,
                .on_access_unit = on_au,
                .reorder_depth = 32,
            });
            if (rtp && blen > 2) {
                (void)oipc_rtp_input(rtp, body + 1, blen - 1u);
                oipc_rtp_flush(rtp);
                oipc_rtp_destroy(rtp);
            }
        }
        free(blob);
    }
    fclose(f);
}

#define NEED_W(F) assert(w->F > 0u)
#define NEED_X(F) assert(x->F > 0u)
#define NEED_T(F) assert(t->F > 0u)

static void assert_hits(void)
{
    const oipc_wire_fuzz_hit *w = oipc_wire_fuzz_hits();
    const oipc_rx_fuzz_hit *x = oipc_rx_fuzz_hits();
    const oipc_rtp_fuzz_hit *t = oipc_rtp_fuzz_hits();
    assert(w && x && t);

    NEED_W(ieee_ok);
    NEED_W(ieee_truncated);
    NEED_W(ieee_bad_frame);
    NEED_W(ieee_bad_mac);
    NEED_W(ieee_bad_channel);
    NEED_W(ieee_payload_ok);
    NEED_W(ieee_payload_bad);
    NEED_W(wrxfwd_ok);
    NEED_W(wrxfwd_trunc);
    NEED_W(fwd_datagram);
    NEED_W(wsession_hdr_ok);
    NEED_W(wsession_data_ok);
    NEED_W(wblock_ok);
    NEED_W(wpacket_ok);

    NEED_X(entry);
    NEED_X(reject_size);
    NEED_X(data_decrypt_fail);
    NEED_X(session_decrypt_fail);
    NEED_X(session_ok);
    NEED_X(session_fec_init);
    NEED_X(data_ring);
    NEED_X(data_emit);

    NEED_T(input_malformed);
    NEED_T(input_ok);
    NEED_T(h264_single);
    NEED_T(h264_stap);
    NEED_T(h264_fu);
    NEED_T(h265_fu);
    NEED_T(emit_au);
    NEED_T(reorder_hold);
    NEED_T(reorder_drain);
    NEED_T(flush_path);

#undef NEED_W
#undef NEED_X
#undef NEED_T
    printf("oipc_fuzz: wire ieee_ok=%u rx session_ok=%u data_emit=%u rtp emit_au=%u h264_fu=%u\n",
           w->ieee_ok, x->session_ok, x->data_emit, t->emit_au, t->h264_fu);
}

static void run_seed(uint32_t seed, unsigned rounds, const char *keypath, const char *corpus,
                     unsigned char *pk_tx, unsigned char *sk_tx, unsigned char *pk_rx,
                     unsigned char *sk_rx)
{
    g_rng = seed;
    g_au_sink = 0;
    oipc_fuzz_hit_reset();

    (void)pk_tx;
    (void)sk_tx;
    (void)sk_rx;
    fuzz_wire_branches();
    fuzz_wire_valid_frame();
    scenario_rx_valid(keypath, oipc_channel_id(0x12u, 0x34u));
    regression_rx_short_packet_size(keypath, oipc_channel_id(0x56u, 0x78u));
    (void)pk_rx;

    struct oipc_rtp *h264 = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H264,
        .on_access_unit = on_au,
        .reorder_depth = 64,
    });
    struct oipc_rtp *h265 = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = OIPC_RTP_H265,
        .on_access_unit = on_au,
        .reorder_depth = 64,
    });
    assert(h264 && h265);

    scenario_rtp_h264_idr(h264);
    scenario_rtp_h264_stap(h264);
    scenario_rtp_h264_fu(h264);
    scenario_rtp_h265_idr(h265);
    scenario_rtp_h265_fu(h265);
    scenario_rtp_reorder(h264);
    oipc_rtp_reset(h264);

    for (unsigned r = 0; r < rounds; r++) {
        fuzz_wire_slop(r);
        fuzz_rx_random(keypath, oipc_channel_id((uint32_t)rnd(0xffffu), (uint8_t)rnd(256u)), 4u);
        fuzz_rtp_round(h264, h265);
    }

    if (corpus) {
        run_corpus(corpus);
    }

    oipc_rtp_flush(h264);
    oipc_rtp_flush(h265);
    oipc_rtp_destroy(h264);
    oipc_rtp_destroy(h265);

    assert_hits();
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    assert(sodium_init() >= 0);

    const char *corpus = NULL;
    unsigned rounds = ROUNDS_DEFAULT;
    const char *keypath = "gs.key";

    if (argc >= 2 && argv[1][0] != '\0') {
        corpus = argv[1];
    }
    if (argc >= 3) {
        rounds = (unsigned)strtoul(argv[2], NULL, 0);
        if (rounds == 0u) {
            rounds = ROUNDS_DEFAULT;
        }
    }
    if (argc >= 4) {
        keypath = argv[3];
    }

    unsigned char sk_rx[crypto_box_SECRETKEYBYTES];
    unsigned char pk_tx[crypto_box_PUBLICKEYBYTES];
    unsigned char pk_rx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_tx[crypto_box_SECRETKEYBYTES];
    crypto_box_keypair(pk_tx, sk_tx);
    crypto_box_keypair(pk_rx, sk_rx);

    static const uint32_t seeds[SEEDS] = {0x9e3779b9u, 0xc0ffee00u, 0x243f6a88u};
    for (int s = 0; s < SEEDS; s++) {
        run_seed(seeds[s], rounds, keypath, corpus, pk_tx, sk_tx, pk_rx, sk_rx);
    }
    printf("oipc_fuzz: ok (%u rounds x %d seeds)\n", rounds, SEEDS);
    return 0;
}