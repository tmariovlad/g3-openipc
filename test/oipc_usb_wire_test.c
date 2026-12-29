/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "oipc_usb_wire.h"

static void make_frame(uint8_t *frame, size_t cap, uint32_t channel_id, const uint8_t *payload, size_t payload_len)
{
    assert(cap >= 24u + payload_len);
    memset(frame, 0, 24u);
    frame[0] = 0x08u;
    frame[1] = 0x01u;
    memset(frame + 4, 0xff, 6u);
    frame[10] = 0x57u;
    frame[11] = 0x42u;
    frame[12] = (uint8_t)(channel_id >> 24);
    frame[13] = (uint8_t)(channel_id >> 16);
    frame[14] = (uint8_t)(channel_id >> 8);
    frame[15] = (uint8_t)channel_id;
    frame[16] = 0x57u;
    frame[17] = 0x42u;
    frame[18] = frame[12];
    frame[19] = frame[13];
    frame[20] = frame[14];
    frame[21] = frame[15];
    memcpy(frame + 24u, payload, payload_len);
}

int main(void)
{
    const uint32_t channel_id = 0x12345678u;
    const uint8_t payload[] = {0xaa, 0xbb, 0xcc};
    uint8_t frame[64];
    const uint8_t *data = NULL;
    size_t data_len = 0;

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    assert(oipc_usb_ieee80211_match(frame, 24u + sizeof(payload), channel_id) == OIPC_USB_WIRE_OK);
    assert(oipc_usb_ieee80211_payload(frame, 24u + sizeof(payload), channel_id, &data, &data_len) == OIPC_USB_WIRE_OK);
    assert(data_len == sizeof(payload));
    assert(memcmp(data, payload, sizeof(payload)) == 0);

    frame[0] = 0x88u;
    assert(oipc_usb_ieee80211_match(frame, 24u + sizeof(payload), channel_id) == OIPC_USB_WIRE_BAD_FRAME);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[4] = 0xfeu;
    assert(oipc_usb_ieee80211_match(frame, 24u + sizeof(payload), channel_id) == OIPC_USB_WIRE_BAD_FRAME);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[10] = 0x58u;
    assert(oipc_usb_ieee80211_match(frame, 24u + sizeof(payload), channel_id) == OIPC_USB_WIRE_BAD_MAC);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[21] ^= 0x01u;
    assert(oipc_usb_ieee80211_match(frame, 24u + sizeof(payload), channel_id) == OIPC_USB_WIRE_BAD_CHANNEL);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[15] ^= 0x01u;
    assert(oipc_usb_ieee80211_match(frame, 24u + sizeof(payload), channel_id) == OIPC_USB_WIRE_BAD_CHANNEL);

    assert(oipc_usb_ieee80211_match(frame, 23u, channel_id) == OIPC_USB_WIRE_TRUNCATED);

    make_frame(frame, sizeof(frame), channel_id, payload, 0u);
    assert(oipc_usb_ieee80211_payload(frame, 24u, channel_id, NULL, NULL) == OIPC_USB_WIRE_BAD_FRAME);

    return 0;
}
