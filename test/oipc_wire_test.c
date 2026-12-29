/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oipc_wire.h"

/* wfb-ng wifibroadcast.hpp SRC_MAC_THIRD_BYTE / DST_MAC_THIRD_BYTE */
enum {
    WFB_SRC_CHANNEL_OFF = 12,
    WFB_DST_CHANNEL_OFF = 18,
};

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xffu);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

static void fill_wfb_ieee(uint8_t *h, uint32_t channel_id, uint8_t fc0)
{
    static const uint8_t base[OIPC_IEEE80211_HDR_LEN] = {
        0x08, 0x01, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x57, 0x42,
        0x00, 0x00, 0x00, 0x00, 0x57, 0x42, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    memcpy(h, base, sizeof(base));
    h[0] = fc0;
    write_be32(h + WFB_SRC_CHANNEL_OFF, channel_id);
    write_be32(h + WFB_DST_CHANNEL_OFF, channel_id);
}

static void test_channel_id(void)
{
    assert(oipc_channel_id(0, 0) == 0u);
    assert(oipc_channel_id(1, 2) == 0x102u);
    assert(oipc_channel_id(0xffff, 0xff) == 0xffffffu);
    assert(oipc_channel_id(0x12345u, 0x42u) == 0x1234542u);
    assert(oipc_channel_id(0xffffffu, 0u) == 0xffffff00u);
    assert(oipc_channel_id(0x1000000u, 0u) == 0u);
}

static void test_layout_constants(void)
{
    assert(oipc_wrxfwd_wire_size() == 17u);
    assert(oipc_wsession_hdr_wire_size() == 25u);
    assert(oipc_wsession_data_wire_size() == 47u);
    assert(oipc_wblock_hdr_wire_size() == 9u);
    assert(oipc_wpacket_hdr_wire_size() == 3u);
}

static void test_ieee80211_match(void)
{
    const uint32_t ch = oipc_channel_id(0xAABB, 0xCC);
    uint8_t frame[OIPC_IEEE80211_HDR_LEN + 4];
    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    memcpy(frame + OIPC_IEEE80211_HDR_LEN, "WFB!", 4);

    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_OK);
    uint32_t parsed_ch = 0;
    assert(oipc_ieee80211_read_channel_id(frame, sizeof(frame), &parsed_ch) == OIPC_WIRE_OK);
    assert(parsed_ch == ch);
    assert(oipc_ieee80211_read_channel_id(frame, OIPC_IEEE80211_CHANNEL_ID_OFF + 3u, &parsed_ch) ==
           OIPC_WIRE_TRUNCATED);

    const uint8_t *payload = NULL;
    size_t plen = 0;
    assert(oipc_ieee80211_payload(frame, sizeof(frame), ch, &payload, &plen) == OIPC_WIRE_OK);
    assert(payload == frame + OIPC_IEEE80211_HDR_LEN);
    assert(plen == 4u);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_RTS);
    memcpy(frame + OIPC_IEEE80211_HDR_LEN, "RTS!", 4);
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_OK);
    assert(oipc_ieee80211_payload(frame, sizeof(frame), ch, &payload, &plen) == OIPC_WIRE_OK);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch + 1u) == OIPC_WIRE_BAD_CHANNEL);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    write_be32(frame + WFB_SRC_CHANNEL_OFF, ch + 1u);
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_CHANNEL);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    write_be32(frame + WFB_DST_CHANNEL_OFF, ch + 1u);
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_CHANNEL);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    frame[10] = 0x00;
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_MAC);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    frame[11] = 0x00;
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_MAC);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    frame[1] = 0x02;
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_FRAME);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    frame[0] = 0xaa;
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_FRAME);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    frame[4] = 0x01;
    assert(oipc_ieee80211_match(frame, sizeof(frame), ch) == OIPC_WIRE_BAD_FRAME);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    assert(oipc_ieee80211_match(frame, OIPC_IEEE80211_HDR_LEN - 1u, ch) == OIPC_WIRE_TRUNCATED);
    assert(oipc_ieee80211_payload(frame, 8, ch, NULL, NULL) == OIPC_WIRE_TRUNCATED);

    fill_wfb_ieee(frame, ch, OIPC_IEEE80211_FC0_DATA);
    assert(oipc_ieee80211_match(frame, OIPC_IEEE80211_HDR_LEN, ch) == OIPC_WIRE_OK);
    assert(oipc_ieee80211_payload(frame, OIPC_IEEE80211_HDR_LEN, ch, NULL, NULL) == OIPC_WIRE_BAD_FRAME);
}

static void test_wrxfwd(void)
{
    uint8_t wire[32];
    memset(wire, 0, sizeof(wire));
    wire[0] = 2;
    wire[1] = 1;
    wire[2] = 0xff;
    wire[5] = (uint8_t)(int8_t)-55;
    wire[9] = (uint8_t)(int8_t)40;
    wire[13] = 0x05;
    wire[14] = 0xac;
    wire[15] = 9;
    wire[16] = 40;
    wire[17] = 0xaa;

    oipc_wrxfwd fwd;
    assert(oipc_wrxfwd_decode(wire, 17, &fwd) == OIPC_WIRE_OK);
    assert(fwd.wlan_idx == 2);
    assert(fwd.antenna[0] == 1);
    assert(fwd.antenna[1] == 0xff);
    assert(fwd.rssi[0] == (int8_t)-55);
    assert(fwd.noise[0] == (int8_t)40);
    assert(fwd.freq_mhz == 0x05ac);
    assert(fwd.mcs_index == 9);
    assert(fwd.bandwidth == 40);

    assert(oipc_wrxfwd_decode(wire, 16, &fwd) == OIPC_WIRE_TRUNCATED);

    const uint8_t *payload = NULL;
    size_t plen = 0;
    assert(oipc_fwd_datagram(wire, 20, &fwd, &payload, &plen) == OIPC_WIRE_OK);
    assert(plen == 3u);
    assert(payload[0] == 0xaa);
}

static void test_inner_headers(void)
{
    uint8_t session[128];
    memset(session, 0, sizeof(session));
    session[0] = OIPC_WFB_PACKET_SESSION;
    session[25] = 0x11;
    for (size_t i = 1; i < 25; i++) {
        session[i] = (uint8_t)i;
    }

    oipc_wsession_hdr sh;
    assert(oipc_wsession_hdr_decode(session, 24, &sh) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wsession_hdr_decode(session, 25, &sh) == OIPC_WIRE_OK);
    assert(sh.packet_type == OIPC_WFB_PACKET_SESSION);
    assert(sh.session_nonce[0] == 0x01);
    assert(sh.session_nonce[OIPC_CRYPTO_BOX_NONCEBYTES - 1u] == OIPC_CRYPTO_BOX_NONCEBYTES);

    uint8_t body[64];
    memset(body, 0, sizeof(body));
    body[6] = 0x12;
    body[7] = 0x34;
    body[8] = 0xaa;
    body[9] = 0xbb;
    body[10] = 0xcc;
    body[11] = 0xdd;
    body[12] = OIPC_WFB_FEC_VDM_RS;
    body[13] = 8;
    body[14] = 12;
    for (size_t i = 0; i < OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES; i++) {
        body[15u + i] = (uint8_t)(0xa0u + (uint8_t)i);
    }
    body[47] = 0xfe;

    oipc_wsession_data sd;
    size_t tags = 0;
    assert(oipc_wsession_data_decode(body, 46, &sd, &tags) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wsession_data_decode(body, 48, &sd, &tags) == OIPC_WIRE_OK);
    assert(sd.epoch == 0x1234u);
    assert(sd.channel_id == 0xaabbccddu);
    assert(sd.fec_type == OIPC_WFB_FEC_VDM_RS);
    assert(sd.fec_k == 8 && sd.fec_n == 12);
    for (size_t i = 0; i < OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES; i++) {
        assert(sd.session_key[i] == (uint8_t)(0xa0u + (uint8_t)i));
    }
    assert(tags == 1u);

    uint8_t block[16] = {OIPC_WFB_PACKET_DATA, 0, 0, 0, 0, 0, 0, 0x12, 0x34, 0x56};
    oipc_wblock_hdr bh;
    assert(oipc_wblock_hdr_decode(block, 8, &bh) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wblock_hdr_decode(block, 9, &bh) == OIPC_WIRE_OK);
    assert(bh.packet_type == OIPC_WFB_PACKET_DATA);
    assert(bh.data_nonce == 0x1234u);

    uint8_t pkt[4] = {0, 0x01, 0x02, 0x03};
    oipc_wpacket_hdr ph;
    assert(oipc_wpacket_hdr_decode(pkt, 2, &ph) == OIPC_WIRE_TRUNCATED);
    assert(oipc_wpacket_hdr_decode(pkt, 3, &ph) == OIPC_WIRE_OK);
    assert(ph.flags == 0);
    assert(ph.packet_size == 0x0102u);
}

int main(void)
{
    test_channel_id();
    test_layout_constants();
    test_ieee80211_match();
    test_wrxfwd();
    test_inner_headers();
    puts("oipc_wire_test: ok");
    return 0;
}