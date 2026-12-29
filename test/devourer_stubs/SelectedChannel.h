/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_SELECTEDCHANNEL_H
#define TEST_DEVOURER_STUBS_SELECTEDCHANNEL_H

#include <cstdint>

enum ChannelWidth_t {
    CHANNEL_WIDTH_20 = 0,
    CHANNEL_WIDTH_40 = 1,
    CHANNEL_WIDTH_80 = 2,
};

struct SelectedChannel {
    uint8_t Channel = 0;
    uint8_t ChannelOffset = 0;
    ChannelWidth_t ChannelWidth = CHANNEL_WIDTH_20;
};

#endif
