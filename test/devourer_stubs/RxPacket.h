/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_RXPACKET_H
#define TEST_DEVOURER_STUBS_RXPACKET_H

#include <cstdint>
#include <vector>

struct rx_pkt_attrib {
    uint16_t data_rate = 0;
    uint8_t bw = 0;
    uint8_t rssi[4] = {0, 0, 0, 0};
    int8_t snr[4] = {0, 0, 0, 0};
    bool fcs_present = false;
    bool crc_err = false;
    bool icv_err = false;
};

struct Packet {
    std::vector<uint8_t> Data;
    rx_pkt_attrib RxAtrib;
};

#endif
