/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OIPC_USB_PKT_H
#define OIPC_USB_PKT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "oipc_usb_fwd.h"
#include "oipc_usb_meta.h"

/*
 * Forward one received MPDU after CRC/ICV checks. Returns 1 when a datagram was
 * sent, 0 when filtered or dropped silently, -1 on error with errno set.
 */
int oipc_usb_pkt_forward(oipc_usb_fwd *fwd, const oipc_usb_rx_phy *phy, uint8_t wifi_channel, unsigned width_mhz,
                         const uint8_t *mpdu, size_t mpdu_len, int fcs_present, int crc_err, int icv_err);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_PKT_H */