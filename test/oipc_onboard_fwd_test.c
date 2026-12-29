/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_onboard_fwd.h"
#include "oipc_wire.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void build_mpdu(uint8_t *out, size_t cap, uint32_t channel_id, const uint8_t *air, size_t air_len,
                       size_t *out_len)
{
    uint8_t hdr[24];
    uint32_t cid_be;
    uint32_t fcs;

    assert(cap >= 24u + air_len + 4u);
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 0x08;
    hdr[1] = 0x01;
    memset(hdr + 4, 0xff, 6);
    hdr[10] = 0x57;
    hdr[11] = 0x42;
    cid_be = htonl(channel_id);
    memcpy(hdr + 12, &cid_be, 4);
    hdr[16] = 0x57;
    hdr[17] = 0x42;
    memcpy(hdr + 18, &cid_be, 4);
    memcpy(out, hdr, sizeof(hdr));
    memcpy(out + sizeof(hdr), air, air_len);
    fcs = 0x12345678u;
    memcpy(out + sizeof(hdr) + air_len, &fcs, 4);
    *out_len = sizeof(hdr) + air_len + 4u;
}

int main(void)
{
    const uint32_t channel_id = 0x12345600u;
    const uint8_t air_ok[] = {0x02, 0x11, 0x22};
    const uint8_t air_foreign[] = {0x01, 0xaa, 0xbb};
    uint8_t mpdu[128];
    size_t mpdu_len;
    oipc_onboard_fwd *fwd;
    struct sockaddr_in bind_addr;
    int sock;
    ofdm_pkt_meta_t meta;
    uint8_t buf[256];
    ssize_t n;

    alarm(120);
    memset(&meta, 0, sizeof(meta));
    meta.phy = OFDM_DET_HT10;
    meta.mcs_or_rate = 2;
    meta.ant_used = 1;
    meta.snr_db_x10 = 150;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(sock >= 0);
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0);
    {
        socklen_t alen = sizeof(bind_addr);
        assert(getsockname(sock, (struct sockaddr *)&bind_addr, &alen) == 0);
    }
    int port = ntohs(bind_addr.sin_port);

    fwd = oipc_onboard_fwd_open(channel_id, (uint16_t)port);
    assert(fwd != NULL);

    build_mpdu(mpdu, sizeof(mpdu), channel_id, air_ok, sizeof(air_ok), &mpdu_len);
    assert(oipc_onboard_fwd_mpdu(fwd, channel_id, 36, 10, mpdu, mpdu_len, &meta) == 1);
    n = recv(sock, buf, sizeof(buf), 0);
    assert(n > 0);
    assert((size_t)n == 17u + sizeof(air_ok));
    assert(memcmp(buf + 17, air_ok, sizeof(air_ok)) == 0);

    build_mpdu(mpdu, sizeof(mpdu), channel_id + 1u, air_foreign, sizeof(air_foreign), &mpdu_len);
    assert(oipc_onboard_fwd_mpdu(fwd, channel_id, 36, 10, mpdu, mpdu_len, &meta) == 0);

    oipc_onboard_fwd_close(fwd);
    close(sock);
    fputs("oipc_onboard_fwd_test ok\n", stdout);
    return 0;
}