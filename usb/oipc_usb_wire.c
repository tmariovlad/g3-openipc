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

/* 802.11 addresses and frame-control bytes used by wfb-ng over the air. */
enum {
    USB_WFB_HDR_LEN = 24,
    USB_WFB_FC0_OFF = 0,
    USB_WFB_FC1_OFF = 1,
    USB_WFB_RA_OFF = 4,
    USB_WFB_TA_OFF = 10,
    USB_WFB_BSSID_OFF = 16,
    USB_WFB_CHANNEL_TA_OFF = 12,
    USB_WFB_CHANNEL_BSSID_OFF = 18,
    USB_WFB_ADDR_LEN = 6,
    USB_WFB_PREFIX_A = 0x57u,
    USB_WFB_PREFIX_B = 0x42u,
    USB_WFB_FC0_DATA = 0x08u,
    USB_WFB_FC0_RTS = 0xb4u,
    USB_WFB_FC1_TODS = 0x01u,
};

static const uint8_t usb_wfb_broadcast[USB_WFB_ADDR_LEN] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}


static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int is_supported_fc(uint8_t fc0, uint8_t fc1)
{
    if (fc1 != USB_WFB_FC1_TODS) {
        return 0;
    }
    return (fc0 == USB_WFB_FC0_DATA || fc0 == USB_WFB_FC0_RTS);
}

static int is_broadcast_ra(const uint8_t *addr)
{
    return memcmp(addr, usb_wfb_broadcast, sizeof(usb_wfb_broadcast)) == 0;
}

static int has_wfb_prefix(const uint8_t *addr)
{
    return addr[0] == USB_WFB_PREFIX_A && addr[1] == USB_WFB_PREFIX_B;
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

const uint8_t *oipc_usb_wfb_payload(const uint8_t *mpdu, size_t len, uint32_t channel_id, size_t *payload_len)
{
    if (payload_len != NULL) {
        *payload_len = 0;
    }

    if (mpdu == NULL || len <= USB_WFB_HDR_LEN) {
        return NULL;
    }

    if (!is_supported_fc(mpdu[USB_WFB_FC0_OFF], mpdu[USB_WFB_FC1_OFF])) {
        return NULL;
    }
    if (!is_broadcast_ra(mpdu + USB_WFB_RA_OFF)) {
        return NULL;
    }
    if (!has_wfb_prefix(mpdu + USB_WFB_TA_OFF) || !has_wfb_prefix(mpdu + USB_WFB_BSSID_OFF)) {
        return NULL;
    }
    if (rd_be32(mpdu + USB_WFB_CHANNEL_TA_OFF) != channel_id) {
        return NULL;
    }
    if (rd_be32(mpdu + USB_WFB_CHANNEL_BSSID_OFF) != channel_id) {
        return NULL;
    }

    if (payload_len != NULL) {
        *payload_len = len - USB_WFB_HDR_LEN;
    }

    return mpdu + USB_WFB_HDR_LEN;
}