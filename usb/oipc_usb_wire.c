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

/* 802.11 data/RTS ToDS MPDU layout used on the wfb-ng air link. */
enum {
    WFB80211_MAC_LEN = 24,
    WFB80211_DA = 4,
    WFB80211_SA = 10,
    WFB80211_BSSID = 16,
    WFB80211_OUI_HI = 10,
    WFB80211_OUI_LO = 11,
    WFB80211_SA_ID = 12,
    WFB80211_BSS_ID = 18,
    WFB80211_OUI_A = 0x57u,
    WFB80211_OUI_B = 0x42u,
    WFB80211_FC_DATA = 0x08u,
    WFB80211_FC_RTS = 0xb4u,
    WFB80211_FC1_TODS = 0x01u,
};

static const uint8_t wfb80211_bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static oipc_usb_wfb_mpdu_out drop(unsigned char why)
{
    oipc_usb_wfb_mpdu_out out = {.take = 0, .why = why, .bytes = NULL, .nbytes = 0};

    return out;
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

oipc_usb_wfb_mpdu_out oipc_usb_wfb_mpdu(const uint8_t *mpdu, size_t len, uint32_t channel_id)
{
    uint8_t fc0;
    uint8_t fc1;

    if (mpdu == NULL) {
        return drop(OIPC_USB_WFB_DROP_SHORT);
    }
    if (len < WFB80211_MAC_LEN) {
        return drop(OIPC_USB_WFB_DROP_SHORT);
    }

    fc0 = mpdu[0];
    fc1 = mpdu[1];
    if (fc1 != WFB80211_FC1_TODS || (fc0 != WFB80211_FC_DATA && fc0 != WFB80211_FC_RTS)) {
        return drop(OIPC_USB_WFB_DROP_FRAME);
    }
    if (memcmp(mpdu + WFB80211_DA, wfb80211_bcast, sizeof(wfb80211_bcast)) != 0) {
        return drop(OIPC_USB_WFB_DROP_FRAME);
    }
    if (mpdu[WFB80211_OUI_HI] != WFB80211_OUI_A || mpdu[WFB80211_OUI_LO] != WFB80211_OUI_B) {
        return drop(OIPC_USB_WFB_DROP_VENDOR);
    }
    if (rd_be32(mpdu + WFB80211_SA_ID) != channel_id) {
        return drop(OIPC_USB_WFB_DROP_SESSION);
    }
    if (rd_be32(mpdu + WFB80211_BSS_ID) != channel_id) {
        return drop(OIPC_USB_WFB_DROP_SESSION);
    }
    if (len <= WFB80211_MAC_LEN) {
        return drop(OIPC_USB_WFB_DROP_NOTHING);
    }

    return (oipc_usb_wfb_mpdu_out){
        .take = 1,
        .why = 0,
        .bytes = mpdu + WFB80211_MAC_LEN,
        .nbytes = len - WFB80211_MAC_LEN,
    };
}