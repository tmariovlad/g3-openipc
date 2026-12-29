/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "oipc_usb_fwd.h"
#include "oipc_wire.h"

static uint16_t bind_udp_loopback(uint16_t preferred)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    assert(s >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(preferred);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        a.sin_port = 0;
        assert(bind(s, (struct sockaddr *)&a, sizeof(a)) == 0);
    }
    socklen_t alen = sizeof(a);
    assert(getsockname(s, (struct sockaddr *)&a, &alen) == 0);
    close(s);
    return ntohs(a.sin_port);
}

static void build_wfb_frame(uint8_t *frame, size_t cap, uint32_t channel_id, const char *payload, size_t payload_len)
{
    assert(cap >= 24 + payload_len);
    memset(frame, 0, 24);
    frame[0] = 0x08;
    frame[1] = 0x01;
    memset(frame + 4, 0xff, 6);
    frame[10] = 0x57;
    frame[11] = 0x42;
    frame[12] = (uint8_t)(channel_id >> 24);
    frame[13] = (uint8_t)(channel_id >> 16);
    frame[14] = (uint8_t)(channel_id >> 8);
    frame[15] = (uint8_t)channel_id;
    frame[16] = 0x57;
    frame[17] = 0x42;
    frame[18] = frame[12];
    frame[19] = frame[13];
    frame[20] = frame[14];
    frame[21] = frame[15];
    memcpy(frame + 24, payload, payload_len);
}

int main(void)
{
    const uint32_t link_id = 0x12345u;
    const uint8_t port = 0x78u;
    const uint32_t channel_id = (link_id << 8) | port;
    const char payload[] = {0x01, 0x02, 0x03, 0x04};
    uint8_t ieee[64];
    uint8_t pkt[128];
    oipc_usb_wrxfwd meta = {
        .wlan_idx = 0,
        .antenna = {0, 0xff, 0xff, 0xff},
        .rssi = {-40, -127, -127, -127},
        .noise = {5, 127, 127, 127},
        .freq_mhz = 5180,
        .mcs_index = 5,
        .bandwidth = 40,
    };

    uint16_t port_n = bind_udp_loopback(45678u);
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    assert(rx >= 0);
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = htons(port_n);
    assert(bind(rx, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0);

    oipc_usb_fwd *fwd = oipc_usb_fwd_open(channel_id, port_n);
    assert(fwd != NULL);

    build_wfb_frame(ieee, sizeof(ieee), channel_id, payload, sizeof(payload));
    assert(oipc_usb_fwd_frame(fwd, &meta, ieee, 24 + sizeof(payload), 0) == 1);

    ssize_t n = recv(rx, pkt, sizeof(pkt), 0);
    assert(n == (ssize_t)(17 + sizeof(payload)));

    oipc_wrxfwd hdr;
    assert(oipc_wrxfwd_decode(pkt, 17, &hdr) == OIPC_WIRE_OK);
    assert(hdr.freq_mhz == meta.freq_mhz);
    assert(hdr.bandwidth == meta.bandwidth);
    assert(memcmp(pkt + 17, payload, sizeof(payload)) == 0);

    build_wfb_frame(ieee, sizeof(ieee), channel_id + 1u, payload, sizeof(payload));
    assert(oipc_usb_fwd_frame(fwd, &meta, ieee, 24 + sizeof(payload), 0) == 0);

    build_wfb_frame(ieee, sizeof(ieee), channel_id, payload, sizeof(payload));
    assert(oipc_usb_fwd_frame(fwd, &meta, ieee, 24 + sizeof(payload) + 4u, 1) == 1);
    n = recv(rx, pkt, sizeof(pkt), MSG_DONTWAIT);
    assert(n == (ssize_t)(17 + sizeof(payload)));

    oipc_usb_fwd_close(fwd);
    close(rx);
    return 0;
}