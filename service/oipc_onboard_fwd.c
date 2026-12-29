/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_onboard_fwd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct oipc_onboard_fwd {
    uint32_t channel_id;
    int sock;
    struct sockaddr_in dest;
};

static uint16_t wifi_channel_freq_mhz(uint8_t channel)
{
    if (channel >= 1 && channel <= 14) {
        if (channel == 14) {
            return 2484;
        }
        return (uint16_t)(2407 + channel * 5);
    }
    return (uint16_t)(5000 + channel * 5);
}

static void wrxfwd_from_meta(const ofdm_pkt_meta_t *meta, uint8_t wifi_channel, unsigned width_mhz,
                             oipc_wrxfwd *out)
{
    int8_t rssi;
    int8_t noise;
    unsigned i;

    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->wlan_idx = 0;
    /* RSSI, noise and mcs_index are placeholders until oipc_rx consumes real PHY stats. */
    rssi = -48;
    if (meta != NULL && meta->snr_db_x10 > 0) {
        rssi = (int8_t)(-30 - (40 - meta->snr_db_x10 / 10));
        if (rssi > -20) {
            rssi = -20;
        }
        if (rssi < -95) {
            rssi = -95;
        }
    }
    noise = (int8_t)((int)rssi - 25);
    for (i = 0; i < OIPC_RX_ANT_MAX; ++i) {
        if (i == 0) {
            out->antenna[i] = (meta != NULL && meta->ant_used <= 3u) ? meta->ant_used : 0u;
            out->rssi[i] = rssi;
            out->noise[i] = noise;
        } else {
            out->antenna[i] = 0xff;
            out->rssi[i] = (int8_t)-128;
            out->noise[i] = 127;
        }
    }
    out->freq_mhz = wifi_channel_freq_mhz(wifi_channel);
    out->mcs_index = (meta != NULL && meta->phy == OFDM_DET_HT10) ? meta->mcs_or_rate : 2u;
    if (width_mhz > 255u) {
        width_mhz = 255u;
    }
    out->bandwidth = (uint8_t)width_mhz;
}

oipc_onboard_fwd *oipc_onboard_fwd_open(uint32_t channel_id, uint16_t udp_port)
{
    oipc_onboard_fwd *fwd = calloc(1, sizeof(*fwd));
    if (fwd == NULL) {
        return NULL;
    }
    fwd->channel_id = channel_id;
    fwd->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (fwd->sock < 0) {
        free(fwd);
        return NULL;
    }
    memset(&fwd->dest, 0, sizeof(fwd->dest));
    fwd->dest.sin_family = AF_INET;
    fwd->dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    fwd->dest.sin_port = htons(udp_port);
    return fwd;
}

void oipc_onboard_fwd_close(oipc_onboard_fwd *fwd)
{
    if (fwd == NULL) {
        return;
    }
    if (fwd->sock >= 0) {
        close(fwd->sock);
    }
    free(fwd);
}

int oipc_onboard_fwd_mpdu(oipc_onboard_fwd *fwd, uint32_t channel_id, uint8_t wifi_channel,
                          unsigned width_mhz, const uint8_t *mpdu, size_t mpdu_len,
                          const ofdm_pkt_meta_t *meta)
{
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    uint8_t hdr[32];
    struct iovec iov[2];
    struct msghdr msg;
    size_t hdr_len;
    oipc_wrxfwd fwd_meta;
    ssize_t sent;
    size_t body_len;

    if (fwd == NULL || mpdu == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (mpdu_len < 4u) {
        return 0;
    }
    body_len = mpdu_len - 4u;
    if (oipc_ieee80211_match(mpdu, body_len, channel_id) != OIPC_WIRE_OK) {
        return 0;
    }
    if (oipc_ieee80211_payload(mpdu, body_len, channel_id, &payload, &payload_len) != OIPC_WIRE_OK) {
        return 0;
    }
    if (payload == NULL || payload_len == 0u) {
        return 0;
    }

    wrxfwd_from_meta(meta, wifi_channel, width_mhz, &fwd_meta);
    hdr_len = oipc_wrxfwd_encode(hdr, sizeof(hdr), &fwd_meta);
    if (hdr_len == 0u) {
        errno = EINVAL;
        return -1;
    }

    iov[0].iov_base = hdr;
    iov[0].iov_len = hdr_len;
    iov[1].iov_base = (void *)payload;
    iov[1].iov_len = payload_len;

    memset(&msg, 0, sizeof(msg));
    msg.msg_name = &fwd->dest;
    msg.msg_namelen = sizeof(fwd->dest);
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;

    sent = sendmsg(fwd->sock, &msg, MSG_DONTWAIT);
    if (sent < 0) {
        return -1;
    }
    if ((size_t)sent != hdr_len + payload_len) {
        errno = EMSGSIZE;
        return -1;
    }
    return 1;
}