/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_wire.h"

#include <string.h>

enum {
    WRXFWD_WIRE_SIZE = 1u + OIPC_USB_RX_ANT_MAX + OIPC_USB_RX_ANT_MAX + OIPC_USB_RX_ANT_MAX + 2u + 1u + 1u,
};

static const uint8_t ieee80211_broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static void write_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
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

static oipc_usb_wire_status ieee80211_check_layout(const uint8_t *buf, size_t len)
{
    if (len < OIPC_USB_IEEE80211_HDR_LEN) {
        return OIPC_USB_WIRE_TRUNCATED;
    }
    if ((buf[0] != OIPC_USB_IEEE80211_FC0_DATA && buf[0] != OIPC_USB_IEEE80211_FC0_RTS) ||
        buf[1] != OIPC_USB_IEEE80211_FC1_TODS) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (memcmp(buf + 4, ieee80211_broadcast, sizeof(ieee80211_broadcast)) != 0) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (buf[OIPC_USB_IEEE80211_SRC_MAC_PREFIX_OFF] != OIPC_USB_IEEE80211_MAC_PREFIX_0 ||
        buf[OIPC_USB_IEEE80211_SRC_MAC_PREFIX_OFF + 1u] != OIPC_USB_IEEE80211_MAC_PREFIX_1) {
        return OIPC_USB_WIRE_BAD_MAC;
    }
    return OIPC_USB_WIRE_OK;
}

oipc_usb_wire_status oipc_usb_ieee80211_match(const uint8_t *buf, size_t len, uint32_t channel_id)
{
    oipc_usb_wire_status st = ieee80211_check_layout(buf, len);
    if (st != OIPC_USB_WIRE_OK) {
        return st;
    }
    if (read_be32(buf + OIPC_USB_IEEE80211_CHANNEL_ID_OFF) != channel_id) {
        return OIPC_USB_WIRE_BAD_CHANNEL;
    }
    if (read_be32(buf + OIPC_USB_IEEE80211_BSSID_CHANNEL_ID_OFF) != channel_id) {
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
    if (len <= OIPC_USB_IEEE80211_HDR_LEN) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (payload != NULL) {
        *payload = buf + OIPC_USB_IEEE80211_HDR_LEN;
    }
    if (payload_len != NULL) {
        *payload_len = len - OIPC_USB_IEEE80211_HDR_LEN;
    }
    return OIPC_USB_WIRE_OK;
}