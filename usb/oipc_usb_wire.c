/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_wire.h"

#include <string.h>

enum {
    WRXFWD_WIRE_SIZE = 1u + OIPC_USB_RX_ANT_MAX + OIPC_USB_RX_ANT_MAX + OIPC_USB_RX_ANT_MAX + 2u + 1u + 1u
};

static void write_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint32_t load_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

enum {
    IEEE80211_HDR_LEN = 24u,
    IEEE80211_ADDR_LEN = 6u,
    IEEE80211_FC0_DATA = 0x08u,
    IEEE80211_FC0_RTS = 0xb4u,
    IEEE80211_FC1_TODS = 0x01u,
    WFB_PREFIX_0 = 0x57u,
    WFB_PREFIX_1 = 0x42u
};

typedef struct {
    uint8_t fc0;
    uint8_t fc1;
    const uint8_t *receiver;
    const uint8_t *source;
    const uint8_t *bssid;
} ieee80211_addrs;

static int ieee80211_split(const uint8_t *buf, size_t len, ieee80211_addrs *out)
{
    if (len < IEEE80211_HDR_LEN || out == NULL) {
        return 0;
    }
    out->fc0 = buf[0];
    out->fc1 = buf[1];
    out->receiver = buf + 4;
    out->source = buf + 10;
    out->bssid = buf + 16;
    return 1;
}

static int ieee80211_receiver_is_broadcast(const uint8_t *receiver)
{
    unsigned i;
    for (i = 0; i < IEEE80211_ADDR_LEN; ++i) {
        if (receiver[i] != 0xffu) {
            return 0;
        }
    }
    return 1;
}

static int ieee80211_fc_allowed(uint8_t fc0, uint8_t fc1)
{
    return fc1 == IEEE80211_FC1_TODS && (fc0 == IEEE80211_FC0_DATA || fc0 == IEEE80211_FC0_RTS);
}

static uint32_t channel_id_from_mac(const uint8_t *mac)
{
    return load_be32(mac + 2);
}

size_t oipc_usb_wrxfwd_wire_size(void)
{
    return WRXFWD_WIRE_SIZE;
}

size_t oipc_usb_wrxfwd_encode(uint8_t *buf, size_t cap, const oipc_usb_wrxfwd *fwd)
{
    if (cap < WRXFWD_WIRE_SIZE || fwd == NULL) {
        return 0;
    }
    buf[0] = fwd->wlan_idx;
    memcpy(buf + 1, fwd->antenna, OIPC_USB_RX_ANT_MAX);
    memcpy(buf + 1u + OIPC_USB_RX_ANT_MAX, fwd->rssi, OIPC_USB_RX_ANT_MAX);
    memcpy(buf + 1u + 2u * OIPC_USB_RX_ANT_MAX, fwd->noise, OIPC_USB_RX_ANT_MAX);
    write_be16(buf + 1u + 3u * OIPC_USB_RX_ANT_MAX, fwd->freq_mhz);
    buf[1u + 3u * OIPC_USB_RX_ANT_MAX + 2u] = fwd->mcs_index;
    buf[1u + 3u * OIPC_USB_RX_ANT_MAX + 3u] = fwd->bandwidth;
    return WRXFWD_WIRE_SIZE;
}

static int wfb_fc_accepted(uint8_t fc0, uint8_t fc1)
{
    return ieee80211_fc_allowed(fc0, fc1);
}

static int src_has_wfb_prefix(const uint8_t *source)
{
    return source[0] == WFB_PREFIX_0 && source[1] == WFB_PREFIX_1;
}

oipc_usb_wire_status oipc_usb_ieee80211_match(const uint8_t *buf, size_t len, uint32_t channel_id)
{
    ieee80211_addrs f;
    if (!ieee80211_split(buf, len, &f)) {
        return OIPC_USB_WIRE_TRUNCATED;
    }
    if (!wfb_fc_accepted(f.fc0, f.fc1)) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (!ieee80211_receiver_is_broadcast(f.receiver)) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (!src_has_wfb_prefix(f.source)) {
        return OIPC_USB_WIRE_BAD_MAC;
    }
    if (channel_id_from_mac(f.source) != channel_id || channel_id_from_mac(f.bssid) != channel_id) {
        return OIPC_USB_WIRE_BAD_CHANNEL;
    }
    return OIPC_USB_WIRE_OK;
}

oipc_usb_wire_status oipc_usb_ieee80211_payload(const uint8_t *buf, size_t len, uint32_t channel_id,
                                                const uint8_t **payload, size_t *payload_len)
{
    oipc_usb_wire_status st = oipc_usb_ieee80211_match(buf, len, channel_id);
    if (st != OIPC_USB_WIRE_OK) {
        return st;
    }
    if (len <= IEEE80211_HDR_LEN) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (payload != NULL) {
        *payload = buf + IEEE80211_HDR_LEN;
    }
    if (payload_len != NULL) {
        *payload_len = len - IEEE80211_HDR_LEN;
    }
    return OIPC_USB_WIRE_OK;
}