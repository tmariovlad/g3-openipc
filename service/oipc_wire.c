/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Copyright (C) 2017 - 2026 Vasily Evseenko <svpcom@p2ptech.org>
 *
 * Bounds-checked parsers for wfb-ng wire formats. Derived from
 * third_party/wfb-ng/src/wifibroadcast.hpp, rx.hpp and rx.cpp.
 */
#include "oipc_wire.h"
#include "oipc_fuzz.h"

#include <string.h>

#ifdef OIPC_FUZZ_COUNTERS
#define WIRE_HIT(F) (oipc_wire_fuzz_mut()->F++)
#else
#define WIRE_HIT(F) ((void)0)
#endif

enum {
    WRXFWD_WIRE_SIZE = 1u + OIPC_RX_ANT_MAX + OIPC_RX_ANT_MAX + OIPC_RX_ANT_MAX + 2u + 1u + 1u,
    WSESSION_HDR_WIRE_SIZE = 1u + OIPC_CRYPTO_BOX_NONCEBYTES,
    WSESSION_DATA_WIRE_SIZE = 8u + 4u + 1u + 1u + 1u + OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES,
    WBLOCK_HDR_WIRE_SIZE = 1u + 8u,
    WPACKET_HDR_WIRE_SIZE = 1u + 2u,
};

static const uint8_t ieee80211_broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void write_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p)
{
    return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

uint32_t oipc_channel_id(uint32_t link_id, uint8_t radio_port)
{
    link_id &= OIPC_WFB_LINK_ID_MASK;
    return (link_id << 8) | (uint32_t)radio_port;
}

oipc_wire_status oipc_ieee80211_read_channel_id(const uint8_t *buf, size_t len, uint32_t *channel_id)
{
    if (len < OIPC_IEEE80211_CHANNEL_ID_OFF + 4u) {
        WIRE_HIT(ieee_truncated);
        return OIPC_WIRE_TRUNCATED;
    }
    if (channel_id != NULL) {
        *channel_id = read_be32(buf + OIPC_IEEE80211_CHANNEL_ID_OFF);
    }
    WIRE_HIT(ieee_read_ch);
    return OIPC_WIRE_OK;
}

static oipc_wire_status ieee80211_check_layout(const uint8_t *buf, size_t len)
{
    if (len < OIPC_IEEE80211_HDR_LEN) {
        WIRE_HIT(ieee_truncated);
        return OIPC_WIRE_TRUNCATED;
    }
    if ((buf[0] != OIPC_IEEE80211_FC0_DATA && buf[0] != OIPC_IEEE80211_FC0_RTS) ||
        buf[1] != OIPC_IEEE80211_FC1_TODS) {
        WIRE_HIT(ieee_bad_frame);
        return OIPC_WIRE_BAD_FRAME;
    }
    if (memcmp(buf + 4, ieee80211_broadcast, sizeof(ieee80211_broadcast)) != 0) {
        WIRE_HIT(ieee_bad_frame);
        return OIPC_WIRE_BAD_FRAME;
    }
    if (buf[OIPC_IEEE80211_SRC_MAC_PREFIX_OFF] != OIPC_IEEE80211_MAC_PREFIX_0 ||
        buf[OIPC_IEEE80211_SRC_MAC_PREFIX_OFF + 1u] != OIPC_IEEE80211_MAC_PREFIX_1) {
        WIRE_HIT(ieee_bad_mac);
        return OIPC_WIRE_BAD_MAC;
    }
    return OIPC_WIRE_OK;
}

oipc_wire_status oipc_ieee80211_match(const uint8_t *buf, size_t len, uint32_t channel_id)
{
    oipc_wire_status st = ieee80211_check_layout(buf, len);
    if (st != OIPC_WIRE_OK) {
        return st;
    }
    if (read_be32(buf + OIPC_IEEE80211_CHANNEL_ID_OFF) != channel_id) {
        WIRE_HIT(ieee_bad_channel);
        return OIPC_WIRE_BAD_CHANNEL;
    }
    if (read_be32(buf + OIPC_IEEE80211_BSSID_CHANNEL_ID_OFF) != channel_id) {
        WIRE_HIT(ieee_bad_channel);
        return OIPC_WIRE_BAD_CHANNEL;
    }
    WIRE_HIT(ieee_ok);
    return OIPC_WIRE_OK;
}

oipc_wire_status oipc_ieee80211_payload(const uint8_t *buf, size_t len, uint32_t channel_id,
                                        const uint8_t **payload, size_t *payload_len)
{
    oipc_wire_status st = oipc_ieee80211_match(buf, len, channel_id);
    if (st != OIPC_WIRE_OK) {
        return st;
    }
    if (len <= OIPC_IEEE80211_HDR_LEN) {
        WIRE_HIT(ieee_payload_bad);
        return OIPC_WIRE_BAD_FRAME;
    }
    if (payload != NULL) {
        *payload = buf + OIPC_IEEE80211_HDR_LEN;
    }
    if (payload_len != NULL) {
        *payload_len = len - OIPC_IEEE80211_HDR_LEN;
    }
    WIRE_HIT(ieee_payload_ok);
    return OIPC_WIRE_OK;
}

size_t oipc_wrxfwd_wire_size(void)
{
    return WRXFWD_WIRE_SIZE;
}

oipc_wire_status oipc_wrxfwd_decode(const uint8_t *buf, size_t len, oipc_wrxfwd *out)
{
    if (len < WRXFWD_WIRE_SIZE) {
        WIRE_HIT(wrxfwd_trunc);
        return OIPC_WIRE_TRUNCATED;
    }
    if (out == NULL) {
        return OIPC_WIRE_OK;
    }
    out->wlan_idx = buf[0];
    memcpy(out->antenna, buf + 1, OIPC_RX_ANT_MAX);
    memcpy(out->rssi, buf + 1u + OIPC_RX_ANT_MAX, OIPC_RX_ANT_MAX);
    memcpy(out->noise, buf + 1u + 2u * OIPC_RX_ANT_MAX, OIPC_RX_ANT_MAX);
    out->freq_mhz = read_be16(buf + 1u + 3u * OIPC_RX_ANT_MAX);
    out->mcs_index = buf[1u + 3u * OIPC_RX_ANT_MAX + 2u];
    out->bandwidth = buf[1u + 3u * OIPC_RX_ANT_MAX + 3u];
    WIRE_HIT(wrxfwd_ok);
    return OIPC_WIRE_OK;
}

size_t oipc_wrxfwd_encode(uint8_t *buf, size_t cap, const oipc_wrxfwd *fwd)
{
    if (cap < WRXFWD_WIRE_SIZE || fwd == NULL) {
        return 0;
    }
    buf[0] = fwd->wlan_idx;
    memcpy(buf + 1, fwd->antenna, OIPC_RX_ANT_MAX);
    memcpy(buf + 1u + OIPC_RX_ANT_MAX, fwd->rssi, OIPC_RX_ANT_MAX);
    memcpy(buf + 1u + 2u * OIPC_RX_ANT_MAX, fwd->noise, OIPC_RX_ANT_MAX);
    write_be16(buf + 1u + 3u * OIPC_RX_ANT_MAX, fwd->freq_mhz);
    buf[1u + 3u * OIPC_RX_ANT_MAX + 2u] = fwd->mcs_index;
    buf[1u + 3u * OIPC_RX_ANT_MAX + 3u] = fwd->bandwidth;
    WIRE_HIT(wrxfwd_ok);
    return WRXFWD_WIRE_SIZE;
}

oipc_wire_status oipc_fwd_datagram(const uint8_t *buf, size_t len, oipc_wrxfwd *fwd,
                                   const uint8_t **payload, size_t *payload_len)
{
    oipc_wire_status st = oipc_wrxfwd_decode(buf, len, fwd);
    if (st != OIPC_WIRE_OK) {
        return st;
    }
    if (payload != NULL) {
        *payload = buf + WRXFWD_WIRE_SIZE;
    }
    if (payload_len != NULL) {
        *payload_len = len - WRXFWD_WIRE_SIZE;
    }
    WIRE_HIT(fwd_datagram);
    return OIPC_WIRE_OK;
}

size_t oipc_wsession_hdr_wire_size(void)
{
    return WSESSION_HDR_WIRE_SIZE;
}

oipc_wire_status oipc_wsession_hdr_decode(const uint8_t *buf, size_t len, oipc_wsession_hdr *out)
{
    if (len < WSESSION_HDR_WIRE_SIZE) {
        WIRE_HIT(wsession_hdr_trunc);
        return OIPC_WIRE_TRUNCATED;
    }
    if (out == NULL) {
        return OIPC_WIRE_OK;
    }
    out->packet_type = buf[0];
    memcpy(out->session_nonce, buf + 1, OIPC_CRYPTO_BOX_NONCEBYTES);
    WIRE_HIT(wsession_hdr_ok);
    return OIPC_WIRE_OK;
}

size_t oipc_wsession_data_wire_size(void)
{
    return WSESSION_DATA_WIRE_SIZE;
}

oipc_wire_status oipc_wsession_data_decode(const uint8_t *buf, size_t len, oipc_wsession_data *out,
                                           size_t *tags_len)
{
    if (len < WSESSION_DATA_WIRE_SIZE) {
        WIRE_HIT(wsession_data_trunc);
        return OIPC_WIRE_TRUNCATED;
    }
    if (out != NULL) {
        out->epoch = read_be64(buf);
        out->channel_id = read_be32(buf + 8);
        out->fec_type = buf[12];
        out->fec_k = buf[13];
        out->fec_n = buf[14];
        memcpy(out->session_key, buf + 15, OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES);
    }
    if (tags_len != NULL) {
        *tags_len = len - WSESSION_DATA_WIRE_SIZE;
    }
    WIRE_HIT(wsession_data_ok);
    return OIPC_WIRE_OK;
}

size_t oipc_wblock_hdr_wire_size(void)
{
    return WBLOCK_HDR_WIRE_SIZE;
}

oipc_wire_status oipc_wblock_hdr_decode(const uint8_t *buf, size_t len, oipc_wblock_hdr *out)
{
    if (len < WBLOCK_HDR_WIRE_SIZE) {
        WIRE_HIT(wblock_trunc);
        return OIPC_WIRE_TRUNCATED;
    }
    if (out != NULL) {
        out->packet_type = buf[0];
        out->data_nonce = read_be64(buf + 1);
    }
    WIRE_HIT(wblock_ok);
    return OIPC_WIRE_OK;
}

size_t oipc_wpacket_hdr_wire_size(void)
{
    return WPACKET_HDR_WIRE_SIZE;
}

oipc_wire_status oipc_wpacket_hdr_decode(const uint8_t *buf, size_t len, oipc_wpacket_hdr *out)
{
    if (len < WPACKET_HDR_WIRE_SIZE) {
        WIRE_HIT(wpacket_trunc);
        return OIPC_WIRE_TRUNCATED;
    }
    if (out != NULL) {
        out->flags = buf[0];
        out->packet_size = read_be16(buf + 1);
    }
    WIRE_HIT(wpacket_ok);
    return OIPC_WIRE_OK;
}