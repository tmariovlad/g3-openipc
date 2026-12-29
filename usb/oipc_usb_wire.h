/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * UDP forwarder header and 802.11 MPDU filter for the GPL-2.0 usb program only.
 * Field sizes match the wfb-ng forwarder datagram documented in upstream
 * wifibroadcast.hpp (wrxfwd_t); parity with the AGPL/GPL-3.0 service is checked
 * in test/oipc_usb_wire_layout_test.c against include/oipc_wire.h.
 */
#ifndef OIPC_USB_WIRE_H
#define OIPC_USB_WIRE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OIPC_USB_RX_ANT_MAX 4u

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