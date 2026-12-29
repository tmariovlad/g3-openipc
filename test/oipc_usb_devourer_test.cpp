/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <errno.h>
#include <stdint.h>

#include "oipc_usb_devourer.h"
#include "oipc_usb_meta.h"
#include "stub_state.h"

using oipc_usb_devourer_stub::config;
using oipc_usb_devourer_stub::reset;
using oipc_usb_devourer_stub::stats;

int main()
{
    const char *dev = "/dev/null";
    const uint32_t channel_id = 0x12345678u;

    reset();
    config().fwd_open_fails = true;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -ENOMEM);
    assert(stats().fwd_open_calls == 1);
    assert(stats().fwd_close_calls == 0);

    reset();
    config().vid = 0x0001u;
    config().pid = 0x0002u;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -ENODEV);
    assert(stats().fwd_open_calls == 1);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);
    assert(stats().create_radio_calls == 0);

    reset();
    config().claim_rc = -1;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -EBUSY);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);
    assert(stats().create_radio_calls == 0);

    reset();
    config().signal_stop_on_install = true;
    config().init_returns = false;
    config().emit_packet = true;
    assert(oipc_usb_devourer_run(dev, channel_id, 44u, 40u, 5602u) == 0);
    assert(stats().fwd_channel_id == channel_id);
    assert(stats().fwd_udp_port == 5602u);
    assert(stats().radio_init_calls == 1);
    assert(stats().radio_stop_calls == 1);
    assert(stats().init_channel == 44u);
    assert(stats().init_channel_offset == 1u);
    assert(stats().init_width_mhz == 40u);
    assert(stats().pkt_forward_calls == 1);
    assert(stats().pkt_wifi_channel == 44u);
    assert(stats().pkt_width_mhz == 40u);
    assert(stats().pkt_phy_data_rate == 0x11u);
    assert(stats().pkt_phy_bw == 1u);
    assert(stats().pkt_phy_rssi0 == 75);
    assert(stats().pkt_phy_snr0 == 12);
    assert(stats().pkt_mpdu_len == 26u);
    assert(stats().pkt_mpdu_tail == 0xadu);
    assert(stats().pkt_fcs == 1u);
    assert(stats().pkt_crc == 0u);
    assert(stats().pkt_icv == 1u);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);

    reset();
    config().signal_stop_on_install = true;
    config().init_returns = false;
    config().emit_packet = false;
    assert(oipc_usb_devourer_run(dev, channel_id, 48u, 40u, 5604u) == 0);
    assert(stats().init_channel == 48u);
    assert(stats().init_channel_offset == 2u);
    assert(stats().init_width_mhz == 40u);

    reset();
    config().init_returns = true;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -EIO);
    assert(stats().radio_init_calls == 1);
    assert(stats().radio_stop_calls == 1);
    assert(stats().fwd_close_calls == 1);

    reset();
    config().init_throws = true;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -EIO);
    assert(stats().radio_init_calls == 1);
    assert(stats().radio_stop_calls == 1);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);

    reset();
    config().signal_stop_on_install = true;
    config().init_throws = true;
    config().init_throws_after_stop = true;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -EIO);
    assert(stats().radio_init_calls == 1);
    assert(stats().radio_stop_calls == 1);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);

    return 0;
}
