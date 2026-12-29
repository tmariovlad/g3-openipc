/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "oipc_usb_pkt.h"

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
    const uint32_t channel_id = 0x12345678u;
    const char payload[] = {0xaa, 0xbb};
    uint8_t ieee[64];
    uint8_t pkt[64];
    oipc_usb_rx_phy phy = {
        .data_rate = 0x11u,
        .bw = 1,
        .rssi_pwdb = {80, 0, 0, 0},
        .snr_half_db = {10, 0, 0, 0},
    };

    const uint16_t port_n = bind_udp_loopback(46001u);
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
    assert(oipc_usb_pkt_forward(fwd, &phy, 36, 40, ieee, 24 + sizeof(payload), 0, 0, 0) == 1);
    assert(recv(rx, pkt, sizeof(pkt), 0) == (ssize_t)(17 + sizeof(payload)));
    assert(memcmp(pkt + 17, payload, sizeof(payload)) == 0);
    assert(oipc_usb_pkt_forward(fwd, &phy, 36, 40, ieee, 24 + sizeof(payload), 0, 1, 0) == 0);
    assert(oipc_usb_pkt_forward(fwd, &phy, 36, 40, ieee, 24 + sizeof(payload), 0, 0, 1) == 0);
    assert(recv(rx, pkt, sizeof(pkt), MSG_DONTWAIT) < 0);

    oipc_usb_fwd_close(fwd);
    close(rx);
    return 0;
}