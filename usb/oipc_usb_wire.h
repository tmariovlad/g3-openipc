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

typedef struct {
    uint8_t wlan_idx;
    uint8_t antenna[OIPC_USB_RX_ANT_MAX];
    int8_t rssi[OIPC_USB_RX_ANT_MAX];
    int8_t noise[OIPC_USB_RX_ANT_MAX];
    uint16_t freq_mhz;
    uint8_t mcs_index;
    uint8_t bandwidth;
} oipc_usb_wrxfwd;

/*
 * Drop tags when oipc_usb_wfb_mpdu().take is zero (stable for host tests).
 * Values are unrelated to oipc_wire_status in the GPL-3.0 service.
 */
#define OIPC_USB_WFB_DROP_SHORT 1u
#define OIPC_USB_WFB_DROP_FRAME 2u
#define OIPC_USB_WFB_DROP_VENDOR 3u
#define OIPC_USB_WFB_DROP_SESSION 4u
#define OIPC_USB_WFB_DROP_NOTHING 5u

typedef struct oipc_usb_wfb_mpdu_out {
    unsigned char take;
    unsigned char why;
    const uint8_t *bytes;
    size_t nbytes;
} oipc_usb_wfb_mpdu_out;

size_t oipc_usb_wrxfwd_wire_size(void);

size_t oipc_usb_wrxfwd_encode(uint8_t *buf, size_t cap, const oipc_usb_wrxfwd *fwd);

/*
 * Apply the wfb-ng air filter to a captured 802.11 MPDU. On take, bytes/nbytes
 * span the encrypted/air payload after the 24-byte MAC header.
 */
oipc_usb_wfb_mpdu_out oipc_usb_wfb_mpdu(const uint8_t *mpdu, size_t len, uint32_t channel_id);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_WIRE_H */