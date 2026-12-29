/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_pkt.h"

#include <errno.h>

int oipc_usb_pkt_forward(oipc_usb_fwd *fwd, const oipc_usb_rx_phy *phy, uint8_t wifi_channel, unsigned width_mhz,
                         const uint8_t *mpdu, size_t mpdu_len, int fcs_present, int crc_err, int icv_err)
{
    oipc_usb_wrxfwd meta;

    if (fwd == NULL || phy == NULL || mpdu == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (mpdu_len == 0 || crc_err || icv_err) {
        return 0;
    }
    oipc_usb_wrxfwd_from_phy(phy, wifi_channel, width_mhz, &meta);
    return oipc_usb_fwd_frame(fwd, &meta, mpdu, mpdu_len, fcs_present);
}