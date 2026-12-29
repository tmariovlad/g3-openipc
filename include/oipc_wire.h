/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Copyright (C) 2017 - 2026 Vasily Evseenko <svpcom@p2ptech.org>
 *
 * WFB-NG on-wire layouts and bounds-checked parsers for the OpenIPC receiver.
 * Derived from third_party/wfb-ng/src/wifibroadcast.hpp, rx.hpp and rx.cpp.
 *
 * GPL-3.0: the GPL-2.0 usb forwarder must not include this header; duplicate only
 * the wrxfwd wire layout there if needed.
 */
#ifndef OIPC_WIRE_H
#define OIPC_WIRE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Sizes matching libsodium names used by wfb-ng (wire-only; no libsodium link required). */
#ifndef OIPC_CRYPTO_BOX_NONCEBYTES
#define OIPC_CRYPTO_BOX_NONCEBYTES 24u
#endif
#ifndef OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES
#define OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES 32u
#endif
#ifndef OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES
#define OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES 16u
#endif

#define OIPC_WIFI_MTU 4045u
#define OIPC_RX_ANT_MAX 4u

#define OIPC_WFB_PACKET_DATA 0x1u
#define OIPC_WFB_PACKET_SESSION 0x2u
#define OIPC_WFB_PACKET_DEDUP_STATS 0x3u

#define OIPC_WFB_FEC_VDM_RS 0x1u
#define OIPC_WFB_PACKET_FEC_ONLY 0x1u

#define OIPC_IEEE80211_HDR_LEN 24u
#define OIPC_IEEE80211_MAC_PREFIX_0 0x57u
#define OIPC_IEEE80211_MAC_PREFIX_1 0x42u
#define OIPC_IEEE80211_FC0_DATA 0x08u
#define OIPC_IEEE80211_FC0_RTS 0xb4u
#define OIPC_IEEE80211_FC1_TODS 0x01u

#define OIPC_WFB_LINK_ID_MASK 0xffffffu

#define OIPC_IEEE80211_SRC_MAC_PREFIX_OFF 10u
#define OIPC_IEEE80211_CHANNEL_ID_OFF 12u
#define OIPC_IEEE80211_BSSID_CHANNEL_ID_OFF 18u

#define OIPC_BLOCK_IDX_MASK ((UINT64_C(1) << 56) - UINT64_C(1))

typedef enum {
    OIPC_WIRE_OK = 0,
    OIPC_WIRE_TRUNCATED,
    OIPC_WIRE_BAD_FRAME,
    OIPC_WIRE_BAD_MAC,
    OIPC_WIRE_BAD_CHANNEL,
} oipc_wire_status;

typedef struct {
    uint8_t wlan_idx;
    uint8_t antenna[OIPC_RX_ANT_MAX];
    int8_t rssi[OIPC_RX_ANT_MAX];
    int8_t noise[OIPC_RX_ANT_MAX];
    uint16_t freq_mhz;
    uint8_t mcs_index;
    uint8_t bandwidth;
} oipc_wrxfwd;

typedef struct {
    uint8_t packet_type;
    uint8_t session_nonce[OIPC_CRYPTO_BOX_NONCEBYTES];
} oipc_wsession_hdr;

typedef struct {
    uint64_t epoch;
    uint32_t channel_id;
    uint8_t fec_type;
    uint8_t fec_k;
    uint8_t fec_n;
    uint8_t session_key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
} oipc_wsession_data;

typedef struct {
    uint8_t packet_type;
    uint64_t data_nonce;
} oipc_wblock_hdr;

typedef struct {
    uint8_t flags;
    uint16_t packet_size;
} oipc_wpacket_hdr;

typedef struct {
    uint8_t pkt_hash[8];
    oipc_wrxfwd rx_info;
} oipc_wrxfwd_dedup;

uint32_t oipc_channel_id(uint32_t link_id, uint8_t radio_port);

/*
 * Deliberately stricter than upstream's rx filter: validate frame-control bytes,
 * broadcast receiver, source MAC prefix, and both channel_id copies.
 */
oipc_wire_status oipc_ieee80211_match(const uint8_t *buf, size_t len, uint32_t channel_id);

/* len must exclude any trailing IEEE 802.11 FCS bytes. */
oipc_wire_status oipc_ieee80211_payload(const uint8_t *buf, size_t len, uint32_t channel_id,
                                        const uint8_t **payload, size_t *payload_len);

oipc_wire_status oipc_ieee80211_read_channel_id(const uint8_t *buf, size_t len,
                                                 uint32_t *channel_id);

oipc_wire_status oipc_wrxfwd_decode(const uint8_t *buf, size_t len, oipc_wrxfwd *out);

size_t oipc_wrxfwd_encode(uint8_t *buf, size_t cap, const oipc_wrxfwd *fwd);

oipc_wire_status oipc_fwd_datagram(const uint8_t *buf, size_t len, oipc_wrxfwd *fwd,
                                     const uint8_t **payload, size_t *payload_len);

/* Decoders below do not validate packet_type; callers check it against OIPC_WFB_PACKET_* . */
oipc_wire_status oipc_wsession_hdr_decode(const uint8_t *buf, size_t len, oipc_wsession_hdr *out);

/* buf is the crypto_box_open_easy plaintext body, not ciphertext from the air. */
oipc_wire_status oipc_wsession_data_decode(const uint8_t *buf, size_t len, oipc_wsession_data *out,
                                           size_t *tags_len);

oipc_wire_status oipc_wblock_hdr_decode(const uint8_t *buf, size_t len, oipc_wblock_hdr *out);

oipc_wire_status oipc_wpacket_hdr_decode(const uint8_t *buf, size_t len, oipc_wpacket_hdr *out);

size_t oipc_wrxfwd_wire_size(void);
size_t oipc_wsession_hdr_wire_size(void);
size_t oipc_wsession_data_wire_size(void);
size_t oipc_wblock_hdr_wire_size(void);
size_t oipc_wpacket_hdr_wire_size(void);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_WIRE_H */