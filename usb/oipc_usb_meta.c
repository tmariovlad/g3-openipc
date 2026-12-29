/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_meta.h"

#include <stddef.h>

enum {
    DESC_RATEMCS0 = 0x0cu,
    DESC_RATEVHTSS1MCS0 = 0x2cu,
    PWDB_OFFSET_DBM = 110,
};

uint16_t oipc_usb_wifi_channel_freq_mhz(uint8_t channel)
{
    if (channel >= 1 && channel <= 14) {
        if (channel == 14) {
            return 2484;
        }
        return (uint16_t)(2407 + channel * 5);
    }
    return (uint16_t)(5000 + channel * 5);
}

uint8_t oipc_usb_desc_rate_to_mcs(uint16_t data_rate)
{
    if (data_rate >= DESC_RATEVHTSS1MCS0 && data_rate < 0x80u) {
        return (uint8_t)((data_rate - DESC_RATEVHTSS1MCS0) % 10u);
    }
    if (data_rate >= DESC_RATEMCS0 && data_rate <= 0x1bu) {
        return (uint8_t)(data_rate - DESC_RATEMCS0);
    }
    return 0;
}

uint8_t oipc_usb_phy_bw_to_mhz(uint8_t bw, unsigned configured_mhz)
{
    switch (bw) {
    case 0:
        return 20;
    case 1:
        return 40;
    case 2:
        return 80;
    default:
        return (uint8_t)configured_mhz;
    }
}

uint8_t oipc_usb_wifi_channel_offset(uint8_t channel, unsigned width_mhz)
{
    if (width_mhz < 40) {
        return 0;
    }
    if (channel >= 1 && channel <= 14) {
        if (channel == 14) {
            return 0;
        }
        const int up_ok = channel + 4 <= 13;
        const int dn_ok = channel >= 5;
        if (up_ok && !dn_ok) {
            return 1;
        }
        if (dn_ok && !up_ok) {
            return 2;
        }
        return 1;
    }
    if (channel < 16) {
        return 0;
    }
    {
        const int anchor = channel >= 149 ? 149 : 36;
        const int rel = (int)channel - anchor;
        if (rel < 0 || rel % 4 != 0) {
            return 0;
        }
        return (rel % 8 == 0) ? 1u : 2u;
    }
}

static int8_t pwdb_to_dbm(uint8_t pwdb)
{
    return (int8_t)((int)pwdb - PWDB_OFFSET_DBM);
}

static int8_t noise_dbm(int8_t rssi_dbm, int8_t snr_half_db)
{
    int noise;

    if (snr_half_db == 0) {
        return rssi_dbm;
    }
    noise = (int)rssi_dbm - (snr_half_db / 2);
    if (noise > 127) {
        return 127;
    }
    if (noise < -128) {
        return -128;
    }
    return (int8_t)noise;
}

void oipc_usb_wrxfwd_from_phy(const oipc_usb_rx_phy *phy, uint8_t wifi_channel, unsigned width_mhz,
                              oipc_usb_wrxfwd *out)
{
    unsigned i;

    if (phy == NULL || out == NULL) {
        return;
    }
    out->wlan_idx = 0;
    for (i = 0; i < OIPC_USB_RX_ANT_MAX; ++i) {
        if (i < 2 && phy->rssi_pwdb[i] != 0) {
            const int8_t rssi_dbm = pwdb_to_dbm(phy->rssi_pwdb[i]);
            out->antenna[i] = (uint8_t)i;
            out->rssi[i] = rssi_dbm;
            out->noise[i] = noise_dbm(rssi_dbm, phy->snr_half_db[i]);
        } else {
            out->antenna[i] = 0xff;
            out->rssi[i] = (int8_t)-128;
            out->noise[i] = 127;
        }
    }
    out->freq_mhz = oipc_usb_wifi_channel_freq_mhz(wifi_channel);
    out->mcs_index = oipc_usb_desc_rate_to_mcs(phy->data_rate);
    out->bandwidth = oipc_usb_phy_bw_to_mhz(phy->bw, width_mhz);
}