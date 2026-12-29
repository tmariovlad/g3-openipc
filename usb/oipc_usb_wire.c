/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_wire.h"

#include <string.h>

/*
 * Packed UDP meta header prepended by wfb-ng's rx forwarder (radiotap-derived
 * fields as wire bytes). Layout: wlan_idx(1) + antenna[4] + rssi[4] + noise[4]
 * + freq_be16(2) + mcs(1) + bandwidth(1).
 */
enum {
    USB_FWD_OFF_WLAN = 0,
    USB_FWD_OFF_ANT = 1,
    USB_FWD_OFF_RSSI = USB_FWD_OFF_ANT + OIPC_USB_RX_ANT_MAX,
    USB_FWD_OFF_NOISE = USB_FWD_OFF_RSSI + OIPC_USB_RX_ANT_MAX,
    USB_FWD_OFF_FREQ = USB_FWD_OFF_NOISE + OIPC_USB_RX_ANT_MAX,
    USB_FWD_OFF_MCS = USB_FWD_OFF_FREQ + 2,
    USB_FWD_OFF_BW = USB_FWD_OFF_MCS + 1,
    USB_FWD_HDR_LEN = USB_FWD_OFF_BW + 1,
};

/* 802.11 MAC header bytes used by the wfb-ng air filter (ToDS data / ToDS RTS). */
enum {
    DOT11_FC0 = 0,
    DOT11_FC1 = 1,
    DOT11_ADDR1 = 4,
    DOT11_ADDR2 = 10,
    DOT11_ADDR3 = 16,
    DOT11_MPDU_HDR = 24,
    DOT11_ADDR_WIDTH = 6,
    DOT11_FC0_DATA = 0x08u,
    DOT11_FC0_RTS = 0xb4u,
    DOT11_FC1_TODS = 0x01u,
    WFB_ETHERTYPE_MAC0 = 0x57u,
    WFB_ETHERTYPE_MAC1 = 0x42u,
    WFB_LINK_ID_OFF = 2,
};

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

size_t oipc_usb_wrxfwd_wire_size(void)
{
    return USB_FWD_HDR_LEN;
}

size_t oipc_usb_wrxfwd_encode(uint8_t *buf, size_t cap, const oipc_usb_wrxfwd *fwd)
{
    if (cap < USB_FWD_HDR_LEN || fwd == NULL) {
        return 0;
    }
    buf[USB_FWD_OFF_WLAN] = fwd->wlan_idx;
    memcpy(buf + USB_FWD_OFF_ANT, fwd->antenna, OIPC_USB_RX_ANT_MAX);
    memcpy(buf + USB_FWD_OFF_RSSI, fwd->rssi, OIPC_USB_RX_ANT_MAX);
    memcpy(buf + USB_FWD_OFF_NOISE, fwd->noise, OIPC_USB_RX_ANT_MAX);
    put_be16(buf + USB_FWD_OFF_FREQ, fwd->freq_mhz);
    buf[USB_FWD_OFF_MCS] = fwd->mcs_index;
    buf[USB_FWD_OFF_BW] = fwd->bandwidth;
    return USB_FWD_HDR_LEN;
}

static int dot11_addr_all_ff(const uint8_t *addr)
{
    unsigned n;

    for (n = 0; n < DOT11_ADDR_WIDTH; ++n) {
        if (addr[n] != 0xffu) {
            return 0;
        }
    }
    return 1;
}

static int dot11_fc_is_wfb_data_or_rts(uint8_t fc0, uint8_t fc1)
{
    if (fc1 != DOT11_FC1_TODS) {
        return 0;
    }
    return fc0 == DOT11_FC0_DATA || fc0 == DOT11_FC0_RTS;
}

static uint32_t wfb_link_id_from_addr(const uint8_t *addr)
{
    return get_be32(addr + WFB_LINK_ID_OFF);
}

oipc_usb_wire_status oipc_usb_ieee80211_match(const uint8_t *buf, size_t len, uint32_t channel_id)
{
    uint32_t id_src;
    uint32_t id_bss;

    if (len < DOT11_MPDU_HDR) {
        return OIPC_USB_WIRE_TRUNCATED;
    }
    if (!dot11_fc_is_wfb_data_or_rts(buf[DOT11_FC0], buf[DOT11_FC1])) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (!dot11_addr_all_ff(buf + DOT11_ADDR1)) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (buf[DOT11_ADDR2] != WFB_ETHERTYPE_MAC0 || buf[DOT11_ADDR2 + 1] != WFB_ETHERTYPE_MAC1) {
        return OIPC_USB_WIRE_BAD_MAC;
    }
    id_src = wfb_link_id_from_addr(buf + DOT11_ADDR2);
    id_bss = wfb_link_id_from_addr(buf + DOT11_ADDR3);
    if (id_src != channel_id || id_bss != channel_id) {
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
    if (len <= DOT11_MPDU_HDR) {
        return OIPC_USB_WIRE_BAD_FRAME;
    }
    if (payload != NULL) {
        *payload = buf + DOT11_MPDU_HDR;
    }
    if (payload_len != NULL) {
        *payload_len = len - DOT11_MPDU_HDR;
    }
    return OIPC_USB_WIRE_OK;
}