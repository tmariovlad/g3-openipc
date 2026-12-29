/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OIPC_USB_META_H
#define OIPC_USB_META_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "oipc_usb_wire.h"

/* Chip PHY-status fields as filled by devourer (pwdb in rssi[], half-dB SNR). */
typedef struct {
    uint16_t data_rate;
    uint8_t bw;
    uint8_t rssi_pwdb[OIPC_USB_RX_ANT_MAX];
    int8_t snr_half_db[OIPC_USB_RX_ANT_MAX];
} oipc_usb_rx_phy;

uint16_t oipc_usb_wifi_channel_freq_mhz(uint8_t channel);
uint8_t oipc_usb_desc_rate_to_mcs(uint16_t data_rate);
uint8_t oipc_usb_phy_bw_to_mhz(uint8_t bw, unsigned configured_mhz);
uint8_t oipc_usb_wifi_channel_offset(uint8_t channel, unsigned width_mhz);

void oipc_usb_wrxfwd_from_phy(const oipc_usb_rx_phy *phy, uint8_t wifi_channel, unsigned width_mhz,
                              oipc_usb_wrxfwd *out);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_META_H */