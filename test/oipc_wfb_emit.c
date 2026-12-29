/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Copyright (C) 2017 - 2026 Vasily Evseenko <svpcom@p2ptech.org>
 *
 * Minimal wfb-ng forwarder capture writer for host tests (debug -D layout).
 * Derived from third_party/wfb-ng/src/tx.cpp (Transmitter).
 */
#define _DEFAULT_SOURCE
#include "oipc_wire.h"
#include "zfex.h"

#include <sodium.h>
#include <endian.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    WFB_FEC_VDM_RS = 0x1u,
    IEEE80211_HDR_SZ = 24u,
    MAX_FEC_PAYLOAD = OIPC_WIFI_MTU - IEEE80211_HDR_SZ - 9u - OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES,
    MAX_PAYLOAD_SIZE = MAX_FEC_PAYLOAD - 3u,
    MAX_SESSION_PACKET = OIPC_WIFI_MTU - IEEE80211_HDR_SZ,
    ZFEX_ALIGN = 16,
};

static const uint8_t WFBV_MAGIC[] = {'W', 'F', 'B', 'V', '1', '\0'};

typedef struct {
    int k;
    int n;
    uint64_t epoch;
    uint32_t channel_id;
    uint8_t tx_sk[32];
    uint8_t rx_pk[32];
    uint8_t session_key[32];
    uint8_t session_packet[MAX_SESSION_PACKET];
    size_t session_packet_size;
    fec_t *fec;
    uint8_t **block;
    int fec_k;
    int fec_n;
    uint64_t block_idx;
    int fragment_idx;
    size_t max_packet_size;
    FILE *out;
} emitter_t;

static int load_tx_key(const char *path, uint8_t *tx_sk, uint8_t *rx_pk)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    if (fread(tx_sk, 32, 1, fp) != 1 || fread(rx_pk, 32, 1, fp) != 1) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

static void write_datagram(emitter_t *e, const uint8_t *air, size_t air_len)
{
    uint8_t wire[17 + MAX_SESSION_PACKET];
    uint8_t len_be[4];
    uint32_t total = (uint32_t)(17u + air_len);

    memset(wire, 0, 17);
    memcpy(wire + 17, air, air_len);
    len_be[0] = (uint8_t)(total >> 24);
    len_be[1] = (uint8_t)(total >> 16);
    len_be[2] = (uint8_t)(total >> 8);
    len_be[3] = (uint8_t)total;
    fwrite(len_be, 1, 4, e->out);
    fwrite(wire, 1, total, e->out);
}

static void init_session(emitter_t *e)
{
    uint8_t tmp[64];
    uint8_t nonce[24];
    size_t plain_len = oipc_wsession_data_wire_size();

    randombytes_buf(e->session_key, sizeof(e->session_key));
    memset(tmp, 0, sizeof(tmp));
    {
        uint64_t epoch_be = htobe64(e->epoch);
        uint32_t cid_be = htobe32(e->channel_id);
        memcpy(tmp, &epoch_be, 8);
        memcpy(tmp + 8, &cid_be, 4);
        tmp[12] = WFB_FEC_VDM_RS;
        tmp[13] = (uint8_t)e->fec_k;
        tmp[14] = (uint8_t)e->fec_n;
        memcpy(tmp + 15, e->session_key, 32);
    }

    memset(e->session_packet, 0, sizeof(e->session_packet));
    e->session_packet[0] = OIPC_WFB_PACKET_SESSION;
    randombytes_buf(nonce, sizeof(nonce));
    memcpy(e->session_packet + 1, nonce, sizeof(nonce));
    if (crypto_box_easy(e->session_packet + 1 + 24, tmp, plain_len, nonce, e->rx_pk, e->tx_sk) != 0) {
        abort();
    }
    e->session_packet_size = 1u + 24u + plain_len + 16u;
}

static void send_block_fragment(emitter_t *e, size_t packet_size)
{
    uint8_t cipher[MAX_FEC_PAYLOAD + 32];
    uint8_t block_hdr[9];
    unsigned long long ct_len;

    block_hdr[0] = OIPC_WFB_PACKET_DATA;
    {
        uint64_t nonce = ((e->block_idx & OIPC_BLOCK_IDX_MASK) << 8) | (uint64_t)(unsigned)e->fragment_idx;
        block_hdr[1] = (uint8_t)(nonce >> 56);
        block_hdr[2] = (uint8_t)(nonce >> 48);
        block_hdr[3] = (uint8_t)(nonce >> 40);
        block_hdr[4] = (uint8_t)(nonce >> 32);
        block_hdr[5] = (uint8_t)(nonce >> 24);
        block_hdr[6] = (uint8_t)(nonce >> 16);
        block_hdr[7] = (uint8_t)(nonce >> 8);
        block_hdr[8] = (uint8_t)nonce;
    }
    if (crypto_aead_chacha20poly1305_encrypt(cipher + 9, &ct_len, e->block[e->fragment_idx], packet_size,
                                             block_hdr, 9, NULL, block_hdr + 1, e->session_key) != 0) {
        abort();
    }
    memcpy(cipher, block_hdr, 9);
    write_datagram(e, cipher, 9u + (size_t)ct_len);
}

static int send_packet(emitter_t *e, const uint8_t *buf, size_t size)
{
    uint8_t *slot;
    uint16_t psz_be;

    if (size > MAX_PAYLOAD_SIZE) {
        return -1;
    }
    slot = e->block[e->fragment_idx];
    slot[0] = 0;
    psz_be = (uint16_t)size;
    slot[1] = (uint8_t)(psz_be >> 8);
    slot[2] = (uint8_t)psz_be;
    if (size > 0 && buf != NULL) {
        memcpy(slot + 3, buf, size);
    }
    memset(slot + 3 + size, 0, MAX_FEC_PAYLOAD - (3 + size));
    send_block_fragment(e, 3u + size);
    if ((size_t)(3 + size) > e->max_packet_size) {
        e->max_packet_size = 3u + size;
    }
    e->fragment_idx++;
    if (e->fragment_idx < e->fec_k) {
        return 0;
    }
    {
        size_t block_sz = ZFEX_ROUND_UP_SIMD(e->max_packet_size);
        if (fec_encode_simd(e->fec, (const gf **)e->block, e->block + e->fec_k, block_sz) != ZFEX_SC_OK) {
            return -1;
        }
    }
    while (e->fragment_idx < e->fec_n) {
        send_block_fragment(e, e->max_packet_size);
        e->fragment_idx++;
    }
    e->block_idx++;
    e->fragment_idx = 0;
    e->max_packet_size = 0;
    return 0;
}

static int setup_fec(emitter_t *e)
{
    int i;
    size_t blk_sz = ZFEX_ROUND_UP_SIMD(MAX_FEC_PAYLOAD);

    e->fec_k = e->k;
    e->fec_n = e->n;
    if (fec_new(e->fec_k, e->fec_n, &e->fec) != ZFEX_SC_OK) {
        return -1;
    }
    e->block = calloc((size_t)e->fec_n, sizeof(uint8_t *));
    if (e->block == NULL) {
        return -1;
    }
    for (i = 0; i < e->fec_n; i++) {
        if (posix_memalign((void **)&e->block[i], ZFEX_ALIGN, blk_sz) != 0) {
            return -1;
        }
        memset(e->block[i], 0, blk_sz);
    }
    return 0;
}

static void emit_session(emitter_t *e)
{
    write_datagram(e, e->session_packet, e->session_packet_size);
}


static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s -o OUT.wfbv -K drone.key -k K -n N [-e epoch] [-i link_id] [-p radio_port]\n"
            "       --payload-len L --payload-count C --payload-bin FILE\n",
            prog);
}

int main(int argc, char **argv)
{
    emitter_t e;
    const char *out_path = NULL;
    const char *key_path = NULL;
    uint32_t link_id = 0;
    uint8_t radio_port = 0;
    const char *payload_bin = NULL;
    size_t payload_len = 64;
    int payload_count = 2;
    int k = 2;
    int n = 5;
    int i;

    alarm(180);
    if (sodium_init() < 0) {
        return 1;
    }
    memset(&e, 0, sizeof(e));
    e.epoch = 0;
    e.k = k;
    e.n = n;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-K") == 0 && i + 1 < argc) {
            key_path = argv[++i];
        } else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            k = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            n = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            e.epoch = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            link_id = (uint32_t)strtoul(argv[++i], NULL, 10) & OIPC_WFB_LINK_ID_MASK;
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            radio_port = (uint8_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--payload-bin") == 0 && i + 1 < argc) {
            payload_bin = argv[++i];
        } else if (strcmp(argv[i], "--payload-len") == 0 && i + 1 < argc) {
            payload_len = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--payload-count") == 0 && i + 1 < argc) {
            payload_count = atoi(argv[++i]);
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (out_path == NULL || key_path == NULL || payload_bin == NULL || k < 1 || n < k ||
        payload_count < 1) {
        usage(argv[0]);
        return 2;
    }
    e.k = k;
    e.n = n;
    e.channel_id = oipc_channel_id(link_id, radio_port);

    if (load_tx_key(key_path, e.tx_sk, e.rx_pk) != 0) {
        fprintf(stderr, "oipc_wfb_emit: key load failed\n");
        return 1;
    }
    e.out = fopen(out_path, "wb");
    if (e.out == NULL) {
        perror("fopen");
        return 1;
    }
    if (fwrite(WFBV_MAGIC, 1, sizeof(WFBV_MAGIC), e.out) != sizeof(WFBV_MAGIC)) {
        fprintf(stderr, "oipc_wfb_emit: failed to write WFBV magic\n");
        fclose(e.out);
        return 1;
    }

    if (setup_fec(&e) != 0) {
        fprintf(stderr, "oipc_wfb_emit: fec setup failed\n");
        return 1;
    }
    init_session(&e);
    emit_session(&e);

    {
        FILE *pf = fopen(payload_bin, "rb");
        if (pf == NULL) {
            perror("payload-bin");
            return 1;
        }
        for (i = 0; i < payload_count; i++) {
            uint8_t pl[MAX_PAYLOAD_SIZE];
            size_t got = fread(pl, 1, payload_len, pf);
            if (got != payload_len) {
                fprintf(stderr, "oipc_wfb_emit: short payload read\n");
                fclose(pf);
                return 1;
            }
            if (send_packet(&e, pl, payload_len) != 0) {
                fprintf(stderr, "oipc_wfb_emit: send failed\n");
                fclose(pf);
                return 1;
            }
        }
        fclose(pf);
    }

    fclose(e.out);
    return 0;
}