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
#include "zfex.h"

#include <sodium.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define OIPC_FUZZ_ALARM_SEC 120u
#define OIPC_UDP_RECV_MS 2000u

static void fuzz_alarm_handler(int sig)
{
    (void)sig;
    fprintf(stderr, "oipc_fuzz: timeout (alarm)\n");
    _exit(124);
}

#include <poll.h>
#include <sys/time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define ROUNDS_DEFAULT 2000u
#define SEEDS 3
#define CORPUS_MAGIC 0x4f46435au /* "OFCZ" */
#define OIPC_FUZZ_MAX_PKT (OIPC_WIFI_MTU - OIPC_IEEE80211_HDR_LEN)
#define OIPC_FUZZ_RTP_MAX 4096u
#define OIPC_ANNEXB_LEN 4u
#define AU_CAP_MAX 8u
#define AU_CAP_BYTES 8192u

static const uint8_t k_annexb[OIPC_ANNEXB_LEN] = {0, 0, 0, 1};

static uint32_t g_rng;
static unsigned g_au_sink;
static const char *g_au_case = "unset";

struct au_capture {
    uint8_t buf[AU_CAP_MAX][AU_CAP_BYTES];
    size_t len[AU_CAP_MAX];
    int keyframe[AU_CAP_MAX];
    int n;
};

static struct au_capture g_au_cap;

static void au_cap_reset(void)
{
    g_au_cap.n = 0;
}

static void au_cap_expect(int idx, const uint8_t *exp, size_t exp_len, int key)
{
    if (!(idx < g_au_cap.n)) {
        fprintf(stderr, "au mismatch in %s: missing index %d (have %d)\n", g_au_case, idx,
                g_au_cap.n);
        assert(0);
    }
    if (g_au_cap.keyframe[idx] != key) {
        fprintf(stderr, "au mismatch in %s: keyframe idx=%d got=%d exp=%d\n", g_au_case, idx,
                g_au_cap.keyframe[idx], key);
        assert(0);
    }
    if (g_au_cap.len[idx] != exp_len) {
        fprintf(stderr, "au mismatch in %s: len idx=%d got=%zu exp=%zu\n", g_au_case, idx,
                g_au_cap.len[idx], exp_len);
        assert(0);
    }
    if (memcmp(g_au_cap.buf[idx], exp, exp_len) != 0) {
        fprintf(stderr, "au mismatch in %s: payload idx=%d len=%zu\n", g_au_case, idx, exp_len);
        assert(0);
    }
}

static size_t annexb_append(uint8_t *out, size_t off, const uint8_t *nal, size_t nal_len)
{
    memcpy(out + off, k_annexb, OIPC_ANNEXB_LEN);
    off += OIPC_ANNEXB_LEN;
    memcpy(out + off, nal, nal_len);
    return off + nal_len;
}

struct fuzz_rx_ctx {
    uint64_t next_block;
    uint64_t epoch;
    unsigned char session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    uint8_t fec_k;
    uint8_t fec_n;
    unsigned rounds;
};

static void udp_sock_recv_timeout(int fd)
{
    struct timeval tv;

    tv.tv_sec = (time_t)(OIPC_UDP_RECV_MS / 1000u);
    tv.tv_usec = (suseconds_t)((OIPC_UDP_RECV_MS % 1000u) * 1000u);
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
}

static void udp_drain(int fd)
{
    uint8_t junk[2048];

    for (;;) {
        ssize_t got = recv(fd, junk, sizeof junk, MSG_DONTWAIT);
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            assert(0);
        }
        if (got == 0) {
            return;
        }
    }
}

static ssize_t udp_recv_one(int fd, uint8_t *buf, size_t cap)
{
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    unsigned tries = 0;

    for (;;) {
        int pr = poll(&pfd, 1, (int)OIPC_UDP_RECV_MS);

        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr == 0) {
            tries++;
            assert(tries <= 3u && "udp_recv_one: timed out waiting for packet");
            continue;
        }
        return recv(fd, buf, cap, 0);
    }
}

static ssize_t udp_recv_expect(int fd, uint8_t *buf, size_t cap)
{
    ssize_t got = udp_recv_one(fd, buf, cap);

    assert(got > 0);
    return got;
}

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

static void write_be64(uint8_t *p, uint64_t v)
{
    write_be32(p, (uint32_t)(v >> 32));
    write_be32(p + 4, (uint32_t)v);
}

static void seed_keypair(unsigned char pk[OIPC_CRYPTO_BOX_PUBLICKEYBYTES],
                         unsigned char sk[OIPC_CRYPTO_BOX_SECRETKEYBYTES], uint32_t seed)
{
    unsigned char seedbuf[crypto_box_SEEDBYTES];
    write_be32(seedbuf, seed);
    write_be32(seedbuf + 4, ~seed);
    write_be32(seedbuf + 8, seed ^ 0x5a5a5a5au);
    write_be32(seedbuf + 12, seed + 0x11111111u);
    memset(seedbuf + 16, 0x42, crypto_box_SEEDBYTES - 16u);
    assert(crypto_box_seed_keypair(pk, sk, seedbuf) == 0);
}

static void seed_session_key(unsigned char key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES],
                             uint32_t seed)
{
    g_rng = seed;
    fill_bytes(key, OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES);
}

static void fuzz_with_exact(const uint8_t *buf, size_t len,
                            void (*fn)(const uint8_t *, size_t, void *), void *ctx)
{
    uint8_t *exact = exact_buf(len);
    if (len) {
        memcpy(exact, buf, len);
    }
    fn(exact, len, ctx);
    free(exact);
}

static void on_au(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    (void)ctx;
    if (g_au_cap.n < (int)AU_CAP_MAX && len <= AU_CAP_BYTES) {
        memcpy(g_au_cap.buf[g_au_cap.n], data, len);
        g_au_cap.len[g_au_cap.n] = len;
        g_au_cap.keyframe[g_au_cap.n] = keyframe;
        g_au_cap.n++;
    }
    for (size_t i = 0; i < len; i++) {
        g_au_sink ^= data[i];
    }
}

struct wire_slop_ctx {
    size_t round;
};

static void fuzz_wire_slop_fn(const uint8_t *buf, size_t len, void *vctx)
{
    struct wire_slop_ctx *ctx = vctx;
    const uint32_t ch = oipc_channel_id((uint32_t)rnd(0x10000u), (uint8_t)rnd(256u));

    (void)ctx;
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
}

static void fuzz_wire_slop(size_t round)
{
    uint8_t buf[OIPC_WIFI_MTU + 64];
    struct wire_slop_ctx ctx = { .round = round };
    size_t len = 1u + rnd((uint32_t)sizeof buf);

    fill_bytes(buf, len);
    fuzz_with_exact(buf, len, fuzz_wire_slop_fn, &ctx);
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
                           int fec_k, int fec_n, uint8_t fec_type)
{
    uint8_t plain[64];
    uint8_t nonce[crypto_box_NONCEBYTES];
    memset(plain, 0, sizeof plain);
    for (size_t i = 0; i < 8u; i++) {
        plain[i] = (uint8_t)(epoch >> (56 - 8 * (int)i));
    }
    write_be32(plain + 8, channel_id);
    plain[12] = fec_type;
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

static size_t pack_data_plain(uint8_t *out, const unsigned char *session_key, uint64_t block_idx,
                              uint8_t frag_idx, const uint8_t *plain, size_t plain_len)
{
    const size_t hdr_sz = oipc_wblock_hdr_wire_size();
    const uint64_t data_nonce = (block_idx << 8) | (uint64_t)frag_idx;

    out[0] = OIPC_WFB_PACKET_DATA;
    write_be64(out + 1, data_nonce);
    unsigned long long ct_len = 0;
    assert(crypto_aead_chacha20poly1305_encrypt(out + hdr_sz, &ct_len, plain, plain_len, out,
                                                hdr_sz, NULL, out + 1, session_key) == 0);
    return hdr_sz + (size_t)ct_len;
}

static size_t pack_data(uint8_t *out, const unsigned char *session_key, uint64_t block_idx,
                        uint8_t frag_idx, const uint8_t *payload, uint16_t payload_size,
                        uint8_t flags, uint16_t claimed_size)
{
    uint8_t plain[OIPC_FUZZ_MAX_PKT];
    assert(payload != NULL);
    assert((size_t)payload_size + oipc_wpacket_hdr_wire_size() < sizeof plain);
    assert(oipc_wblock_hdr_wire_size() + (size_t)payload_size + oipc_wpacket_hdr_wire_size() +
               OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES <=
           OIPC_FUZZ_MAX_PKT);
    const uint16_t claim = claimed_size ? claimed_size : payload_size;
    plain[0] = flags;
    plain[1] = (uint8_t)(claim >> 8);
    plain[2] = (uint8_t)claim;
    memcpy(plain + oipc_wpacket_hdr_wire_size(), payload, payload_size);
    return pack_data_plain(out, session_key, block_idx, frag_idx, plain,
                           oipc_wpacket_hdr_wire_size() + payload_size);
}

static void rx_feed(oipc_rx *rx, const uint8_t *pkt, size_t len)
{
    oipc_wrxfwd fwd;
    struct sockaddr_in sender;
    uint8_t *exact;

    memset(&fwd, 0, sizeof fwd);
    memset(&sender, 0, sizeof sender);
    exact = exact_buf(len);
    if (len) {
        memcpy(exact, pkt, len);
    }
    oipc_rx_process_packet(rx, exact, len, &fwd, &sender);
    free(exact);
}

static void scenario_rx_valid(const char *keypath, uint32_t channel_id,
                              const unsigned char *pk_rx, const unsigned char *sk_tx,
                              const unsigned char *sk_rx, const unsigned char *pk_tx,
                              const unsigned char *session_key)
{
    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);

    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", 15600);
    assert(rx);
    oipc_rx_set_block_timeout(rx, 0);

    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    size_t slen = pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N, OIPC_WFB_FEC_VDM_RS);
    rx_feed(rx, pkt, slen);

    uint8_t pay[1200];
    for (int i = 0; i < RX_FEC_K; i++) {
        memset(pay, (uint8_t)i, sizeof pay);
        size_t dlen = pack_data(pkt, session_key, 0, (uint8_t)i, pay, 64u, 0, 0);
        rx_feed(rx, pkt, dlen);
    }
    oipc_rx_flush(rx);
    assert(oipc_rx_fuzz_hits()->data_block_done > 0u);
    assert(oipc_rx_fuzz_hits()->data_emit > 0u);
    oipc_rx_destroy(rx);
}

/* The linker puts this in front of the Curve25519 multiplication. */
static unsigned g_key_agreements;
int __real_crypto_box_curve25519xsalsa20poly1305_tweet_beforenm(unsigned char *, const unsigned char *, const unsigned char *);
int __wrap_crypto_box_curve25519xsalsa20poly1305_tweet_beforenm(unsigned char *k, const unsigned char *pk, const unsigned char *sk);
int __wrap_crypto_box_curve25519xsalsa20poly1305_tweet_beforenm(unsigned char *k, const unsigned char *pk, const unsigned char *sk)
{
    g_key_agreements++;
    return __real_crypto_box_curve25519xsalsa20poly1305_tweet_beforenm(k, pk, sk);
}

/* Anyone can send packets that look like a new session: they must not cost a key agreement each. */
static void scenario_rx_forged_sessions(const char *keypath, uint32_t channel_id,
                                        const unsigned char *pk_rx, const unsigned char *sk_tx,
                                        const unsigned char *sk_rx, const unsigned char *pk_tx,
                                        const unsigned char *session_key)
{
    uint8_t pkt[OIPC_FUZZ_MAX_PKT];

    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);
    g_key_agreements = 0;
    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", 15600);
    assert(rx);
    size_t len = pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N, OIPC_WFB_FEC_VDM_RS);
    const uint64_t refused = oipc_rx_fuzz_hits()->session_decrypt_fail, taken = oipc_rx_fuzz_hits()->session_ok;
    for (unsigned i = 1; i <= 20u; i++) {
        pkt[len - 1u] ^= (uint8_t)i;
        rx_feed(rx, pkt, len);
        pkt[len - 1u] ^= (uint8_t)i;
    }
    rx_feed(rx, pkt, len);
    assert(oipc_rx_fuzz_hits()->session_decrypt_fail == refused + 20u);
    assert(oipc_rx_fuzz_hits()->session_ok == taken + 1u);
    if (g_key_agreements != 1u) {
        fprintf(stderr, "FAIL: %u key agreements for 20 forged sessions and a good one, expected 1\n", g_key_agreements);
        abort();
    }
    oipc_rx_destroy(rx);
}

static void scenario_rx_fec_loss(const char *keypath, uint32_t channel_id,
                                 const unsigned char *pk_rx, const unsigned char *sk_tx,
                                 const unsigned char *sk_rx, const unsigned char *pk_tx,
                                 const unsigned char *session_key)
{
    fec_t *fec = NULL;
    uint8_t *blocks[RX_FEC_N];
    size_t raw_sz = oipc_wpacket_hdr_wire_size() + 48u;
    size_t block_sz = ZFEX_ROUND_UP_SIMD(raw_sz);

    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);
    assert(fec_new((uint16_t)RX_FEC_K, (uint16_t)RX_FEC_N, &fec) == ZFEX_SC_OK);
    for (int i = 0; i < RX_FEC_N; i++) {
        assert(posix_memalign((void **)&blocks[i], ZFEX_SIMD_ALIGNMENT, block_sz) == 0);
        memset(blocks[i], 0, block_sz);
        blocks[i][0] = 0;
        blocks[i][1] = 0;
        blocks[i][2] = 48;
        memset(blocks[i] + oipc_wpacket_hdr_wire_size(), (uint8_t)(0xa0 + i), raw_sz -
                                                                 oipc_wpacket_hdr_wire_size());
    }
    assert(fec_encode_simd(fec, (const gf *const *)blocks, (gf *const *)blocks + RX_FEC_K,
                           block_sz) == ZFEX_SC_OK);

    int rcv = socket(AF_INET, SOCK_DGRAM, 0);
    assert(rcv >= 0);
    udp_sock_recv_timeout(rcv);
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof bind_addr);
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = htons(15601);
    assert(bind(rcv, (struct sockaddr *)&bind_addr, sizeof bind_addr) == 0);
    udp_drain(rcv);

    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", 15601);
    assert(rx);
    oipc_rx_set_block_timeout(rx, 0);

    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    size_t slen = pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N, OIPC_WFB_FEC_VDM_RS);
    rx_feed(rx, pkt, slen);

    for (int i = 0; i < RX_FEC_K; i++) {
        if (i == 3) {
            continue;
        }
        size_t dlen = pack_data_plain(pkt, session_key, 1, (uint8_t)i, blocks[i], raw_sz);
        rx_feed(rx, pkt, dlen);
    }
    size_t dlen = pack_data_plain(pkt, session_key, 1, (uint8_t)RX_FEC_K, blocks[RX_FEC_K], raw_sz);
    rx_feed(rx, pkt, dlen);
    oipc_rx_flush(rx);

    uint8_t paybuf[512];
    for (int i = 0; i < RX_FEC_K; i++) {
        ssize_t got = udp_recv_expect(rcv, paybuf, sizeof paybuf);
        assert(got == 48);
        for (ssize_t j = 0; j < got; j++) {
            assert(paybuf[j] == (uint8_t)(0xa0 + i));
        }
        if (i == 3) {
            for (ssize_t j = 0; j < got; j++) {
                assert(paybuf[j] == 0xa3);
            }
        }
    }
    {
        ssize_t extra = recv(rcv, paybuf, sizeof paybuf, MSG_DONTWAIT);
        assert(extra < 0 && errno == EAGAIN);
    }
    close(rcv);

    assert(oipc_rx_fuzz_hits()->data_fec_apply > 0u);
    oipc_rx_destroy(rx);
    fec_free(fec);
    for (int i = 0; i < RX_FEC_N; i++) {
        free(blocks[i]);
    }
}

static void scenario_rx_fec_mixed_payload(const char *keypath, uint32_t channel_id,
                                          const unsigned char *pk_rx, const unsigned char *sk_tx,
                                          const unsigned char *sk_rx, const unsigned char *pk_tx,
                                          const unsigned char *session_key)
{
    static const uint16_t sizes[RX_FEC_K] = {17u, 31u, 43u, 21u, 53u, 27u, 39u, 35u};
    const int drop_frag = 5;
    const int out_port = 15604;
    fec_t *fec = NULL;
    uint8_t *blocks[RX_FEC_N];
    int parity_pick = -1;
    size_t max_raw = oipc_wpacket_hdr_wire_size();
    size_t block_sz;
    int rcv = -1;
    oipc_rx *rx = NULL;
    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    struct sockaddr_in bind_addr;

    for (int i = 0; i < RX_FEC_K; i++) {
        size_t raw = oipc_wpacket_hdr_wire_size() + (size_t)sizes[i];

        if (raw > max_raw) {
            max_raw = raw;
        }
    }
    block_sz = ZFEX_ROUND_UP_SIMD(max_raw);
    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);
    assert(fec_new((uint16_t)RX_FEC_K, (uint16_t)RX_FEC_N, &fec) == ZFEX_SC_OK);

    for (int i = 0; i < RX_FEC_N; i++) {
        assert(posix_memalign((void **)&blocks[i], ZFEX_SIMD_ALIGNMENT, block_sz) == 0);
        memset(blocks[i], 0, block_sz);
        if (i < RX_FEC_K) {
            size_t off = oipc_wpacket_hdr_wire_size();

            blocks[i][0] = 0;
            blocks[i][1] = (uint8_t)(sizes[i] >> 8);
            blocks[i][2] = (uint8_t)sizes[i];
            for (uint16_t j = 0; j < sizes[i]; j++) {
                blocks[i][off + (size_t)j] = (uint8_t)((i * 37 + j) & 0xff);
            }
        }
    }
    assert(fec_encode_simd(fec, (const gf *const *)blocks, (gf *const *)blocks + RX_FEC_K,
                           block_sz) == ZFEX_SC_OK);
    for (int i = RX_FEC_K; i < RX_FEC_N; i++) {
        oipc_wpacket_hdr wph;

        assert(oipc_wpacket_hdr_decode(blocks[i], block_sz, &wph) == OIPC_WIRE_OK);
        if (oipc_wpacket_hdr_wire_size() + (size_t)wph.packet_size > block_sz) {
            parity_pick = i;
            break;
        }
    }
    assert(parity_pick >= RX_FEC_K);

    rcv = socket(AF_INET, SOCK_DGRAM, 0);
    assert(rcv >= 0);
    udp_sock_recv_timeout(rcv);
    memset(&bind_addr, 0, sizeof bind_addr);
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = htons((uint16_t)out_port);
    assert(bind(rcv, (struct sockaddr *)&bind_addr, sizeof bind_addr) == 0);
    udp_drain(rcv);

    rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", out_port);
    assert(rx);
    oipc_rx_set_block_timeout(rx, 0);

    size_t slen =
        pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N,
                     OIPC_WFB_FEC_VDM_RS);
    rx_feed(rx, pkt, slen);
    for (int i = 0; i < RX_FEC_K; i++) {
        if (i == drop_frag) {
            continue;
        }
        size_t dlen = pack_data_plain(pkt, session_key, 2, (uint8_t)i, blocks[i], block_sz);

        rx_feed(rx, pkt, dlen);
    }
    {
        size_t dlen =
            pack_data_plain(pkt, session_key, 2, (uint8_t)parity_pick, blocks[parity_pick], block_sz);

        rx_feed(rx, pkt, dlen);
    }
    oipc_rx_flush(rx);

    for (int i = 0; i < RX_FEC_K; i++) {
        uint8_t paybuf[512];
        ssize_t got = udp_recv_expect(rcv, paybuf, sizeof paybuf);

        assert(got == (ssize_t)sizes[i]);
        for (ssize_t j = 0; j < got; j++) {
            assert(paybuf[j] == (uint8_t)((i * 37 + (int)j) & 0xff));
        }
    }
    {
        uint8_t paybuf[512];
        ssize_t extra = recv(rcv, paybuf, sizeof paybuf, MSG_DONTWAIT);

        assert(extra < 0 && errno == EAGAIN);
    }

    oipc_rx_destroy(rx);
    close(rcv);
    fec_free(fec);
    for (int i = 0; i < RX_FEC_N; i++) {
        free(blocks[i]);
    }
}

static void scenario_rx_recovered_oversize_drop(const char *keypath, uint32_t channel_id,
                                                const unsigned char *pk_rx,
                                                const unsigned char *sk_tx,
                                                const unsigned char *sk_rx,
                                                const unsigned char *pk_tx,
                                                const unsigned char *session_key)
{
    const int drop_frag = 2;
    const int out_port = 15605;
    fec_t *fec = NULL;
    uint8_t *blocks[RX_FEC_N];
    size_t raw_sz = oipc_wpacket_hdr_wire_size() + 48u;
    size_t block_sz = ZFEX_ROUND_UP_SIMD(raw_sz);
    int rcv;
    oipc_rx *rx;
    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    struct sockaddr_in bind_addr;

    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);
    assert(fec_new((uint16_t)RX_FEC_K, (uint16_t)RX_FEC_N, &fec) == ZFEX_SC_OK);

    for (int i = 0; i < RX_FEC_N; i++) {
        assert(posix_memalign((void **)&blocks[i], ZFEX_SIMD_ALIGNMENT, block_sz) == 0);
        memset(blocks[i], 0, block_sz);
        blocks[i][0] = 0;
        blocks[i][1] = 0;
        blocks[i][2] = 48;
        memset(blocks[i] + oipc_wpacket_hdr_wire_size(), (uint8_t)(0xd0 + i),
               raw_sz - oipc_wpacket_hdr_wire_size());
    }
    /* Crafted missing data fragment claims an oversized payload after FEC recovery. */
    blocks[drop_frag][1] = 0x07;
    blocks[drop_frag][2] = 0xd0;
    assert(fec_encode_simd(fec, (const gf *const *)blocks, (gf *const *)blocks + RX_FEC_K,
                           block_sz) == ZFEX_SC_OK);

    rcv = socket(AF_INET, SOCK_DGRAM, 0);
    assert(rcv >= 0);
    udp_sock_recv_timeout(rcv);
    memset(&bind_addr, 0, sizeof bind_addr);
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = htons((uint16_t)out_port);
    assert(bind(rcv, (struct sockaddr *)&bind_addr, sizeof bind_addr) == 0);
    udp_drain(rcv);

    rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", out_port);
    assert(rx);
    oipc_rx_set_block_timeout(rx, 0);

    size_t slen =
        pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N,
                     OIPC_WFB_FEC_VDM_RS);
    rx_feed(rx, pkt, slen);

    for (int i = 0; i < RX_FEC_K; i++) {
        if (i == drop_frag) {
            continue;
        }
        size_t dlen = pack_data_plain(pkt, session_key, 3, (uint8_t)i, blocks[i], raw_sz);

        rx_feed(rx, pkt, dlen);
    }
    {
        size_t dlen = pack_data_plain(pkt, session_key, 3, (uint8_t)RX_FEC_K, blocks[RX_FEC_K], raw_sz);

        rx_feed(rx, pkt, dlen);
    }
    oipc_rx_flush(rx);

    for (int i = 0; i < RX_FEC_K; i++) {
        uint8_t paybuf[256];

        if (i == drop_frag) {
            continue;
        }
        ssize_t got = udp_recv_expect(rcv, paybuf, sizeof paybuf);
        assert(got == 48);
        for (ssize_t j = 0; j < got; j++) {
            assert(paybuf[j] == (uint8_t)(0xd0 + i));
        }
    }
    {
        uint8_t paybuf[256];
        ssize_t extra = recv(rcv, paybuf, sizeof paybuf, MSG_DONTWAIT);

        assert(extra < 0 && errno == EAGAIN);
    }

    oipc_rx_destroy(rx);
    close(rcv);
    fec_free(fec);
    for (int i = 0; i < RX_FEC_N; i++) {
        free(blocks[i]);
    }
}

static void regression_rx_short_packet_size(const char *keypath, uint32_t channel_id,
                                            const unsigned char *pk_rx, const unsigned char *sk_tx,
                                            const unsigned char *sk_rx, const unsigned char *pk_tx,
                                            const unsigned char *session_key)
{
    const int out_port = 15602;
    int rcv = socket(AF_INET, SOCK_DGRAM, 0);
    assert(rcv >= 0);
    udp_sock_recv_timeout(rcv);
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof bind_addr);
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = htons((uint16_t)out_port);
    assert(bind(rcv, (struct sockaddr *)&bind_addr, sizeof bind_addr) == 0);

    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);

    oipc_rx *rx = oipc_rx_create(keypath, 0, channel_id, "127.0.0.1", out_port);
    assert(rx);

    uint8_t pkt[OIPC_FUZZ_MAX_PKT];
    size_t slen = pack_session(pkt, pk_rx, sk_tx, 1, channel_id, session_key, RX_FEC_K, RX_FEC_N, OIPC_WFB_FEC_VDM_RS);
    rx_feed(rx, pkt, slen);

    uint8_t pay[8] = {0x11, 0x22, 0x33, 0x44, 0, 0, 0, 0};
    /* Plaintext wpacket claims 2000 bytes; ciphertext holds only four payload bytes. */
    size_t dlen = pack_data(pkt, session_key, 0, 0, pay, 4u, 0, 2000u);
    rx_feed(rx, pkt, dlen);
    oipc_rx_flush(rx);

    uint8_t junk[4096];
    ssize_t got = recvfrom(rcv, junk, sizeof junk, MSG_DONTWAIT, NULL, NULL);
    assert(got < 0 && errno == EAGAIN);

    uint8_t good[8] = {0xde, 0xad, 0xbe, 0xef, 0x11, 0x22, 0x33, 0x44};
    dlen = pack_data(pkt, session_key, 0, 0, good, (uint16_t)sizeof good, 0, 0);
    rx_feed(rx, pkt, dlen);
    oipc_rx_flush(rx);
    got = udp_recv_expect(rcv, junk, sizeof junk);
    assert(got == (ssize_t)sizeof good);
    assert(memcmp(junk, good, sizeof good) == 0);
    got = recvfrom(rcv, junk, sizeof junk, MSG_DONTWAIT, NULL, NULL);
    assert(got < 0 && errno == EAGAIN);

    oipc_rx_destroy(rx);
    close(rcv);
}

static void feed_data_block(oipc_rx *rx, uint8_t *pkt, const unsigned char *session_key,
                            uint64_t block_idx, uint8_t fec_k)
{
    uint8_t pay[64];

    for (uint8_t i = 0; i < fec_k; i++) {
        memset(pay, (uint8_t)(block_idx + (uint64_t)i), sizeof pay);
        size_t dlen = pack_data(pkt, session_key, block_idx, i, pay, 32u, 0, 0);
        rx_feed(rx, pkt, dlen);
    }
}

static void feed_fec_loss_block(oipc_rx *rx, uint8_t *pkt, const unsigned char *session_key,
                                uint64_t block_idx, uint8_t fec_k, uint8_t fec_n, int drop_frag)
{
    fec_t *fec = NULL;
    uint8_t *blocks[256];
    size_t raw_sz = oipc_wpacket_hdr_wire_size() + 48u;
    size_t block_sz = ZFEX_ROUND_UP_SIMD(raw_sz);

    assert(fec_k > 0u && fec_n >= fec_k);
    assert(drop_frag >= 0 && drop_frag < (int)fec_k);
    assert(fec_new((uint16_t)fec_k, (uint16_t)fec_n, &fec) == ZFEX_SC_OK);
    for (uint8_t i = 0; i < fec_n; i++) {
        assert(posix_memalign((void **)&blocks[i], ZFEX_SIMD_ALIGNMENT, block_sz) == 0);
        memset(blocks[i], 0, block_sz);
        blocks[i][2] = 48;
        memset(blocks[i] + oipc_wpacket_hdr_wire_size(), (uint8_t)(0xc0 + i),
               raw_sz - oipc_wpacket_hdr_wire_size());
    }
    assert(fec_encode_simd(fec, (const gf *const *)blocks, (gf *const *)blocks + fec_k,
                           block_sz) == ZFEX_SC_OK);

    for (uint8_t i = 0; i < fec_k; i++) {
        if (i == drop_frag) {
            continue;
        }
        size_t dlen = pack_data_plain(pkt, session_key, block_idx, i, blocks[i], raw_sz);
        rx_feed(rx, pkt, dlen);
    }
    for (uint8_t i = fec_k; i < fec_n; i++) {
        size_t dlen = pack_data_plain(pkt, session_key, block_idx, i, blocks[i], raw_sz);

        rx_feed(rx, pkt, dlen);
    }

    fec_free(fec);
    for (uint8_t i = 0; i < fec_n; i++) {
        free(blocks[i]);
    }
}

struct fuzz_frag_item {
    uint8_t frag;
    uint8_t dup;
};

static void fuzz_shuffle_frags(struct fuzz_frag_item *items, unsigned n)
{
    for (unsigned i = n; i > 1u; i--) {
        unsigned j = rnd(i);
        struct fuzz_frag_item tmp = items[i - 1u];
        items[i - 1u] = items[j];
        items[j] = tmp;
    }
}

/*
 * Emit one FEC-encoded block: optional fragment drops, shuffled delivery,
 * duplicates and parity/data interleaving.
 */
static void fuzz_send_fec_block(oipc_rx *rx, uint8_t *pkt, const unsigned char *session_key,
                                uint64_t block_idx, uint8_t fec_k, uint8_t fec_n)
{
    fec_t *fec = NULL;
    uint8_t *blocks[256];
    struct fuzz_frag_item send[256];
    unsigned send_n = 0;
    size_t raw_sz = oipc_wpacket_hdr_wire_size() + 32u + (size_t)rnd(24u);
    size_t block_sz = ZFEX_ROUND_UP_SIMD(raw_sz);

    if (fec_k == 0u || fec_n < fec_k) {
        return;
    }
    assert(fec_new((uint16_t)fec_k, (uint16_t)fec_n, &fec) == ZFEX_SC_OK);
    for (uint8_t i = 0; i < fec_n; i++) {
        assert(posix_memalign((void **)&blocks[i], ZFEX_SIMD_ALIGNMENT, block_sz) == 0);
        memset(blocks[i], 0, block_sz);
        blocks[i][2] = (uint8_t)(raw_sz - oipc_wpacket_hdr_wire_size());
        memset(blocks[i] + oipc_wpacket_hdr_wire_size(), (uint8_t)(0x50u + i + (uint8_t)block_idx),
               raw_sz - oipc_wpacket_hdr_wire_size());
    }
    assert(fec_encode_simd(fec, (const gf *const *)blocks, (gf *const *)blocks + fec_k,
                           block_sz) == ZFEX_SC_OK);

    for (uint8_t i = 0; i < fec_n; i++) {
        int drop;
        if (i < fec_k) {
            unsigned loss_budget = rnd(8u);
            drop = loss_budget == 0u ? 1 : (loss_budget == 1u && rnd(3u) == 0u ? 1 : 0);
            if (rnd(20u) == 0u && fec_k > 1u) {
                drop = 1;
            }
        } else {
            drop = rnd(12u) == 0u ? 1 : 0;
        }
        if (drop) {
            continue;
        }
        send[send_n].frag = i;
        send[send_n].dup = (uint8_t)(rnd(11u) == 0u ? 1u : 0u);
        send_n++;
    }
    if (send_n == 0u) {
        send[0].frag = 0;
        send[0].dup = 0;
        send_n = 1;
    }
    fuzz_shuffle_frags(send, send_n);

    for (unsigned si = 0; si < send_n; si++) {
        uint8_t fi = send[si].frag;
        size_t dlen = pack_data_plain(pkt, session_key, block_idx, fi, blocks[fi], raw_sz);
        rx_feed(rx, pkt, dlen);
        if (send[si].dup) {
            rx_feed(rx, pkt, dlen);
        }
        if (rnd(9u) == 0u && si + 1u < send_n) {
            uint8_t other = send[si + 1u].frag;
            size_t blen =
                pack_data_plain(pkt, session_key, block_idx + (uint64_t)rnd(3u), other, blocks[other],
                                raw_sz);
            rx_feed(rx, pkt, blen);
        }
    }

    fec_free(fec);
    for (uint8_t i = 0; i < fec_n; i++) {
        free(blocks[i]);
    }
}

static void script_rx_fuzz_tail_probes(oipc_rx *rx, struct fuzz_rx_ctx *ctx, uint8_t *pkt,
                                       const unsigned char *pk_rx, const unsigned char *sk_tx,
                                       uint32_t channel_id)
{
    const uint64_t rx_max_block_idx = (UINT64_C(1) << 55) - UINT64_C(1);
    uint8_t pay[64];

    memset(pay, 0x71, sizeof pay);
    {
        uint64_t probe_block = ctx->next_block + 9000u;

        ctx->next_block = probe_block + 1u;
        {
            size_t dlen = pack_data(pkt, ctx->session_key, probe_block, (uint8_t)ctx->fec_n, pay,
                                    16u, 0, 0);
            rx_feed(rx, pkt, dlen);
        }
        {
            size_t dlen = pack_data(pkt, ctx->session_key, probe_block, (uint8_t)(ctx->fec_n + 2u),
                                    pay, 16u, 0, 0);
            rx_feed(rx, pkt, dlen);
        }
    }
    {
        size_t dlen = pack_data(pkt, ctx->session_key, rx_max_block_idx - 2u, 0, pay, 16u, 0, 0);
        rx_feed(rx, pkt, dlen);
    }
    {
        size_t dlen = pack_data(pkt, ctx->session_key, UINT64_C(1) << 55, 0, pay, 16u, 0, 0);
        rx_feed(rx, pkt, dlen);
    }

    ctx->epoch++;
    seed_session_key(ctx->session_key, rnd32() ^ 0x51515151u ^ (uint32_t)ctx->epoch);
    {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    feed_data_block(rx, pkt, ctx->session_key, ctx->next_block + 100u, ctx->fec_k);
}

static void script_rx_fuzz_deep_paths(oipc_rx *rx, struct fuzz_rx_ctx *ctx, uint8_t *pkt,
                                      const unsigned char *pk_rx, const unsigned char *sk_tx,
                                      uint32_t channel_id)
{
    uint8_t pay[64];

    for (unsigned i = 0; i < 46u; i++) {
        memset(pay, (uint8_t)(0x30u + i), sizeof pay);
        size_t dlen = pack_data(pkt, ctx->session_key, ctx->next_block++, 1, pay, 16u, 0, 0);

        rx_feed(rx, pkt, dlen);
    }

    ctx->next_block += 80u;
    memset(pay, 0x55, sizeof pay);
    {
        size_t dlen = pack_data(pkt, ctx->session_key, ctx->next_block, 1, pay, 24u, 0, 0);

        rx_feed(rx, pkt, dlen);
    }
    if (ctx->next_block > 50u) {
        size_t dlen = pack_data(pkt, ctx->session_key, ctx->next_block - 50u, 0, pay, 20u, 0, 0);

        rx_feed(rx, pkt, dlen);
    }

    {
        uint64_t block = ctx->next_block + 1u;

        for (int i = (int)ctx->fec_k - 1; i >= 0; i--) {
            memset(pay, (uint8_t)(0x60 + i), sizeof pay);
            size_t dlen = pack_data(pkt, ctx->session_key, block, (uint8_t)i, pay, 18u, 0, 0);

            rx_feed(rx, pkt, dlen);
        }
        ctx->next_block = block + 1u;
    }

    feed_fec_loss_block(rx, pkt, ctx->session_key, ctx->next_block, ctx->fec_k, ctx->fec_n,
                        (int)(ctx->fec_k / 2u));
    ctx->next_block++;

    memset(pay, 0x99, sizeof pay);
    {
        size_t dlen = pack_data(pkt, ctx->session_key, ctx->next_block++, 2, pay, 22u, 0, 0);

        rx_feed(rx, pkt, dlen);
    }
    usleep(6000);
    oipc_rx_flush(rx);

    {
        size_t dlen = pack_data(pkt, ctx->session_key, ctx->next_block, 3, pay, 20u, 0, 0);

        rx_feed(rx, pkt, dlen);
    }

    {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id + 1u, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    if (ctx->epoch > 1u) {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch - 1u, channel_id, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id, ctx->session_key, 9, 8,
                                   OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, 0xffu);
        rx_feed(rx, pkt, slen);
    }

    ctx->epoch++;
    seed_session_key(ctx->session_key, rnd32() ^ 0xa55aa55au ^ (uint32_t)ctx->epoch);
    ctx->fec_k = 6;
    ctx->fec_n = 10;
    {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    feed_data_block(rx, pkt, ctx->session_key, ctx->next_block++, ctx->fec_k);
}

static void fuzz_rx_round(oipc_rx *rx, struct fuzz_rx_ctx *ctx, uint8_t *pkt,
                          const unsigned char *pk_rx, const unsigned char *sk_tx,
                          uint32_t channel_id)
{
    uint8_t pay[256];
    uint64_t block_idx = ctx->next_block;
    uint8_t frag;
    uint16_t pay_len;
    size_t dlen;

    if ((ctx->rounds % 17u) == 3u) {
        ctx->next_block += 6u + (uint64_t)rnd(5u);
        block_idx = ctx->next_block;
    } else if ((ctx->rounds % 53u) == 11u) {
        ctx->next_block += 50u;
        block_idx = ctx->next_block;
    } else if ((ctx->rounds % 29u) == 7u) {
        for (unsigned j = 0; j < 42u; j++) {
            memset(pay, (uint8_t)j, sizeof pay);
            dlen = pack_data(pkt, ctx->session_key, ctx->next_block + (uint64_t)j, 1, pay, 14u, 0, 0);
            rx_feed(rx, pkt, dlen);
        }
        ctx->next_block += 44u;
        block_idx = ctx->next_block;
    } else {
        ctx->next_block++;
    }

    fuzz_send_fec_block(rx, pkt, ctx->session_key, block_idx, ctx->fec_k, ctx->fec_n);

    pay_len = (uint16_t)(8u + rnd(48u));
    fill_bytes(pay, pay_len);
    if (rnd(13u) == 0u) {
        frag = (uint8_t)(ctx->fec_n + rnd((uint32_t)(256u - (unsigned)ctx->fec_n)));
    } else {
        frag = (uint8_t)rnd((uint32_t)ctx->fec_n);
    }
    dlen = pack_data(pkt, ctx->session_key, block_idx, frag, pay, pay_len, 0, 0);
    if (rnd(10u) == 0u && dlen > oipc_wblock_hdr_wire_size() + 1u) {
        pkt[oipc_wblock_hdr_wire_size() + (size_t)rnd((uint32_t)(dlen - oipc_wblock_hdr_wire_size()))] ^=
            (uint8_t)(1u + rnd(255u));
    }
    rx_feed(rx, pkt, dlen);

    if (rnd(24u) == 0u) {
        uint16_t claim = (uint16_t)(pay_len + 700u + rnd(700u));
        dlen = pack_data(pkt, ctx->session_key, block_idx, 0, pay, pay_len, 0, claim);
        rx_feed(rx, pkt, dlen);
    }
    if (rnd(48u) == 0u) {
        size_t n = 16u + (size_t)rnd(80u);
        fill_bytes(pkt, n);
        pkt[0] = OIPC_WFB_PACKET_DATA;
        rx_feed(rx, pkt, n);
    }
    if (rnd(64u) == 0u || (ctx->rounds % 127u) == 0u) {
        ctx->epoch++;
        seed_session_key(ctx->session_key, rnd32() ^ (uint32_t)ctx->rounds ^ 0xabcdef01u);
        ctx->fec_k = (uint8_t)(4u + rnd(5u));
        ctx->fec_n = (uint8_t)(ctx->fec_k + 1u + rnd(4u));
        {
            size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id, ctx->session_key,
                                       ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
            rx_feed(rx, pkt, slen);
        }
        fuzz_send_fec_block(rx, pkt, ctx->session_key, ctx->next_block, ctx->fec_k, ctx->fec_n);
        ctx->next_block++;
    }
    if (rnd(40u) == 0u) {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id + 1u, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    if (rnd(40u) == 0u && ctx->epoch > 1u) {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch - 1u, channel_id, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, OIPC_WFB_FEC_VDM_RS);
        rx_feed(rx, pkt, slen);
    }
    if (rnd(64u) == 0u) {
        size_t slen = pack_session(pkt, pk_rx, sk_tx, ctx->epoch, channel_id, ctx->session_key,
                                   ctx->fec_k, ctx->fec_n, 0xffu);
        rx_feed(rx, pkt, slen);
    }
    if ((ctx->rounds % 37u) == 19u) {
        memset(pay, 0x3c, sizeof pay);
        dlen = pack_data(pkt, ctx->session_key, ctx->next_block, 0, pay, 20u, 0, 0);
        rx_feed(rx, pkt, dlen);
        usleep(8000);
        oipc_rx_flush(rx);
    }
    if ((ctx->rounds & 0x0fu) == 0u) {
        oipc_rx_flush(rx);
    }
    ctx->rounds++;
}

static void assert_fuzz_rx_phase(const oipc_rx_fuzz_hit *before, unsigned rounds)
{
    const oipc_rx_fuzz_hit *x = oipc_rx_fuzz_hits();
    unsigned done_delta = x->data_block_done - before->data_block_done;
    unsigned min_done = rounds / 6u;

    if (min_done < 10u) {
        min_done = 10u;
    }

    assert(done_delta >= min_done);
    assert(x->data_block_done > before->data_block_done);
    assert(x->data_fec_apply > before->data_fec_apply);
    assert(x->data_bad_frag > before->data_bad_frag);
    assert(x->data_emit > before->data_emit);
    assert(x->data_dup_frag > before->data_dup_frag);
    assert(x->data_ring_gap > before->data_ring_gap);
    assert(x->data_ring_overflow > before->data_ring_overflow);
    assert(x->data_ring_evict > before->data_ring_evict);
    assert(x->flush_timeout > before->flush_timeout);
    assert(x->flush_ring > before->flush_ring);
    assert(x->session_fec_init >= before->session_fec_init + 2u);
}

static void assert_fuzz_rtp_phase(const oipc_rtp_fuzz_hit *before)
{
    const oipc_rtp_fuzz_hit *t = oipc_rtp_fuzz_hits();

    assert(t->h264_fu > before->h264_fu);
    assert(t->h264_stap > before->h264_stap);
    assert(t->h265_fu > before->h265_fu);
    assert(t->h265_ap > before->h265_ap);
    assert(t->reorder_hold > before->reorder_hold || t->reorder_drain > before->reorder_drain);
    assert(t->emit_au > before->emit_au);
    assert(t->input_ok > before->input_ok);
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

struct rtp_fuzz_streams {
    uint16_t seq_h264;
    uint16_t seq_h265;
    uint32_t ts_h264;
    uint32_t ts_h265;
    unsigned boot_h264;
    unsigned boot_h265;
};

static void rtp_fuzz_boot_h264(struct oipc_rtp *rtp, struct rtp_fuzz_streams *st)
{
    static const uint8_t idr[] = {0x65, 0x88, 0xaa};
    uint8_t pkt[64];
    size_t n;

    if (st->boot_h264) {
        return;
    }
    n = rtp_pack(pkt, st->seq_h264++, st->ts_h264, 1, idr, sizeof idr);
    (void)oipc_rtp_input(rtp, pkt, n);
    st->boot_h264 = 1;
    st->ts_h264 += 3000u;
}

static void rtp_fuzz_boot_h265(struct oipc_rtp *rtp, struct rtp_fuzz_streams *st)
{
    static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x00};
    uint8_t pkt[64];
    size_t n;

    if (st->boot_h265) {
        return;
    }
    n = rtp_pack(pkt, st->seq_h265++, st->ts_h265, 1, idr, sizeof idr);
    (void)oipc_rtp_input(rtp, pkt, n);
    st->boot_h265 = 1;
    st->ts_h265 += 3000u;
}

static void rtp_fuzz_slop_round(struct oipc_rtp *h264, struct oipc_rtp *h265)
{
    uint8_t buf[256];
    size_t len = 1u + (size_t)rnd((uint32_t)sizeof buf);

    fill_bytes(buf, len);
    (void)oipc_rtp_input(h264, buf, len);
    (void)oipc_rtp_input(h265, buf, len);
}

static void rtp_fuzz_structured_round(struct oipc_rtp *h264, struct oipc_rtp *h265,
                                      struct rtp_fuzz_streams *st, unsigned round)
{
    uint8_t pkt[512];
    uint8_t pay[384];
    size_t n;
    unsigned mode = rnd(10u);

    if ((round & 0x1fu) == 0u && round != 0u) {
        oipc_rtp_flush(h264);
        oipc_rtp_flush(h265);
        oipc_rtp_reset(h264);
        oipc_rtp_reset(h265);
        st->boot_h264 = 0;
        st->boot_h265 = 0;
        st->ts_h264 = 50000u + round * 97u;
        st->ts_h265 = 150000u + round * 97u;
    }
    rtp_fuzz_boot_h264(h264, st);
    rtp_fuzz_boot_h265(h265, st);

    switch (mode) {
    case 0: {
        uint8_t pay0[] = {0x7c, 0x85, 0x65, 0xaa, 0xbb};
        uint8_t pay1[] = {0x7c, 0x05, 0xee, 0xff};
        uint8_t pay2[] = {0x7c, 0x45, 0xcc, 0xdd};
        uint16_t seq0 = st->seq_h264;
        uint32_t ts = st->ts_h264;
        int three_part = (rnd(5u) == 0u);
        int drop_start = (!three_part && rnd(13u) == 0u);

        if (rnd(7u) == 0u) {
            pay0[1] ^= (uint8_t)(1u + rnd(15u));
        }
        if (rnd(7u) == 0u) {
            pay2[1] ^= (uint8_t)(1u + rnd(15u));
        }
        if (!drop_start) {
            n = rtp_pack(pkt, seq0, ts, 0, pay0, sizeof pay0);
            (void)oipc_rtp_input(h264, pkt, n);
        }
        if (three_part) {
            n = rtp_pack(pkt, seq0 + 1u, ts, 0, pay1, sizeof pay1);
            (void)oipc_rtp_input(h264, pkt, n);
            n = rtp_pack(pkt, seq0 + 2u, ts, 1, pay2, sizeof pay2);
            (void)oipc_rtp_input(h264, pkt, n);
            st->seq_h264 = seq0 + 3u;
        } else {
            n = rtp_pack(pkt, seq0 + 1u, ts, 1, pay2, sizeof pay2);
            (void)oipc_rtp_input(h264, pkt, n);
            st->seq_h264 = seq0 + 2u;
        }
        st->ts_h264 += 3000u;
        break;
    }
    case 1: {
        static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x1f};
        static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
        static const uint8_t idr[] = {0x65, 0x01, 0x02};
        size_t off = 1;

        pay[0] = 0x78;
        pay[off++] = 0;
        pay[off++] = (uint8_t)sizeof sps;
        memcpy(pay + off, sps, sizeof sps);
        off += sizeof sps;
        pay[off++] = 0;
        pay[off++] = (uint8_t)sizeof pps;
        memcpy(pay + off, pps, sizeof pps);
        off += sizeof pps;
        pay[off++] = 0;
        pay[off++] = (uint8_t)sizeof idr;
        memcpy(pay + off, idr, sizeof idr);
        off += sizeof idr;
        if (rnd(8u) == 0u) {
            pay[2] ^= (uint8_t)(1u + rnd(7u));
            pay[3] ^= (uint8_t)(1u + rnd(31u));
        }
        if (rnd(9u) == 0u && off > 8u) {
            pay[6] ^= (uint8_t)(1u + rnd(7u));
            pay[7] ^= (uint8_t)(1u + rnd(31u));
        }
        n = rtp_pack(pkt, st->seq_h264++, st->ts_h264, 1, pay, off);
        (void)oipc_rtp_input(h264, pkt, n);
        st->ts_h264 += 3000u;
        break;
    }
    case 2: {
        static const uint8_t nal0[] = {0x40, 0x01, 0x0c};
        static const uint8_t nal1[] = {0x42, 0x01, 0x01};
        size_t off = 0;

        pay[off++] = 0x60;
        pay[off++] = 0x01;
        pay[off++] = 0;
        pay[off++] = (uint8_t)sizeof nal0;
        memcpy(pay + off, nal0, sizeof nal0);
        off += sizeof nal0;
        pay[off++] = 0;
        pay[off++] = (uint8_t)sizeof nal1;
        memcpy(pay + off, nal1, sizeof nal1);
        off += sizeof nal1;
        if (rnd(9u) == 0u) {
            pay[3] ^= (uint8_t)(1u + rnd(31u));
        }
        if (rnd(10u) == 0u) {
            pay[8] ^= (uint8_t)(1u + rnd(31u));
        }
        n = rtp_pack(pkt, st->seq_h265++, st->ts_h265, 1, pay, off);
        (void)oipc_rtp_input(h265, pkt, n);
        st->ts_h265 += 3000u;
        break;
    }
    case 3: {
        uint8_t pay0[] = {0x62, 0x01, 0x93, 0xaa, 0xbb};
        uint8_t pay1[] = {0x62, 0x01, 0x13, 0xdd};
        uint8_t pay2[] = {0x62, 0x01, 0x53, 0xcc};
        uint16_t seq0 = st->seq_h265;
        uint32_t ts = st->ts_h265;
        int three_part = (rnd(5u) == 0u);
        int drop_start = (!three_part && rnd(13u) == 0u);

        if (rnd(7u) == 0u) {
            pay0[2] ^= (uint8_t)(0x40u | rnd(15u));
        }
        if (rnd(7u) == 0u) {
            pay2[2] ^= (uint8_t)(0x40u | rnd(15u));
        }
        if (!drop_start) {
            n = rtp_pack(pkt, seq0, ts, 0, pay0, sizeof pay0);
            (void)oipc_rtp_input(h265, pkt, n);
        }
        if (three_part) {
            n = rtp_pack(pkt, seq0 + 1u, ts, 0, pay1, sizeof pay1);
            (void)oipc_rtp_input(h265, pkt, n);
            n = rtp_pack(pkt, seq0 + 2u, ts, 1, pay2, sizeof pay2);
            (void)oipc_rtp_input(h265, pkt, n);
            st->seq_h265 = seq0 + 3u;
        } else {
            n = rtp_pack(pkt, seq0 + 1u, ts, 1, pay2, sizeof pay2);
            (void)oipc_rtp_input(h265, pkt, n);
            st->seq_h265 = seq0 + 2u;
        }
        st->ts_h265 += 3000u;
        break;
    }
    case 4: {
        const uint8_t slice[] = {0x41, 0x9a, 0x12};
        uint32_t ts = st->ts_h264;
        uint16_t seq = st->seq_h264;

        for (unsigned pi = 0; pi < 1u + rnd(3u); pi++) {
            n = rtp_pack(pkt, seq++, ts, (pi == 2u) ? 1 : 0, slice, sizeof slice);
            (void)oipc_rtp_input(h264, pkt, n);
        }
        st->seq_h264 = seq;
        st->ts_h264 = ts + 3000u;
        break;
    }
    case 5: {
        const uint8_t slice[] = {0x41, 0xab, 0xcd};
        uint32_t ts = st->ts_h264;
        uint16_t seq = st->seq_h264;

        n = rtp_pack(pkt, seq + 2u, ts, 1, slice, sizeof slice);
        (void)oipc_rtp_input(h264, pkt, n);
        n = rtp_pack(pkt, seq, ts, 0, slice, sizeof slice);
        (void)oipc_rtp_input(h264, pkt, n);
        n = rtp_pack(pkt, seq + 1u, ts, 0, slice, sizeof slice);
        (void)oipc_rtp_input(h264, pkt, n);
        st->seq_h264 = seq + 3u;
        st->ts_h264 = ts + 3000u;
        break;
    }
    default:
        if (rnd(3u) == 0u) {
            rtp_fuzz_slop_round(h264, h265);
        } else {
            const uint8_t nal[] = {0x41, 0x11, 0x22};
            n = rtp_pack(pkt, st->seq_h264++, st->ts_h264, 1, nal, sizeof nal);
            (void)oipc_rtp_input(h264, pkt, n);
            st->ts_h264 += 3000u;
        }
        break;
    }
    if ((round & 0x3fu) == 0u) {
        oipc_rtp_flush(h264);
        oipc_rtp_flush(h265);
    }
}

static void fuzz_rtp_round(struct oipc_rtp *h264, struct oipc_rtp *h265, struct rtp_fuzz_streams *st,
                           unsigned round)
{
    rtp_fuzz_structured_round(h264, h265, st, round);
}

static void scenario_rtp_h264_idr(struct oipc_rtp *rtp)
{
    const uint8_t idr[] = {0x65, 0x88, 0xaa};
    uint8_t pkt[64];
    uint8_t exp[32];
    size_t el;

    g_au_case = "rtp_h264_idr";
    au_cap_reset();
    size_t n = rtp_pack(pkt, 1, 1000, 1, idr, sizeof idr);
    assert(oipc_rtp_input(rtp, pkt, n) == 0);
    oipc_rtp_flush(rtp);
    el = annexb_append(exp, 0, idr, sizeof idr);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 1);
}

static void scenario_rtp_h264_stap(struct oipc_rtp *rtp)
{
    g_au_case = "rtp_h264_stap";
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
    uint8_t exp[128];
    size_t el = 0;

    au_cap_reset();
    size_t n = rtp_pack(pkt, 1, 1500, 1, stap, off);
    assert(oipc_rtp_input(rtp, pkt, n) == 0);
    oipc_rtp_flush(rtp);
    el = annexb_append(exp, el, sps, sizeof sps);
    el = annexb_append(exp, el, pps, sizeof pps);
    el = annexb_append(exp, el, idr, sizeof idr);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 1);
}

static void scenario_rtp_h264_fu(struct oipc_rtp *rtp)
{
    uint8_t pay0[] = {0x7c, 0x85, 0x88, 0xaa, 0xbb};
    uint8_t pay1[] = {0x7c, 0x45, 0xcc};
    uint8_t pkt0[64];
    uint8_t pkt1[64];
    /* Fresh seq base so both FU fragments are processed (no reorder gap / frame_gap skip). */
    uint8_t exp[32];
    static const uint8_t nal[] = {0x65, 0x88, 0xaa, 0xbb, 0xcc};
    size_t el;

    g_au_case = "rtp_h264_fu";
    au_cap_reset();
    oipc_rtp_reset(rtp);
    size_t n0 = rtp_pack(pkt0, 1, 2000, 0, pay0, sizeof pay0);
    size_t n1 = rtp_pack(pkt1, 2, 2000, 1, pay1, sizeof pay1);
    assert(oipc_rtp_input(rtp, pkt0, n0) == 0);
    assert(oipc_rtp_input(rtp, pkt1, n1) == 0);
    oipc_rtp_flush(rtp);
    el = annexb_append(exp, 0, nal, sizeof nal);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 1);
}

static void scenario_rtp_h265_idr(struct oipc_rtp *h265)
{
    const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x00};
    uint8_t pkt[64];
    uint8_t exp[32];
    size_t el;

    g_au_case = "rtp_h265_idr";
    au_cap_reset();
    oipc_rtp_reset(h265);
    size_t n = rtp_pack(pkt, 1, 3000, 1, idr, sizeof idr);
    assert(oipc_rtp_input(h265, pkt, n) == 0);
    oipc_rtp_flush(h265);
    el = annexb_append(exp, 0, idr, sizeof idr);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 1);
}

static void scenario_rtp_h265_single(struct oipc_rtp *h265)
{
    static const uint8_t idr_boot[] = {0x26, 0x01, 0xaf, 0x00};
    const uint8_t nal[] = {0x40, 0x01, 0x0c};
    uint8_t pkt[64];
    uint8_t exp[32];
    size_t el;

    g_au_case = "rtp_h265_single";
    oipc_rtp_reset(h265);
    size_t n_boot = rtp_pack(pkt, 1, 3049, 1, idr_boot, sizeof idr_boot);
    assert(oipc_rtp_input(h265, pkt, n_boot) == 0);
    au_cap_reset();
    size_t n = rtp_pack(pkt, 2, 3050, 1, nal, sizeof nal);
    assert(oipc_rtp_input(h265, pkt, n) == 0);
    oipc_rtp_flush(h265);
    el = annexb_append(exp, 0, nal, sizeof nal);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 0);
}

static void scenario_rtp_h265_ap(struct oipc_rtp *h265)
{
    static const uint8_t idr_boot[] = {0x26, 0x01, 0xaf, 0x00};
    uint8_t ap[32];
    size_t off = 0;
    static const uint8_t nal0[] = {0x40, 0x01, 0x0c};
    static const uint8_t nal1[] = {0x42, 0x01, 0x01};

    uint8_t pkt[64];
    uint8_t exp[64];
    size_t el = 0;

    g_au_case = "rtp_h265_ap";
    oipc_rtp_reset(h265);
    size_t n_boot = rtp_pack(pkt, 1, 3055, 1, idr_boot, sizeof idr_boot);
    assert(oipc_rtp_input(h265, pkt, n_boot) == 0);

    au_cap_reset();
    ap[off++] = 0x60;
    ap[off++] = 0x01;
    ap[off++] = 0;
    ap[off++] = (uint8_t)sizeof nal0;
    memcpy(ap + off, nal0, sizeof nal0);
    off += sizeof nal0;
    ap[off++] = 0;
    ap[off++] = (uint8_t)sizeof nal1;
    memcpy(ap + off, nal1, sizeof nal1);
    off += sizeof nal1;
    size_t n = rtp_pack(pkt, 2, 3060, 1, ap, off);
    assert(oipc_rtp_input(h265, pkt, n) == 0);
    oipc_rtp_flush(h265);
    el = annexb_append(exp, el, nal0, sizeof nal0);
    el = annexb_append(exp, el, nal1, sizeof nal1);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 0);
}

static void scenario_rtp_h265_fu(struct oipc_rtp *h265)
{
    uint8_t pay0[] = {0x62, 0x01, 0x93, 0xaa, 0xbb};
    uint8_t pay1[] = {0x62, 0x01, 0x53, 0xcc};
    uint8_t pkt0[64];
    uint8_t pkt1[64];
    uint8_t exp[32];
    static const uint8_t nal[] = {0x26, 0x01, 0xaa, 0xbb, 0xcc};
    size_t el;

    g_au_case = "rtp_h265_fu";
    au_cap_reset();
    oipc_rtp_reset(h265);
    size_t n0 = rtp_pack(pkt0, 1, 3100, 0, pay0, sizeof pay0);
    size_t n1 = rtp_pack(pkt1, 2, 3100, 1, pay1, sizeof pay1);
    assert(oipc_rtp_input(h265, pkt0, n0) == 0);
    assert(oipc_rtp_input(h265, pkt1, n1) == 0);
    oipc_rtp_flush(h265);
    el = annexb_append(exp, 0, nal, sizeof nal);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 1);
}

static void scenario_rtp_reorder(struct oipc_rtp *rtp)
{
    static const uint8_t idr[] = {0x65, 0x88, 0xaa};
    const uint8_t p_seq2[] = {0x41, 0x9a, 0x12};
    const uint8_t p_seq3[] = {0x41, 0x9a, 0x23};
    const uint8_t p_seq4[] = {0x41, 0x9a, 0x34};
    uint8_t pkt_key[64];
    uint8_t pkt1[64];
    uint8_t pkt2[64];
    uint8_t pkt0[64];
    uint8_t exp_key[32];
    uint8_t exp_p[64];
    size_t el_key;
    size_t el_p = 0;

    g_au_case = "rtp_reorder";
    au_cap_reset();
    oipc_rtp_reset(rtp);
    size_t nk = rtp_pack(pkt_key, 1, 4000, 1, idr, sizeof idr);
    assert(oipc_rtp_input(rtp, pkt_key, nk) == 0);
    size_t n1 = rtp_pack(pkt1, 2, 4010, 0, p_seq2, sizeof p_seq2);
    size_t n2 = rtp_pack(pkt2, 4, 4010, 1, p_seq4, sizeof p_seq4);
    size_t n0 = rtp_pack(pkt0, 3, 4010, 0, p_seq3, sizeof p_seq3);
    assert(oipc_rtp_input(rtp, pkt1, n1) == 0);
    assert(oipc_rtp_input(rtp, pkt2, n2) == 0);
    assert(oipc_rtp_input(rtp, pkt0, n0) == 0);
    oipc_rtp_flush(rtp);
    el_key = annexb_append(exp_key, 0, idr, sizeof idr);
    el_p = annexb_append(exp_p, el_p, p_seq2, sizeof p_seq2);
    el_p = annexb_append(exp_p, el_p, p_seq3, sizeof p_seq3);
    el_p = annexb_append(exp_p, el_p, p_seq4, sizeof p_seq4);
    assert(g_au_cap.n == 2);
    au_cap_expect(0, exp_key, el_key, 1);
    au_cap_expect(1, exp_p, el_p, 0);
}

static void scenario_rtp_reset_keeps_ps(struct oipc_rtp *rtp)
{
    static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x1f};
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t idr[] = {0x65, 0x88, 0xaa, 0xbb};
    uint8_t stap[64];
    uint8_t pkt[128];
    uint8_t exp[128];
    size_t off = 1;
    size_t el = 0;

    g_au_case = "rtp_reset_keeps_ps";
    oipc_rtp_reset(rtp);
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
    {
        size_t n = rtp_pack(pkt, 11, 5000, 1, stap, off);

        assert(oipc_rtp_input(rtp, pkt, n) == 0);
    }
    oipc_rtp_reset(rtp);

    au_cap_reset();
    {
        size_t n = rtp_pack(pkt, 12, 5010, 1, idr, sizeof idr);

        assert(oipc_rtp_input(rtp, pkt, n) == 0);
    }
    oipc_rtp_flush(rtp);
    el = annexb_append(exp, el, sps, sizeof sps);
    el = annexb_append(exp, el, pps, sizeof pps);
    el = annexb_append(exp, el, idr, sizeof idr);
    assert(g_au_cap.n == 1);
    au_cap_expect(0, exp, el, 1);
}

static struct oipc_rtp *rtp_new(enum oipc_rtp_codec codec)
{
    struct oipc_rtp *rtp = oipc_rtp_create(&(struct oipc_rtp_cfg){
        .codec = codec,
        .on_access_unit = on_au,
        .reorder_depth = 64,
    });

    assert(rtp);
    return rtp;
}

static int run_corpus(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "oipc_fuzz: corpus open failed: %s\n", path);
        return -1;
    }
    uint8_t magic[4];
    if (fread(magic, 1, 4, f) != 4) {
        fclose(f);
        fprintf(stderr, "oipc_fuzz: corpus header truncated\n");
        return -1;
    }
    uint32_t m = (uint32_t)magic[0] << 24 | (uint32_t)magic[1] << 16 | (uint32_t)magic[2] << 8 |
                 (uint32_t)magic[3];
    if (m != CORPUS_MAGIC) {
        fclose(f);
        fprintf(stderr, "oipc_fuzz: corpus bad magic\n");
        return -1;
    }
    uint8_t hdr[8];
    if (fread(hdr, 1, 8, f) != 8) {
        fclose(f);
        fprintf(stderr, "oipc_fuzz: corpus count truncated\n");
        return -1;
    }
    uint32_t n_chunks = (uint32_t)hdr[4] << 24 | (uint32_t)hdr[5] << 16 | (uint32_t)hdr[6] << 8 |
                        (uint32_t)hdr[7];
    for (uint32_t i = 0; i < n_chunks; i++) {
        uint8_t lh[4];
        if (fread(lh, 1, 4, f) != 4) {
            fclose(f);
            fprintf(stderr, "oipc_fuzz: corpus chunk length truncated\n");
            return -1;
        }
        uint32_t len =
            (uint32_t)lh[0] << 24 | (uint32_t)lh[1] << 16 | (uint32_t)lh[2] << 8 | (uint32_t)lh[3];
        if (len > 1u << 20) {
            fclose(f);
            fprintf(stderr, "oipc_fuzz: corpus chunk too large\n");
            return -1;
        }
        uint8_t *blob = exact_buf(len);
        if (fread(blob, 1, len, f) != len) {
            free(blob);
            fclose(f);
            fprintf(stderr, "oipc_fuzz: corpus chunk body truncated\n");
            return -1;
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
    return 0;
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
    NEED_X(data_ring_gap);
    NEED_X(data_ring_overflow);
    NEED_X(data_ring_evict);
    NEED_X(data_emit);
    NEED_X(data_block_done);
    NEED_X(data_fec_apply);
    NEED_X(flush_timeout);

    NEED_T(input_malformed);
    NEED_T(input_ok);
    NEED_T(h264_single);
    NEED_T(h264_stap);
    NEED_T(h264_fu);
    NEED_T(h265_single);
    NEED_T(h265_ap);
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

static void run_scripted(const char *keypath, const unsigned char *pk_rx,
                         const unsigned char *sk_tx, const unsigned char *sk_rx,
                         const unsigned char *pk_tx)
{
    unsigned char session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    const uint32_t rx_ch_valid = oipc_channel_id(0x12u, 0x34u);
    const uint32_t rx_ch_reg = oipc_channel_id(0x56u, 0x78u);

    seed_session_key(session_key, 0x9e3779b9u ^ 0xfeedbeefu);
    fuzz_wire_branches();
    fuzz_wire_valid_frame();
    scenario_rx_valid(keypath, rx_ch_valid, pk_rx, sk_tx, sk_rx, pk_tx, session_key);
    scenario_rx_forged_sessions(keypath, rx_ch_valid, pk_rx, sk_tx, sk_rx, pk_tx, session_key);
    scenario_rx_fec_loss(keypath, rx_ch_valid, pk_rx, sk_tx, sk_rx, pk_tx, session_key);
    scenario_rx_fec_mixed_payload(keypath, rx_ch_valid, pk_rx, sk_tx, sk_rx, pk_tx, session_key);
    scenario_rx_recovered_oversize_drop(keypath, rx_ch_valid, pk_rx, sk_tx, sk_rx, pk_tx, session_key);
    regression_rx_short_packet_size(keypath, rx_ch_reg, pk_rx, sk_tx, sk_rx, pk_tx, session_key);

    {
        struct oipc_rtp *h264 = rtp_new(OIPC_RTP_H264);

        scenario_rtp_h264_idr(h264);
        scenario_rtp_h264_stap(h264);
        oipc_rtp_destroy(h264);

        h264 = rtp_new(OIPC_RTP_H264);
        scenario_rtp_h264_fu(h264);
        scenario_rtp_reorder(h264);
        scenario_rtp_reset_keeps_ps(h264);
        oipc_rtp_destroy(h264);
    }
    {
        struct oipc_rtp *h265 = rtp_new(OIPC_RTP_H265);
        scenario_rtp_h265_idr(h265);
        oipc_rtp_destroy(h265);
    }
    {
        struct oipc_rtp *h265 = rtp_new(OIPC_RTP_H265);
        scenario_rtp_h265_single(h265);
        oipc_rtp_destroy(h265);
    }
    {
        struct oipc_rtp *h265 = rtp_new(OIPC_RTP_H265);
        scenario_rtp_h265_ap(h265);
        oipc_rtp_destroy(h265);
    }
    {
        struct oipc_rtp *h265 = rtp_new(OIPC_RTP_H265);
        scenario_rtp_h265_fu(h265);
        oipc_rtp_destroy(h265);
    }
}

static void run_fuzz_seed(uint32_t seed, unsigned rounds, const char *keypath, uint32_t rx_ch_fuzz,
                          const unsigned char *pk_rx, const unsigned char *sk_tx,
                          const unsigned char *sk_rx, const unsigned char *pk_tx,
                          struct oipc_rtp *h264, struct oipc_rtp *h265)
{
    unsigned char session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    struct rtp_fuzz_streams rtp_st;

    g_rng = seed;
    seed_session_key(session_key, seed ^ 0xfeedbeefu);

    assert(write_keypair_file(keypath, sk_rx, pk_tx) == 0);
    oipc_rx *rx_fuzz = oipc_rx_create(keypath, 0, rx_ch_fuzz, "127.0.0.1", 15603);
    assert(rx_fuzz);
    oipc_rx_set_block_timeout(rx_fuzz, 3);

    uint8_t fuzz_pkt[OIPC_FUZZ_MAX_PKT];
    uint8_t oversize_pkt[OIPC_FUZZ_MAX_PKT + 64u];
    struct fuzz_rx_ctx fuzz_ctx;
    memset(&fuzz_ctx, 0, sizeof fuzz_ctx);
    fuzz_ctx.next_block = 100 + (uint64_t)(seed & 0xffu);
    fuzz_ctx.epoch = 1;
    fuzz_ctx.fec_k = RX_FEC_K;
    fuzz_ctx.fec_n = RX_FEC_N;
    memcpy(fuzz_ctx.session_key, session_key, sizeof fuzz_ctx.session_key);

    rx_feed(rx_fuzz, fuzz_pkt, 0);
    memset(oversize_pkt, 0x5a, sizeof oversize_pkt);
    rx_feed(rx_fuzz, oversize_pkt, sizeof oversize_pkt);
    fuzz_pkt[0] = OIPC_WFB_PACKET_SESSION;
    fill_bytes(fuzz_pkt + 1, 80);
    rx_feed(rx_fuzz, fuzz_pkt, 90);
    size_t fuzz_slen =
        pack_session(fuzz_pkt, pk_rx, sk_tx, fuzz_ctx.epoch, rx_ch_fuzz, fuzz_ctx.session_key,
                     fuzz_ctx.fec_k, fuzz_ctx.fec_n, OIPC_WFB_FEC_VDM_RS);
    rx_feed(rx_fuzz, fuzz_pkt, fuzz_slen);
    script_rx_fuzz_deep_paths(rx_fuzz, &fuzz_ctx, fuzz_pkt, pk_rx, sk_tx, rx_ch_fuzz);

    memset(&rtp_st, 0, sizeof rtp_st);
    rtp_st.seq_h264 = (uint16_t)(2000u + (seed & 0xffu));
    rtp_st.seq_h265 = (uint16_t)(6000u + (seed & 0xffu));
    rtp_st.ts_h264 = 80000u + seed;
    rtp_st.ts_h265 = 200000u + seed;

    oipc_rtp_reset(h264);
    oipc_rtp_reset(h265);

    oipc_rx_fuzz_hit rx_before = *oipc_rx_fuzz_hits();
    oipc_rtp_fuzz_hit rtp_before = *oipc_rtp_fuzz_hits();

    for (unsigned r = 0; r < rounds; r++) {
        if ((r & 3u) == 0u) {
            fuzz_wire_slop(r + seed);
        }
        oipc_rx_set_early(rx_fuzz, (int)(r >> 2 & 1u));
        fuzz_rx_round(rx_fuzz, &fuzz_ctx, fuzz_pkt, pk_rx, sk_tx, rx_ch_fuzz);
        fuzz_rtp_round(h264, h265, &rtp_st, r);
    }

    assert_fuzz_rx_phase(&rx_before, rounds);
    assert_fuzz_rtp_phase(&rtp_before);
    script_rx_fuzz_tail_probes(rx_fuzz, &fuzz_ctx, fuzz_pkt, pk_rx, sk_tx, rx_ch_fuzz);
    oipc_rx_flush(rx_fuzz);
    oipc_rx_destroy(rx_fuzz);
}

int main(int argc, char **argv)
{
    alarm(OIPC_FUZZ_ALARM_SEC);
    signal(SIGALRM, fuzz_alarm_handler);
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
    seed_keypair(pk_tx, sk_tx, 0x11111111u);
    seed_keypair(pk_rx, sk_rx, 0x22222222u);

    const uint32_t rx_ch_fuzz = oipc_channel_id(0x9au, 0xbcu);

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

    g_au_sink = 0;
    oipc_fuzz_hit_reset();
    run_scripted(keypath, pk_rx, sk_tx, sk_rx, pk_tx);

    static const uint32_t seeds[SEEDS] = {0x9e3779b9u, 0xc0ffee00u, 0x243f6a88u};
    for (int s = 0; s < SEEDS; s++) {
        run_fuzz_seed(seeds[s], rounds, keypath, rx_ch_fuzz, pk_rx, sk_tx, sk_rx, pk_tx, h264, h265);
    }

    if (corpus) {
        assert(run_corpus(corpus) == 0);
    }

    oipc_rtp_flush(h264);
    oipc_rtp_flush(h265);
    oipc_rtp_destroy(h264);
    oipc_rtp_destroy(h265);

    assert_hits();
    printf("oipc_fuzz: ok (%u rounds x %d seeds)\n", rounds, SEEDS);
    return 0;
}