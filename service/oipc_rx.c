/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Copyright (C) 2017 - 2026 Vasily Evseenko <svpcom@p2ptech.org>
 *
 * wfb-ng aggregator receive path for OpenIPC goggles. Derived from
 * third_party/wfb-ng/src/rx.cpp (Aggregator, AggregatorUDPv4, network_loop).
 */
#define _GNU_SOURCE
#include "oipc_rx.h"
#include "oipc_crypto.h"
#include "oipc_fuzz.h"

#include "zfex.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

#define OIPC_RX_RING_SIZE 40
#define OIPC_IEEE80211_HDR_SZ 24u
#define OIPC_MAX_BLOCK_IDX ((UINT64_C(1) << 55) - UINT64_C(1))
#define OIPC_MAX_FEC_PAYLOAD \
    (OIPC_WIFI_MTU - OIPC_IEEE80211_HDR_SZ - oipc_wblock_hdr_wire_size() - \
     OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES)
#define OIPC_MAX_FORWARDER_PACKET (OIPC_WIFI_MTU - OIPC_IEEE80211_HDR_SZ)
#define OIPC_MAX_PAYLOAD_SIZE \
    (OIPC_MAX_FEC_PAYLOAD - oipc_wpacket_hdr_wire_size())
#define OIPC_MAX_SESSION_PACKET (OIPC_WIFI_MTU - OIPC_IEEE80211_HDR_SZ)
#define OIPC_SESSION_PLAIN_MAX \
    (OIPC_MAX_SESSION_PACKET - OIPC_CRYPTO_BOX_MACBYTES - oipc_wsession_hdr_wire_size())
#define OIPC_WRXFWD_WIRE_SIZE \
    (1u + OIPC_RX_ANT_MAX + OIPC_RX_ANT_MAX + OIPC_RX_ANT_MAX + 2u + 1u + 1u)

#ifdef OIPC_FUZZ_COUNTERS
#define RX_HIT(F) (oipc_rx_fuzz_mut()->F++)
#else
#define RX_HIT(F) ((void)0)
#endif

static int mod_n(int x, int base)
{
    return (base + (x % base)) % base;
}

/* How often oipc_view is told again how large a repair block is */
#define OIPC_RX_TELL_K_MS 250u

static uint64_t time_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

typedef struct {
    uint64_t block_idx;
    uint8_t **fragments;
    size_t *fragment_map;
    uint8_t *handed_on; /* this fragment was, already */
    uint8_t fragment_to_send_idx;
    uint8_t has_fragments;
    uint64_t alloc_ts;
} oipc_rx_ring_item;

typedef struct oipc_rx {
    uint8_t box_key[OIPC_CRYPTO_BOX_BEFORENMBYTES]; /* of both keys, for all session packets */
    uint8_t session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    uint8_t session_packet[OIPC_MAX_SESSION_PACKET];
    size_t session_packet_len;

    fec_t *fec_p;
    int fec_k;
    int fec_n;

    uint64_t seq;
    oipc_rx_ring_item rx_ring[OIPC_RX_RING_SIZE];
    int rx_ring_front;
    int rx_ring_alloc;
    uint64_t last_known_block;
    int block_timeout_ms;
    int told_k;       /* what tell_fec_k() told last; 0: nothing since the session began */
    uint64_t told_ms; /* and when */
    bool early; /* hand all packets on as they come, also those behind a hole, not only those of strips */

    uint64_t epoch;
    uint32_t channel_id;

    int out_sock;
    struct sockaddr_in out_addr;

    /* What came in, for the line in the log. */
    struct {
        unsigned long long packets;
        unsigned long long sessions;       /* accepted, repeated ones too */
        unsigned long long sessions_bad;   /* not opened by the key, or of another link */
        unsigned long long undecryptable;  /* data without a session, or that its key does not open */
        unsigned long long repaired;       /* by error correction */
        unsigned long long sent;
    } seen;
} oipc_rx;

static void send_to_socket(oipc_rx *rx, const uint8_t *payload, uint16_t packet_size)
{
    ssize_t rc;

    rc = sendto(rx->out_sock, payload, packet_size, MSG_DONTWAIT, (struct sockaddr *)&rx->out_addr,
                sizeof(rx->out_addr));
    (void)rc;
}

static void emit_fec_fragment(oipc_rx *rx, int ring_idx, int fragment_idx)
{
    oipc_rx_ring_item *ring = &rx->rx_ring[ring_idx];
    oipc_wpacket_hdr phdr;
    const uint8_t *packet_raw = ring->fragments[fragment_idx];
    uint8_t *payload;
    uint16_t packet_size;
    uint64_t packet_seq;
    size_t avail;
    oipc_wire_status st;

    avail = ring->fragment_map[fragment_idx];
    if (avail < oipc_wpacket_hdr_wire_size()) {
        return;
    }
    st = oipc_wpacket_hdr_decode(packet_raw, avail, &phdr);
    if (st != OIPC_WIRE_OK) {
        return;
    }
    payload = (uint8_t *)(packet_raw + oipc_wpacket_hdr_wire_size());
    packet_size = phdr.packet_size;
    packet_seq = ring->block_idx * (uint64_t)rx->fec_k + (uint64_t)fragment_idx;
    rx->seq = packet_seq;

    if (packet_size > OIPC_MAX_PAYLOAD_SIZE) {
        return;
    }
    /* Drop undersized fragments: upstream forwarded packet_size bytes anyway. */
    if ((size_t)oipc_wpacket_hdr_wire_size() + (size_t)packet_size > avail) {
        return;
    }
    if ((phdr.flags & OIPC_WFB_PACKET_FEC_ONLY) == 0) {
        send_to_socket(rx, payload, packet_size);
        rx->seen.sent++;
        RX_HIT(data_emit);
    }
}

/*
 * An RTP packet of a picture in strips: it has the header extension of docs/strips.md, and that says that there are more strips than one.
 * The receiver puts each strip together by itself, and decodes it while others are still missing packets. Whole pictures gain nothing.
 */
static bool carries_strip(const oipc_rx *rx, int ring_idx, int fragment_idx)
{
    const oipc_rx_ring_item *ring = &rx->rx_ring[ring_idx];
    const uint8_t *p = ring->fragments[fragment_idx] + oipc_wpacket_hdr_wire_size();
    oipc_wpacket_hdr phdr;
    size_t at;

    if (oipc_wpacket_hdr_decode(ring->fragments[fragment_idx], ring->fragment_map[fragment_idx], &phdr) != OIPC_WIRE_OK ||
        phdr.packet_size < 12u || (p[0] & 0xd0u) != 0x90u) { /* version 2, with an extension */
        return false;
    }
    at = 12u + 4u * (size_t)(p[0] & 15u);
    /* "QS", four words; version 1 in the high bits, and how many strips */
    return phdr.packet_size >= at + 20u && p[at] == 0x51u && p[at + 1u] == 0x53u && p[at + 2u] == 0u && p[at + 3u] == 4u &&
           p[at + 4u] >= 0x12u && p[at + 4u] <= 0x14u;
}

/*
 * Tells the receiver how many data packets a repair block has, which only the session packet says and which an air unit changes in
 * flight: a strip waits for the repair of the one before it so long and no longer. Eight bytes, "OIPCFEC" and the number. Their first two bits are
 * RTP version 1, so any receiver of RTP drops them. Only in front of packets of strips: whole pictures come in order, nobody waits
 * there, and what goes out stays what wfb_rx gives. Again now and then, for a receiver that was started later.
 */
static void tell_fec_k(oipc_rx *rx)
{
    const uint64_t now = time_ms();
    uint8_t told[8] = {'O', 'I', 'P', 'C', 'F', 'E', 'C', 0};

    if (rx->told_k == rx->fec_k && now - rx->told_ms < OIPC_RX_TELL_K_MS) {
        return;
    }
    told[7] = (uint8_t)rx->fec_k;
    send_to_socket(rx, told, sizeof(told));
    rx->told_k = rx->fec_k;
    rx->told_ms = now;
}

static void emit_once(oipc_rx *rx, int ring_idx, int fragment_idx)
{
    oipc_rx_ring_item *ring = &rx->rx_ring[ring_idx];

    if (!ring->handed_on[fragment_idx]) {
        ring->handed_on[fragment_idx] = 1;
        emit_fec_fragment(rx, ring_idx, fragment_idx);
    }
}

static void apply_fec(oipc_rx *rx, int ring_idx)
{
    unsigned index[256];
    uint8_t *in_blocks[256];
    uint8_t *out_blocks[256];
    int repaired_idx[256];
    int j = rx->fec_k;
    int ob_idx = 0;
    int repaired_count = 0;
    size_t max_frag = 0;
    size_t block_sz;
    oipc_rx_ring_item *ring = &rx->rx_ring[ring_idx];
    int i;

    for (i = 0; i < rx->fec_k; i++) {
        if (ring->fragment_map[i]) {
            in_blocks[i] = ring->fragments[i];
            index[i] = (unsigned)i;
        } else {
            while (j < rx->fec_n && !ring->fragment_map[j]) {
                j++;
            }
            if (j >= rx->fec_n) {
                return;
            }
            in_blocks[i] = ring->fragments[j];
            out_blocks[ob_idx++] = ring->fragments[i];
            repaired_idx[repaired_count++] = i;
            index[i] = (unsigned)j++;
        }
    }

    for (i = 0; i < rx->fec_k; i++) {
        unsigned idx = index[i];

        if (idx < (unsigned)rx->fec_n && ring->fragment_map[idx] > max_frag) {
            max_frag = ring->fragment_map[idx];
        }
    }

    if (max_frag == 0) {
        return;
    }
    block_sz = ZFEX_ROUND_UP_SIMD(max_frag);
    if (fec_decode_simd(rx->fec_p, (const gf **)in_blocks, out_blocks, index, block_sz) !=
        ZFEX_SC_OK) {
        return;
    }
    for (i = 0; i < repaired_count; i++) {
        ring->fragment_map[repaired_idx[i]] = max_frag;
    }
    RX_HIT(data_fec_apply);
    rx->seen.repaired += (unsigned)repaired_count;
}

static void close_block(oipc_rx *rx, int ring_idx)
{
    (void)rx;
    (void)ring_idx;
}

static void deinit_fec(oipc_rx *rx)
{
    int ring_idx;
    int n;

    if (rx->fec_p == NULL) {
        return;
    }
    n = rx->fec_n;
    for (ring_idx = 0; ring_idx < OIPC_RX_RING_SIZE; ring_idx++) {
        oipc_rx_ring_item *item = &rx->rx_ring[ring_idx];
        int i;

        free(item->fragment_map);
        item->fragment_map = NULL;
        free(item->handed_on);
        item->handed_on = NULL;
        if (item->fragments != NULL && n > 0) {
            for (i = 0; i < n; i++) {
                free(item->fragments[i]);
            }
            free(item->fragments);
            item->fragments = NULL;
        }
    }
    fec_free(rx->fec_p);
    rx->fec_p = NULL;
    rx->fec_k = -1;
    rx->fec_n = -1;
}

static int init_fec(oipc_rx *rx, int k, int n)
{
    int ring_idx;

    if (k < 1 || n < 1 || n >= 256 || k > n) {
        return -1;
    }
    rx->fec_k = k;
    rx->fec_n = n;
    if (fec_new((uint16_t)k, (uint16_t)n, &rx->fec_p) != ZFEX_SC_OK) {
        return -1;
    }
    rx->rx_ring_front = 0;
    rx->rx_ring_alloc = 0;
    rx->last_known_block = UINT64_MAX;
    rx->seq = 0;
    rx->told_k = 0;

    for (ring_idx = 0; ring_idx < OIPC_RX_RING_SIZE; ring_idx++) {
        oipc_rx_ring_item *item = &rx->rx_ring[ring_idx];
        int i;

        item->block_idx = 0;
        item->fragment_to_send_idx = 0;
        item->has_fragments = 0;
        item->fragments = calloc((size_t)n, sizeof(uint8_t *));
        item->fragment_map = calloc((size_t)n, sizeof(size_t));
        item->handed_on = calloc((size_t)n, 1);
        if (item->fragments == NULL || item->fragment_map == NULL || item->handed_on == NULL) {
            deinit_fec(rx);
            return -1;
        }
        memset(item->fragment_map, 0, (size_t)n * sizeof(size_t));
        for (i = 0; i < n; i++) {
            void *ptr = NULL;

            if (posix_memalign(&ptr, ZFEX_SIMD_ALIGNMENT, ZFEX_ROUND_UP_SIMD(OIPC_MAX_FEC_PAYLOAD)) !=
                0) {
                deinit_fec(rx);
                return -1;
            }
            item->fragments[i] = (uint8_t *)ptr;
        }
    }
    return 0;
}

static void flush_ring(oipc_rx *rx)
{
    int i = rx->rx_ring_front;
    int c = rx->rx_ring_alloc;

    if (c > 0) {
        RX_HIT(flush_ring);
    }
    while (c > 0) {
        oipc_rx_ring_item *item = &rx->rx_ring[i];
        int f_idx;

        for (f_idx = item->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
            if (item->fragment_map[f_idx]) {
                emit_once(rx, i, f_idx);
            }
        }
        i = mod_n(i + 1, OIPC_RX_RING_SIZE);
        c--;
    }
}

static int rx_ring_push(oipc_rx *rx)
{
    if (rx->rx_ring_alloc < OIPC_RX_RING_SIZE) {
        int idx = mod_n(rx->rx_ring_front + rx->rx_ring_alloc, OIPC_RX_RING_SIZE);

        rx->rx_ring_alloc++;
        return idx;
    }

    {
        oipc_rx_ring_item *front = &rx->rx_ring[rx->rx_ring_front];
        int f_idx;

        RX_HIT(data_ring_evict);
        for (f_idx = front->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
            if (front->fragment_map[f_idx]) {
                emit_once(rx, rx->rx_ring_front, f_idx);
            }
        }
    }
    {
        int ring_idx = rx->rx_ring_front;

        rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
        return ring_idx;
    }
}

static int get_block_ring_idx(oipc_rx *rx, uint64_t block_idx)
{
    int i = rx->rx_ring_front;
    int c = rx->rx_ring_alloc;

    while (c > 0) {
        if (rx->rx_ring[i].block_idx == block_idx) {
            return i;
        }
        i = mod_n(i + 1, OIPC_RX_RING_SIZE);
        c--;
    }

    if (rx->last_known_block != UINT64_MAX && block_idx <= rx->last_known_block) {
        return -1;
    }

    {
        uint64_t gap = rx->last_known_block != UINT64_MAX ? block_idx - rx->last_known_block : 1;
        int new_blocks = (int)(gap < (uint64_t)OIPC_RX_RING_SIZE ? gap : (uint64_t)OIPC_RX_RING_SIZE);
        int ring_idx = -1;
        uint64_t ts = time_ms();
        int n;

        if (gap > 1u) {
            RX_HIT(data_ring_gap);
        }
        if (gap > (uint64_t)OIPC_RX_RING_SIZE) {
            /* fragments lost past ring */
            RX_HIT(data_ring_overflow);
        }
        rx->last_known_block = block_idx;
        for (n = 0; n < new_blocks; n++) {
            ring_idx = rx_ring_push(rx);
            rx->rx_ring[ring_idx].block_idx = block_idx + (uint64_t)n + 1u - (uint64_t)new_blocks;
            rx->rx_ring[ring_idx].fragment_to_send_idx = 0;
            rx->rx_ring[ring_idx].has_fragments = 0;
            rx->rx_ring[ring_idx].alloc_ts = ts;
            memset(rx->rx_ring[ring_idx].fragment_map, 0, (size_t)rx->fec_n * sizeof(size_t));
            memset(rx->rx_ring[ring_idx].handed_on, 0, (size_t)rx->fec_n);
        }
        return ring_idx;
    }
}

static void flush_blocks(oipc_rx *rx)
{
    uint64_t ts = time_ms();

    while (rx->block_timeout_ms > 0 && rx->rx_ring_alloc > 0 &&
           ts >= rx->rx_ring[rx->rx_ring_front].alloc_ts + (uint64_t)rx->block_timeout_ms) {
        oipc_rx_ring_item *front = &rx->rx_ring[rx->rx_ring_front];
        int f_idx;

        for (f_idx = front->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
            if (front->fragment_map[f_idx]) {
                emit_once(rx, rx->rx_ring_front, f_idx);
            }
        }
        close_block(rx, rx->rx_ring_front);
        rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
        rx->rx_ring_alloc--;
        RX_HIT(flush_timeout);
    }
}

static void process_data_packet(oipc_rx *rx, const uint8_t *buf, size_t size, const oipc_wrxfwd *fwd,
                                const struct sockaddr_in *sender)
{
    uint8_t decrypted[OIPC_MAX_FEC_PAYLOAD];
    unsigned long long decrypted_len = 0;
    oipc_wblock_hdr block_hdr;
    oipc_wire_status st;
    uint64_t block_idx;
    uint8_t fragment_idx;
    int ring_idx;
    oipc_rx_ring_item *p;

    (void)fwd;
  (void)sender;

    if (rx->fec_p == NULL) {
        RX_HIT(data_no_fec);
        rx->seen.undecryptable++;
        return;
    }

    st = oipc_wblock_hdr_decode(buf, size, &block_hdr);
    if (st != OIPC_WIRE_OK) {
        RX_HIT(data_bad_hdr);
        return;
    }

    if (oipc_crypto_aead_chacha20poly1305_decrypt(
            decrypted, &decrypted_len, buf + oipc_wblock_hdr_wire_size(),
            (unsigned long long)(size - oipc_wblock_hdr_wire_size()), buf,
            (unsigned long long)oipc_wblock_hdr_wire_size(), buf + 1, rx->session_key) != 0) {
        RX_HIT(data_decrypt_fail);
        rx->seen.undecryptable++;
        return;
    }

    if (decrypted_len == 0 || decrypted_len > OIPC_MAX_FEC_PAYLOAD) {
        RX_HIT(data_bad_plain);
        return;
    }

    block_idx = block_hdr.data_nonce >> 8;
    fragment_idx = (uint8_t)(block_hdr.data_nonce & 0xffu);
    if (block_idx > OIPC_MAX_BLOCK_IDX || fragment_idx >= (uint8_t)rx->fec_n) {
        RX_HIT(data_bad_frag);
        return;
    }
    if (fragment_idx < (uint8_t)rx->fec_k) {
        oipc_wpacket_hdr wph;

        if (decrypted_len < oipc_wpacket_hdr_wire_size()) {
            RX_HIT(data_bad_plain);
            return;
        }
        st = oipc_wpacket_hdr_decode(decrypted, (size_t)decrypted_len, &wph);
        if (st != OIPC_WIRE_OK) {
            RX_HIT(data_bad_plain);
            return;
        }
        if (wph.packet_size > OIPC_MAX_PAYLOAD_SIZE ||
            (size_t)oipc_wpacket_hdr_wire_size() + (size_t)wph.packet_size >
                (size_t)decrypted_len) {
            RX_HIT(data_bad_plain);
            return;
        }
    }

    ring_idx = get_block_ring_idx(rx, block_idx);
    if (ring_idx < 0) {
        return;
    }
    RX_HIT(data_ring);

    p = &rx->rx_ring[ring_idx];
    if (p->fragment_map[fragment_idx]) {
        RX_HIT(data_dup_frag);
        return;
    }

    memset(p->fragments[fragment_idx], 0, OIPC_MAX_FEC_PAYLOAD);
    memcpy(p->fragments[fragment_idx], decrypted, (size_t)decrypted_len);
    p->fragment_map[fragment_idx] = (size_t)decrypted_len;
    p->has_fragments++;

    if (fragment_idx < (uint8_t)rx->fec_k) {
        const bool strip = carries_strip(rx, ring_idx, fragment_idx);

        if (strip) {
            tell_fec_k(rx);
        }
        if (strip || rx->early) {
            emit_once(rx, ring_idx, fragment_idx);
        }
    }

    if (ring_idx == rx->rx_ring_front) {
        while (p->fragment_to_send_idx < (uint8_t)rx->fec_k &&
               p->fragment_map[p->fragment_to_send_idx]) {
            emit_once(rx, ring_idx, p->fragment_to_send_idx);
            p->fragment_to_send_idx++;
        }
        if (p->fragment_to_send_idx == (uint8_t)rx->fec_k) {
            close_block(rx, ring_idx);
            rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
            rx->rx_ring_alloc--;
            RX_HIT(data_block_done);
            return;
        }
    }

    if (p->fragment_to_send_idx < (uint8_t)rx->fec_k && p->has_fragments == (uint8_t)rx->fec_k) {
        int nrm = mod_n(ring_idx - rx->rx_ring_front, OIPC_RX_RING_SIZE);

        while (nrm > 0) {
            oipc_rx_ring_item *front = &rx->rx_ring[rx->rx_ring_front];
            int f_idx;

            for (f_idx = front->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
                if (front->fragment_map[f_idx]) {
                    emit_once(rx, rx->rx_ring_front, f_idx);
                }
            }
            rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
            rx->rx_ring_alloc--;
            nrm--;
        }

        if (rx->rx_ring_alloc <= 0) {
            return;
        }

        {
            int f_idx;

            for (f_idx = p->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
                if (!p->fragment_map[f_idx]) {
                    apply_fec(rx, ring_idx);
                    break;
                }
            }
        }

        while (p->fragment_to_send_idx < (uint8_t)rx->fec_k) {
            if (!p->fragment_map[p->fragment_to_send_idx]) {
                break;
            }
            emit_once(rx, ring_idx, p->fragment_to_send_idx);
            p->fragment_to_send_idx++;
        }
        if (p->fragment_to_send_idx == (uint8_t)rx->fec_k) {
            close_block(rx, ring_idx);
            rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
            rx->rx_ring_alloc--;
            RX_HIT(data_block_done);
        }
    }
}

static int handle_session(oipc_rx *rx, const uint8_t *buf, size_t size)
{
    uint8_t session_tmp[OIPC_SESSION_PLAIN_MAX];
    oipc_wsession_hdr shdr;
    unsigned long long plain_len = 0;
    oipc_wsession_data sdata;
    size_t tags_len = 0;
    oipc_wire_status st;

    if (size < oipc_wsession_hdr_wire_size() + oipc_wsession_data_wire_size() + OIPC_CRYPTO_BOX_MACBYTES ||
        size > OIPC_MAX_SESSION_PACKET) {
        RX_HIT(session_reject);
        return -1;
    }

    st = oipc_wsession_hdr_decode(buf, size, &shdr);
    if (st != OIPC_WIRE_OK || shdr.packet_type != OIPC_WFB_PACKET_SESSION) {
        RX_HIT(session_reject);
        return -1;
    }

    if (rx->session_packet_len == size && memcmp(rx->session_packet, buf, size) == 0) {
        return 0;
    }

    if (oipc_crypto_box_open_easy_afternm(session_tmp, &plain_len,
                                          buf + oipc_wsession_hdr_wire_size(),
                                          (unsigned long long)(size - oipc_wsession_hdr_wire_size()),
                                          shdr.session_nonce, rx->box_key) != 0) {
        RX_HIT(session_decrypt_fail);
        return -1;
    }

    st = oipc_wsession_data_decode(session_tmp, (size_t)plain_len, &sdata, &tags_len);
    if (st != OIPC_WIRE_OK) {
        RX_HIT(session_data_bad);
        return -1;
    }

    if (sdata.epoch < rx->epoch) {
        return -1;
    }
    if (sdata.channel_id != rx->channel_id) {
        return -1;
    }
    if (sdata.fec_type != OIPC_WFB_FEC_VDM_RS || sdata.fec_n < 1 || sdata.fec_k < 1 ||
        sdata.fec_k > sdata.fec_n) {
        return -1;
    }

    if (memcmp(rx->session_key, sdata.session_key, sizeof(rx->session_key)) != 0) {
        rx->epoch = sdata.epoch;
        memcpy(rx->session_key, sdata.session_key, sizeof(rx->session_key));
        if (rx->fec_p != NULL) {
            flush_ring(rx);
            deinit_fec(rx);
        }
        if (init_fec(rx, (int)sdata.fec_k, (int)sdata.fec_n) != 0) {
            return -1;
        }
        RX_HIT(session_fec_init);
    }

    memcpy(rx->session_packet, buf, size);
    rx->session_packet_len = size;
    RX_HIT(session_ok);
    return 0;
}

void oipc_rx_process_packet(oipc_rx *rx, const uint8_t *buf, size_t size, const oipc_wrxfwd *fwd,
                            const struct sockaddr_in *sender)
{
    RX_HIT(entry);
    rx->seen.packets++;
    if (size == 0 || size > OIPC_MAX_FORWARDER_PACKET) {
        RX_HIT(reject_size);
        return;
    }

    switch (buf[0]) {
    case OIPC_WFB_PACKET_DATA:
        if (size < oipc_wblock_hdr_wire_size() + OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES +
                      oipc_wpacket_hdr_wire_size()) {
            RX_HIT(reject_short_data);
            return;
        }
        process_data_packet(rx, buf, size, fwd, sender);
        return;

    case OIPC_WFB_PACKET_SESSION:
        if (handle_session(rx, buf, size) == 0) {
            rx->seen.sessions++;
        } else {
            rx->seen.sessions_bad++;
        }
        return;

    case OIPC_WFB_PACKET_DEDUP_STATS:
        /* stats only; no payload output */
        return;

    default:
        return;
    }
}

oipc_rx *oipc_rx_create(const char *keypair_path, uint64_t epoch, uint32_t channel_id,
                        const char *client_addr, int client_port)
{
    oipc_rx *rx;
    FILE *fp;
    uint8_t secret_key[OIPC_CRYPTO_BOX_SECRETKEYBYTES];
    uint8_t sender_key[OIPC_CRYPTO_BOX_PUBLICKEYBYTES];

    rx = calloc(1, sizeof(*rx));
    if (rx == NULL) {
        return NULL;
    }
    rx->fec_k = -1;
    rx->fec_n = -1;
    rx->last_known_block = UINT64_MAX;
    rx->epoch = epoch;
    rx->channel_id = channel_id;

    fp = fopen(keypair_path, "rb");
    if (fp == NULL) {
        free(rx);
        return NULL;
    }
    if (fread(secret_key, sizeof(secret_key), 1, fp) != 1 || fread(sender_key, sizeof(sender_key), 1, fp) != 1 ||
        oipc_crypto_box_beforenm(rx->box_key, sender_key, secret_key) != 0) {
        fclose(fp);
        free(rx);
        return NULL;
    }
    fclose(fp);

    rx->out_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (rx->out_sock < 0) {
        free(rx);
        return NULL;
    }
    memset(&rx->out_addr, 0, sizeof(rx->out_addr));
    rx->out_addr.sin_family = AF_INET;
    rx->out_addr.sin_port = htons((uint16_t)client_port);
    if (inet_aton(client_addr, &rx->out_addr.sin_addr) == 0) {
        close(rx->out_sock);
        free(rx);
        return NULL;
    }
    return rx;
}

void oipc_rx_set_block_timeout(oipc_rx *rx, int timeout_ms)
{
    if (rx != NULL) {
        rx->block_timeout_ms = timeout_ms;
    }
}

void oipc_rx_set_early(oipc_rx *rx, int early)
{
    if (rx != NULL) {
        rx->early = early != 0;
    }
}

void oipc_rx_flush(oipc_rx *rx)
{
    if (rx != NULL) {
        flush_blocks(rx);
    }
}

void oipc_rx_destroy(oipc_rx *rx)
{
    if (rx == NULL) {
        return;
    }
    deinit_fec(rx);
    if (rx->out_sock >= 0) {
        close(rx->out_sock);
    }
    free(rx);
}

#ifndef OIPC_RX_FUZZ_HARNESS

static uint64_t get_flush_ts(const oipc_rx *rx)
{
    if (rx->block_timeout_ms > 0 && rx->rx_ring_alloc > 0) {
        return rx->rx_ring[rx->rx_ring_front].alloc_ts + (uint64_t)rx->block_timeout_ms;
    }
    return UINT64_MAX;
}

static int open_rx_socket(int port)
{
    struct sockaddr_in saddr;
    int fd;
    int opt = 1;
    /* The radio side hands over what it held back for 45 ms at once. The system's default holds some 25 long packets. */
    int buf = 1024 * 1024;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        close(fd);
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    /* Loopback only: forwarder datagrams must not be accepted from other hosts. */
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    saddr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&saddr, sizeof(saddr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

#define OIPC_RX_TELL_MS 10000u

/* Packets but no session: the key or the link ID is not the air unit's. */
static void tell(const oipc_rx *rx)
{
    fprintf(stderr,
            "oipc_rx: packets=%llu sessions=%llu bad_sessions=%llu undecryptable=%llu repaired=%llu sent=%llu%s\n",
            rx->seen.packets, rx->seen.sessions, rx->seen.sessions_bad, rx->seen.undecryptable, rx->seen.repaired,
            rx->seen.sent,
            rx->seen.sessions == 0 && rx->seen.sessions_bad != 0 ? " -- gs.key does not fit the air unit" : "");
}

static int network_loop(oipc_rx *rx, int srv_port)
{
    uint8_t buf[OIPC_MAX_FORWARDER_PACKET];
    uint8_t fwd_wire[OIPC_WRXFWD_WIRE_SIZE];
    oipc_wrxfwd fwd;
    struct pollfd fds[1];
    uint64_t tell_ms = time_ms() + OIPC_RX_TELL_MS;
    unsigned long long told = 0;
    int fd;

    fd = open_rx_socket(srv_port);
    if (fd < 0) {
        fprintf(stderr, "Error opening socket: %s\n", strerror(errno));
        return 1;
    }
    fds[0].fd = fd;
    fds[0].events = POLLIN;

    for (;;) {
        uint64_t deadline = get_flush_ts(rx);
        int timeout_ms = -1;
        int rc;
        uint64_t cur = time_ms();

        if (deadline != UINT64_MAX && deadline > cur) {
            timeout_ms = (int)(deadline - cur);
            if (timeout_ms < 0) {
                timeout_ms = 0;
            }
        } else if (deadline != UINT64_MAX) {
            timeout_ms = 0;
        }

        rc = poll(fds, 1, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "poll error: %s\n", strerror(errno));
            close(fd);
            return 1;
        }
        cur = time_ms();
        if (cur >= tell_ms) {
            if (rx->seen.packets != told) {
                tell(rx);
                told = rx->seen.packets;
            }
            tell_ms = cur + OIPC_RX_TELL_MS;
        }
        if (cur >= get_flush_ts(rx)) {
            flush_blocks(rx);
        }
        if (rc == 0) {
            continue;
        }
        if (fds[0].revents & POLLIN) {
            for (;;) {
                struct sockaddr_in sender;
                struct iovec iov[2];
                struct msghdr msg;
                ssize_t rsize;

                memset(&sender, 0, sizeof(sender));
                memset(&iov, 0, sizeof(iov));
                memset(&msg, 0, sizeof(msg));
                iov[0].iov_base = fwd_wire;
                iov[0].iov_len = sizeof(fwd_wire);
                iov[1].iov_base = buf;
                iov[1].iov_len = sizeof(buf);
                msg.msg_name = &sender;
                msg.msg_namelen = sizeof(sender);
                msg.msg_iov = iov;
                msg.msg_iovlen = 2;

                rsize = recvmsg(fd, &msg, MSG_DONTWAIT);
                if (rsize < 0) {
                    break;
                }
                if ((size_t)rsize < sizeof(fwd_wire)) {
                    continue;
                }
                if (oipc_wrxfwd_decode(fwd_wire, sizeof(fwd_wire), &fwd) != OIPC_WIRE_OK) {
                    continue;
                }
                oipc_rx_process_packet(rx, buf, (size_t)rsize - sizeof(fwd_wire), &fwd, &sender);
            }
        }
    }

    close(fd);
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s -a listen_port [-K keypair] [-c client_host] [-u client_port]\n"
            "       [-e epoch] [-i link_id] [-p radio_port] [-T block_timeout_ms] [-E]\n"
            "  -E  hand all packets on as they arrive: what the repair brings back comes late, and once.\n"
            "      Packets of pictures in strips always are; whole pictures need their packets in order.\n",
            prog);
}

int main(int argc, char **argv)
{
    const char *keypair = "gs.key";
    const char *client_addr = "127.0.0.1";
    int client_port = 5600;
    int srv_port = 0;
    uint64_t epoch = 0;
    uint32_t link_id = 0;
    uint8_t radio_port = 0;
    int block_timeout = 0;
    int early = 0;
    oipc_rx *rx = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "K:a:c:u:e:i:p:T:Eh")) != -1) {
        switch (opt) {
        case 'K':
            keypair = optarg;
            break;
        case 'a':
            srv_port = atoi(optarg);
            break;
        case 'c':
            client_addr = optarg;
            break;
        case 'u':
            client_port = atoi(optarg);
            break;
        case 'e':
            epoch = (uint64_t)strtoull(optarg, NULL, 10);
            break;
        case 'i':
            link_id = (uint32_t)strtoul(optarg, NULL, 10) & OIPC_WFB_LINK_ID_MASK;
            break;
        case 'p':
            radio_port = (uint8_t)atoi(optarg);
            break;
        case 'T':
            block_timeout = atoi(optarg);
            break;
        case 'E':
            early = 1;
            break;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (srv_port <= 0) {
        usage(argv[0]);
        return 1;
    }

    rx = oipc_rx_create(keypair, epoch, oipc_channel_id(link_id, radio_port), client_addr, client_port);
    if (rx == NULL) {
        fprintf(stderr, "failed to create receiver\n");
        return 1;
    }
    rx->block_timeout_ms = block_timeout;
    oipc_rx_set_early(rx, early);

    signal(SIGPIPE, SIG_IGN);
    {
        int rc = network_loop(rx, srv_port);

        oipc_rx_destroy(rx);
        return rc;
    }
}
#endif /* OIPC_RX_FUZZ_HARNESS */