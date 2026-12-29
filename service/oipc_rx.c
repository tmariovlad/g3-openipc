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

#include "zfex.h"

#include <sodium.h>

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

static int mod_n(int x, int base)
{
    return (base + (x % base)) % base;
}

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
    uint8_t fragment_to_send_idx;
    uint8_t has_fragments;
    uint64_t alloc_ts;
} oipc_rx_ring_item;

typedef struct oipc_rx {
    uint8_t rx_secretkey[OIPC_CRYPTO_BOX_SECRETKEYBYTES];
    uint8_t tx_publickey[OIPC_CRYPTO_BOX_PUBLICKEYBYTES];
    uint8_t session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    uint8_t session_hash[crypto_generichash_BYTES];

    fec_t *fec_p;
    int fec_k;
    int fec_n;

    uint64_t seq;
    oipc_rx_ring_item rx_ring[OIPC_RX_RING_SIZE];
    int rx_ring_front;
    int rx_ring_alloc;
    uint64_t last_known_block;
    int block_timeout_ms;

    uint64_t pending_block;
    uint8_t pending_fragments[32];

    uint64_t epoch;
    uint32_t channel_id;

    int out_sock;
    struct sockaddr_in out_addr;

    uint32_t count_p_override;
} oipc_rx;

static void pending_set(oipc_rx *rx, unsigned fragment_idx)
{
    if (fragment_idx < 256u) {
        rx->pending_fragments[fragment_idx / 8u] |= (uint8_t)(1u << (fragment_idx % 8u));
    }
}

static void pending_reset(oipc_rx *rx)
{
    memset(rx->pending_fragments, 0, sizeof(rx->pending_fragments));
}

static unsigned pending_count(oipc_rx *rx)
{
    unsigned total = 0;
    size_t i;

    for (i = 0; i < sizeof(rx->pending_fragments); i++) {
        uint8_t b = rx->pending_fragments[i];
        while (b) {
            total += (unsigned)(b & 1u);
            b >>= 1;
        }
    }
    return total;
}

static void send_to_socket(oipc_rx *rx, const uint8_t *payload, uint16_t packet_size)
{
    ssize_t rc;

    if (packet_size == 0) {
        return;
    }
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
        avail = oipc_wpacket_hdr_wire_size();
    }
    st = oipc_wpacket_hdr_decode(packet_raw, avail, &phdr);
    if (st != OIPC_WIRE_OK) {
        return;
    }
    payload = (uint8_t *)(packet_raw + oipc_wpacket_hdr_wire_size());
    packet_size = phdr.packet_size;
    packet_seq = ring->block_idx * (uint64_t)rx->fec_k + (uint64_t)fragment_idx;

    if (packet_seq > rx->seq + 1 && rx->seq > 0) {
        /* lost count mirrors upstream; output payloads unaffected */
    }
    rx->seq = packet_seq;

    if (packet_size > OIPC_MAX_PAYLOAD_SIZE) {
        return;
    }
    if ((phdr.flags & OIPC_WFB_PACKET_FEC_ONLY) == 0) {
        send_to_socket(rx, payload, packet_size);
    }
}

static void apply_fec(oipc_rx *rx, int ring_idx)
{
    unsigned index[256];
    uint8_t *in_blocks[256];
    uint8_t *out_blocks[256];
    int j = rx->fec_k;
    int ob_idx = 0;
    size_t max_packet_size = 0;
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
            max_packet_size = max_packet_size > ring->fragment_map[j] ? max_packet_size
                                                                      : ring->fragment_map[j];
            in_blocks[i] = ring->fragments[j];
            out_blocks[ob_idx++] = ring->fragments[i];
            index[i] = (unsigned)j++;
        }
    }

    if (max_packet_size == 0) {
        return;
    }
    block_sz = ZFEX_ROUND_UP_SIMD(max_packet_size);
    if (fec_decode_simd(rx->fec_p, (const gf **)in_blocks, out_blocks, index, block_sz) !=
        ZFEX_SC_OK) {
        return;
    }
}

static void count_block(oipc_rx *rx, int received)
{
    (void)rx;
    (void)received;
}

static void close_block(oipc_rx *rx, int ring_idx)
{
    oipc_rx_ring_item *ring = &rx->rx_ring[ring_idx];
    int f_idx;

    if (rx->pending_block != UINT64_MAX) {
        count_block(rx, (int)pending_count(rx));
    }
    rx->pending_block = ring->block_idx;
    pending_reset(rx);
    for (f_idx = 0; f_idx < rx->fec_n; f_idx++) {
        if (ring->fragment_map[f_idx]) {
            pending_set(rx, (unsigned)f_idx);
        }
    }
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
    rx->pending_block = UINT64_MAX;
    rx->seq = 0;

    for (ring_idx = 0; ring_idx < OIPC_RX_RING_SIZE; ring_idx++) {
        oipc_rx_ring_item *item = &rx->rx_ring[ring_idx];
        int i;

        item->block_idx = 0;
        item->fragment_to_send_idx = 0;
        item->has_fragments = 0;
        item->fragments = calloc((size_t)n, sizeof(uint8_t *));
        item->fragment_map = calloc((size_t)n, sizeof(size_t));
        if (item->fragments == NULL || item->fragment_map == NULL) {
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

    while (c > 0) {
        oipc_rx_ring_item *item = &rx->rx_ring[i];
        int f_idx;

        for (f_idx = item->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
            if (item->fragment_map[f_idx]) {
                emit_fec_fragment(rx, i, f_idx);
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

    rx->count_p_override++;
    {
        oipc_rx_ring_item *front = &rx->rx_ring[rx->rx_ring_front];
        int f_idx;

        count_block(rx, (int)front->has_fragments);
        for (f_idx = front->fragment_to_send_idx; f_idx < rx->fec_k; f_idx++) {
            if (front->fragment_map[f_idx]) {
                emit_fec_fragment(rx, rx->rx_ring_front, f_idx);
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

        if (gap > (uint64_t)OIPC_RX_RING_SIZE) {
            /* fragments lost past ring */
        }
        rx->last_known_block = block_idx;
        for (n = 0; n < new_blocks; n++) {
            ring_idx = rx_ring_push(rx);
            rx->rx_ring[ring_idx].block_idx = block_idx + (uint64_t)n + 1u - (uint64_t)new_blocks;
            rx->rx_ring[ring_idx].fragment_to_send_idx = 0;
            rx->rx_ring[ring_idx].has_fragments = 0;
            rx->rx_ring[ring_idx].alloc_ts = ts;
            memset(rx->rx_ring[ring_idx].fragment_map, 0, (size_t)rx->fec_n * sizeof(size_t));
        }
        return ring_idx;
    }
}

static uint64_t get_flush_ts(const oipc_rx *rx)
{
    if (rx->block_timeout_ms > 0 && rx->rx_ring_alloc > 0) {
        return rx->rx_ring[rx->rx_ring_front].alloc_ts + (uint64_t)rx->block_timeout_ms;
    }
    return UINT64_MAX;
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
                emit_fec_fragment(rx, rx->rx_ring_front, f_idx);
            }
        }
        close_block(rx, rx->rx_ring_front);
        rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
        rx->rx_ring_alloc--;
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
        return;
    }

    st = oipc_wblock_hdr_decode(buf, size, &block_hdr);
    if (st != OIPC_WIRE_OK) {
        return;
    }

    if (oipc_crypto_aead_chacha20poly1305_decrypt(
            decrypted, &decrypted_len, buf + oipc_wblock_hdr_wire_size(),
            (unsigned long long)(size - oipc_wblock_hdr_wire_size()), buf,
            (unsigned long long)oipc_wblock_hdr_wire_size(), buf + 1, rx->session_key) != 0) {
        return;
    }

    if (decrypted_len < oipc_wpacket_hdr_wire_size() || decrypted_len > OIPC_MAX_FEC_PAYLOAD) {
        return;
    }

    block_idx = block_hdr.data_nonce >> 8;
    fragment_idx = (uint8_t)(block_hdr.data_nonce & 0xffu);
    if (block_idx > OIPC_MAX_BLOCK_IDX || fragment_idx >= (uint8_t)rx->fec_n) {
        return;
    }

    ring_idx = get_block_ring_idx(rx, block_idx);
    if (ring_idx < 0) {
        if (block_idx == rx->pending_block) {
            pending_set(rx, fragment_idx);
        }
        return;
    }

    p = &rx->rx_ring[ring_idx];
    if (p->fragment_map[fragment_idx]) {
        return;
    }

    memset(p->fragments[fragment_idx], 0, OIPC_MAX_FEC_PAYLOAD);
    memcpy(p->fragments[fragment_idx], decrypted, (size_t)decrypted_len);
    p->fragment_map[fragment_idx] = (size_t)decrypted_len;
    p->has_fragments++;

    if (ring_idx == rx->rx_ring_front) {
        while (p->fragment_to_send_idx < (uint8_t)rx->fec_k &&
               p->fragment_map[p->fragment_to_send_idx]) {
            emit_fec_fragment(rx, ring_idx, p->fragment_to_send_idx);
            p->fragment_to_send_idx++;
        }
        if (p->fragment_to_send_idx == (uint8_t)rx->fec_k) {
            close_block(rx, ring_idx);
            rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
            rx->rx_ring_alloc--;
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
                    emit_fec_fragment(rx, rx->rx_ring_front, f_idx);
                }
            }
            count_block(rx, (int)front->has_fragments);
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
            emit_fec_fragment(rx, ring_idx, p->fragment_to_send_idx);
            p->fragment_to_send_idx++;
        }
        close_block(rx, ring_idx);
        rx->rx_ring_front = mod_n(rx->rx_ring_front + 1, OIPC_RX_RING_SIZE);
        rx->rx_ring_alloc--;
    }
}

static int handle_session(oipc_rx *rx, const uint8_t *buf, size_t size)
{
    uint8_t session_tmp[OIPC_SESSION_PLAIN_MAX];
    uint8_t new_session_hash[crypto_generichash_BYTES];
    oipc_wsession_hdr shdr;
    unsigned long long plain_len = 0;
    oipc_wsession_data sdata;
    size_t tags_len = 0;
    oipc_wire_status st;

    if (size < oipc_wsession_hdr_wire_size() + oipc_wsession_data_wire_size() + OIPC_CRYPTO_BOX_MACBYTES ||
        size > OIPC_MAX_SESSION_PACKET) {
        return -1;
    }

    st = oipc_wsession_hdr_decode(buf, size, &shdr);
    if (st != OIPC_WIRE_OK || shdr.packet_type != OIPC_WFB_PACKET_SESSION) {
        return -1;
    }

    if (crypto_generichash(new_session_hash, sizeof(new_session_hash),
                           buf + oipc_wsession_hdr_wire_size(),
                           size - oipc_wsession_hdr_wire_size(), shdr.session_nonce,
                           sizeof(shdr.session_nonce)) != 0) {
        return -1;
    }

    if (memcmp(rx->session_hash, new_session_hash, sizeof(rx->session_hash)) == 0) {
        return 0;
    }

    if (oipc_crypto_box_open_easy(session_tmp, &plain_len,
                                  buf + oipc_wsession_hdr_wire_size(),
                                  (unsigned long long)(size - oipc_wsession_hdr_wire_size()),
                                  shdr.session_nonce, rx->tx_publickey, rx->rx_secretkey) != 0) {
        return -1;
    }

    st = oipc_wsession_data_decode(session_tmp, (size_t)plain_len, &sdata, &tags_len);
    if (st != OIPC_WIRE_OK) {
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
    }

    memcpy(rx->session_hash, new_session_hash, sizeof(rx->session_hash));
    return 0;
}

void oipc_rx_process_packet(oipc_rx *rx, const uint8_t *buf, size_t size, const oipc_wrxfwd *fwd,
                            const struct sockaddr_in *sender)
{
    if (size == 0 || size > OIPC_MAX_FORWARDER_PACKET) {
        return;
    }

    switch (buf[0]) {
    case OIPC_WFB_PACKET_DATA:
        if (size < oipc_wblock_hdr_wire_size() + OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES +
                      oipc_wpacket_hdr_wire_size()) {
            return;
        }
        process_data_packet(rx, buf, size, fwd, sender);
        return;

    case OIPC_WFB_PACKET_SESSION:
        (void)handle_session(rx, buf, size);
        return;

    case OIPC_WFB_PACKET_DEDUP_STATS:
        /* stats only; no payload output */
        return;

    default:
        return;
    }
}

static int open_rx_socket(int port)
{
    struct sockaddr_in saddr;
    int fd;
    int opt = 1;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        close(fd);
        return -1;
    }
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = htonl(INADDR_ANY);
    saddr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&saddr, sizeof(saddr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

oipc_rx *oipc_rx_create(const char *keypair_path, uint64_t epoch, uint32_t channel_id,
                        const char *client_addr, int client_port)
{
    oipc_rx *rx;
    FILE *fp;

    rx = calloc(1, sizeof(*rx));
    if (rx == NULL) {
        return NULL;
    }
    rx->fec_k = -1;
    rx->fec_n = -1;
    rx->last_known_block = UINT64_MAX;
    rx->pending_block = UINT64_MAX;
    rx->epoch = epoch;
    rx->channel_id = channel_id;

    fp = fopen(keypair_path, "rb");
    if (fp == NULL) {
        free(rx);
        return NULL;
    }
    if (fread(rx->rx_secretkey, OIPC_CRYPTO_BOX_SECRETKEYBYTES, 1, fp) != 1 ||
        fread(rx->tx_publickey, OIPC_CRYPTO_BOX_PUBLICKEYBYTES, 1, fp) != 1) {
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

static int network_loop(oipc_rx *rx, int srv_port)
{
    uint8_t buf[OIPC_MAX_FORWARDER_PACKET];
    oipc_wrxfwd fwd;
    struct pollfd fds[1];
    int fd;

    fd = open_rx_socket(srv_port);
    if (fd < 0) {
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
            break;
        }
        cur = time_ms();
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
                iov[0].iov_base = &fwd;
                iov[0].iov_len = oipc_wrxfwd_wire_size();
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
                if ((size_t)rsize < oipc_wrxfwd_wire_size()) {
                    continue;
                }
                oipc_rx_process_packet(rx, buf, (size_t)rsize - oipc_wrxfwd_wire_size(), &fwd, &sender);
            }
        }
    }

    close(fd);
    return 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s -a listen_port [-K keypair] [-c client_host] [-u client_port]\n"
            "       [-e epoch] [-i link_id] [-p radio_port] [-T block_timeout_ms]\n",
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
    oipc_rx *rx = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "K:a:c:u:e:i:p:T:h")) != -1) {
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
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (srv_port <= 0) {
        usage(argv[0]);
        return 1;
    }

    if (sodium_init() < 0) {
        fprintf(stderr, "sodium_init failed\n");
        return 1;
    }

    rx = oipc_rx_create(keypair, epoch, oipc_channel_id(link_id, radio_port), client_addr, client_port);
    if (rx == NULL) {
        fprintf(stderr, "failed to create receiver\n");
        return 1;
    }
    rx->block_timeout_ms = block_timeout;

    signal(SIGPIPE, SIG_IGN);
    (void)network_loop(rx, srv_port);
    oipc_rx_destroy(rx);
    return 0;
}