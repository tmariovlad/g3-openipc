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
    oipc_usb_wfb_mpdu_out out;

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    out = oipc_usb_wfb_mpdu(frame, 24u + sizeof(payload), channel_id);
    assert(out.take);
    assert(out.nbytes == sizeof(payload));
    assert(memcmp(out.bytes, payload, sizeof(payload)) == 0);

    frame[0] = 0x88u;
    out = oipc_usb_wfb_mpdu(frame, 24u + sizeof(payload), channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_FRAME);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[4] = 0xfeu;
    out = oipc_usb_wfb_mpdu(frame, 24u + sizeof(payload), channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_FRAME);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[10] = 0x58u;
    out = oipc_usb_wfb_mpdu(frame, 24u + sizeof(payload), channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_VENDOR);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[21] ^= 0x01u;
    out = oipc_usb_wfb_mpdu(frame, 24u + sizeof(payload), channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_SESSION);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    frame[15] ^= 0x01u;
    out = oipc_usb_wfb_mpdu(frame, 24u + sizeof(payload), channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_SESSION);

    make_frame(frame, sizeof(frame), channel_id, payload, sizeof(payload));
    out = oipc_usb_wfb_mpdu(frame, 23u, channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_SHORT);

    make_frame(frame, sizeof(frame), channel_id, payload, 0u);
    out = oipc_usb_wfb_mpdu(frame, 24u, channel_id);
    assert(!out.take);
    assert(out.why == OIPC_USB_WFB_DROP_NOTHING);

    return 0;
}