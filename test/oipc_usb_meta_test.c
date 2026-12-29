/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>

#include "oipc_usb_meta.h"

int main(void)
{
    oipc_usb_rx_phy phy;
    oipc_usb_wrxfwd fwd;

    assert(oipc_usb_wifi_channel_freq_mhz(36) == 5180);
    assert(oipc_usb_wifi_channel_freq_mhz(14) == 2484);

    assert(oipc_usb_desc_rate_to_mcs(0x0cu) == 0);
    assert(oipc_usb_desc_rate_to_mcs(0x11u) == 5);
    assert(oipc_usb_desc_rate_to_mcs(0x2cu) == 0);
    assert(oipc_usb_desc_rate_to_mcs(0x35u) == 9);
    assert(oipc_usb_desc_rate_to_mcs(6u) == 0);

    assert(oipc_usb_wifi_channel_offset(36, 40) == 1);
    assert(oipc_usb_wifi_channel_offset(40, 40) == 2);
    assert(oipc_usb_wifi_channel_offset(36, 20) == 0);

    phy.data_rate = 0x0cu;
    phy.bw = 1;
    phy.rssi_pwdb[0] = 50;
    phy.rssi_pwdb[1] = 0;
    phy.snr_half_db[0] = 20;
    phy.snr_half_db[1] = 0;
    oipc_usb_wrxfwd_from_phy(&phy, 36, 40, &fwd);
    assert(fwd.mcs_index == 0);
    assert(fwd.bandwidth == 40);
    assert(fwd.freq_mhz == 5180);
    assert(fwd.rssi[0] == (int8_t)(50 - 110));
    assert(fwd.noise[0] == (int8_t)((50 - 110) - 10));
    assert(fwd.antenna[0] == 0);
    assert(fwd.antenna[1] == 0xff);

    phy.rssi_pwdb[0] = 10;
    phy.snr_half_db[0] = 127;
    oipc_usb_wrxfwd_from_phy(&phy, 36, 40, &fwd);
    assert(fwd.noise[0] == -128);

    return 0;
}