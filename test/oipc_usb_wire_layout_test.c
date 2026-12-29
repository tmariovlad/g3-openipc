/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "oipc_wire.h"
#include "oipc_usb_wire.h"

int main(void)
{
    unsigned i;

    assert(oipc_usb_wrxfwd_wire_size() == oipc_wrxfwd_wire_size());
    assert(oipc_usb_wrxfwd_wire_size() == 17u);
    assert(sizeof(oipc_usb_wrxfwd) == sizeof(oipc_wrxfwd));
    assert(offsetof(oipc_usb_wrxfwd, wlan_idx) == offsetof(oipc_wrxfwd, wlan_idx));
    assert(offsetof(oipc_usb_wrxfwd, freq_mhz) == offsetof(oipc_wrxfwd, freq_mhz));
    assert(offsetof(oipc_usb_wrxfwd, bandwidth) == offsetof(oipc_wrxfwd, bandwidth));

    oipc_usb_wrxfwd enc = {
        .wlan_idx = 1,
        .antenna = {0, 1, 0xff, 0xff},
        .rssi = {-50, -60, -127, -127},
        .noise = {10, 11, 127, 127},
        .freq_mhz = 5180,
        .mcs_index = 7,
        .bandwidth = 80,
    };
    uint8_t wire[32];
    assert(oipc_usb_wrxfwd_encode(wire, sizeof(wire), &enc) == 17u);

    oipc_wrxfwd dec;
    assert(oipc_wrxfwd_decode(wire, 17, &dec) == OIPC_WIRE_OK);
    assert(dec.wlan_idx == enc.wlan_idx);
    assert(dec.freq_mhz == enc.freq_mhz);
    assert(dec.mcs_index == enc.mcs_index);
    assert(dec.bandwidth == enc.bandwidth);
    for (i = 0; i < OIPC_USB_RX_ANT_MAX; ++i) {
        assert(dec.antenna[i] == enc.antenna[i]);
        assert(dec.rssi[i] == enc.rssi[i]);
        assert(dec.noise[i] == enc.noise[i]);
    }

    return 0;
}