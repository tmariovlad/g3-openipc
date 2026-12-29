/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OIPC_USB_FWD_H
#define OIPC_USB_FWD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "oipc_usb_wire.h"

typedef struct oipc_usb_fwd oipc_usb_fwd;

/*
 * UDP datagrams to 127.0.0.1:udp_port with wrxfwd header + wfb-ng air payload
 * (802.11 header stripped). Datagram layout matches wfb-ng Forwarder; no dedup.
 */
oipc_usb_fwd *oipc_usb_fwd_open(uint32_t channel_id, uint16_t udp_port);
void oipc_usb_fwd_close(oipc_usb_fwd *fwd);

/*
 * ieee80211 is a full 802.11 MPDU. ieee_len may include a trailing FCS; set
 * fcs_present when four FCS bytes are appended.
 */
int oipc_usb_fwd_frame(oipc_usb_fwd *fwd, const oipc_usb_wrxfwd *meta, const uint8_t *ieee80211, size_t ieee_len,
                       int fcs_present);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_FWD_H */