/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * wrxfwd wire layout and wfb-ng air-frame filter for the GPL-2.0 usb forwarder.
 * wrxfwd layout matches wfb-ng wrxfwd_t; this header must not include any AGPL
 * or GPL-3.0 file from this repository.
 */
#ifndef OIPC_USB_WIRE_H
#define OIPC_USB_WIRE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OIPC_USB_RX_ANT_MAX 4u

#define OIPC_USB_IEEE80211_HDR_LEN 24u
#define OIPC_USB_IEEE80211_MAC_PREFIX_0 0x57u
#define OIPC_USB_IEEE80211_MAC_PREFIX_1 0x42u
#define OIPC_USB_IEEE80211_FC0_DATA 0x08u
#define OIPC_USB_IEEE80211_FC0_RTS 0xb4u
#define OIPC_USB_IEEE80211_FC1_TODS 0x01u
#define OIPC_USB_IEEE80211_SRC_MAC_PREFIX_OFF 10u
#define OIPC_USB_IEEE80211_CHANNEL_ID_OFF 12u
#define OIPC_USB_IEEE80211_BSSID_CHANNEL_ID_OFF 18u

typedef enum {
    OIPC_USB_WIRE_OK = 0,
    OIPC_USB_WIRE_TRUNCATED,
    OIPC_USB_WIRE_BAD_FRAME,
    OIPC_USB_WIRE_BAD_MAC,
    OIPC_USB_WIRE_BAD_CHANNEL,
} oipc_usb_wire_status;

typedef struct {
    uint8_t wlan_idx;
    uint8_t antenna[OIPC_USB_RX_ANT_MAX];
    int8_t rssi[OIPC_USB_RX_ANT_MAX];
    int8_t noise[OIPC_USB_RX_ANT_MAX];
    uint16_t freq_mhz;
    uint8_t mcs_index;
    uint8_t bandwidth;
} oipc_usb_wrxfwd;

size_t oipc_usb_wrxfwd_wire_size(void);

size_t oipc_usb_wrxfwd_encode(uint8_t *buf, size_t cap, const oipc_usb_wrxfwd *fwd);

oipc_usb_wire_status oipc_usb_ieee80211_match(const uint8_t *buf, size_t len, uint32_t channel_id);

oipc_usb_wire_status oipc_usb_ieee80211_payload(const uint8_t *buf, size_t len, uint32_t channel_id,
                                                  const uint8_t **payload, size_t *payload_len);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_WIRE_H */