/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <errno.h>
#include <stdint.h>

#include "oipc_usb_devourer.h"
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
    assert(oipc_usb_devourer_run(dev, channel_id, 44u, 40u, 5600u) == 0);
    assert(stats().radio_init_calls == 1);
    assert(stats().radio_stop_calls == 1);
    assert(stats().init_channel == 44u);
    assert(stats().init_width_mhz == 40u);
    assert(stats().pkt_forward_calls == 1);
    assert(stats().pkt_fcs == 1u);
    assert(stats().pkt_crc == 0u);
    assert(stats().pkt_icv == 1u);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);

    reset();
    config().init_throws = true;
    assert(oipc_usb_devourer_run(dev, channel_id, 36u, 20u, 5600u) == -EIO);
    assert(stats().radio_init_calls == 1);
    assert(stats().radio_stop_calls == 1);
    assert(stats().fwd_close_calls == 1);
    assert(stats().libusb_close_calls == 1);
    assert(stats().libusb_exit_calls == 1);

    return 0;
}
