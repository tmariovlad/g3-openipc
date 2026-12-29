/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_STUB_STATE_H
#define TEST_DEVOURER_STUBS_STUB_STATE_H

#include <cstddef>
#include <cstdint>

namespace oipc_usb_devourer_stub {

struct Config {
    int libusb_init_rc = 0;
    int libusb_wrap_rc = 0;
    int libusb_desc_rc = 0;
    uint16_t vid = 0x0bdau;
    uint16_t pid = 0xa81au;
    int claim_rc = 0;
    bool create_radio = true;
    bool signal_stop_on_install = false;
    bool init_throws = false;
    bool init_throws_after_stop = false;
    bool init_returns = true;
    bool emit_packet = false;
    bool fwd_open_fails = false;
};

struct Stats {
    int fwd_open_calls = 0;
    int fwd_close_calls = 0;
    int pkt_forward_calls = 0;
    int libusb_close_calls = 0;
    int libusb_exit_calls = 0;
    int claim_calls = 0;
    int create_radio_calls = 0;
    int radio_init_calls = 0;
    int radio_stop_calls = 0;
    int install_signal_calls = 0;
    uint8_t init_channel = 0;
    uint8_t init_channel_offset = 0;
    unsigned init_width_mhz = 0;
    uint32_t fwd_channel_id = 0;
    uint16_t fwd_udp_port = 0;
    uint8_t pkt_wifi_channel = 0;
    unsigned pkt_width_mhz = 0;
    uint8_t pkt_phy_data_rate = 0;
    uint8_t pkt_phy_bw = 0;
    int8_t pkt_phy_rssi0 = 0;
    int8_t pkt_phy_snr0 = 0;
    size_t pkt_mpdu_len = 0;
    uint8_t pkt_mpdu_tail = 0;
    uint8_t pkt_fcs = 0;
    uint8_t pkt_crc = 0;
    uint8_t pkt_icv = 0;
};

void reset();
Config &config();
Stats &stats();

} /* namespace oipc_usb_devourer_stub */

#endif
