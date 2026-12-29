/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_fwd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef OIPC_USB_FWD_SNDBUF
#define OIPC_USB_FWD_SNDBUF 0
#endif

struct oipc_usb_fwd {
    uint32_t channel_id;
    int sock;
    struct sockaddr_in dest;
};

oipc_usb_fwd *oipc_usb_fwd_open(uint32_t channel_id, uint16_t udp_port)
{
    oipc_usb_fwd *fwd = calloc(1, sizeof(*fwd));
    if (fwd == NULL) {
        return NULL;
    }
    fwd->channel_id = channel_id;
    fwd->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (fwd->sock < 0) {
        free(fwd);
        return NULL;
    }
#if OIPC_USB_FWD_SNDBUF > 0
    {
        int snd = OIPC_USB_FWD_SNDBUF;
        (void)setsockopt(fwd->sock, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
    }
#endif
    memset(&fwd->dest, 0, sizeof(fwd->dest));
    fwd->dest.sin_family = AF_INET;
    fwd->dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    fwd->dest.sin_port = htons(udp_port);
    return fwd;
}

void oipc_usb_fwd_close(oipc_usb_fwd *fwd)
{
    if (fwd == NULL) {
        return;
    }
    if (fwd->sock >= 0) {
        close(fwd->sock);
    }
    free(fwd);
}

int oipc_usb_fwd_frame(oipc_usb_fwd *fwd, const oipc_usb_wrxfwd *meta, const uint8_t *ieee80211, size_t ieee_len,
                       int fcs_present)
{
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    uint8_t hdr[32];
    struct iovec iov[2];
    struct msghdr msg;
    size_t hdr_len;
    ssize_t sent;

    if (fwd == NULL || meta == NULL || ieee80211 == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (fcs_present) {
        if (ieee_len < 4u) {
            errno = EINVAL;
            return -1;
        }
        ieee_len -= 4u;
    }

    {
        oipc_usb_wfb_mpdu_out mpdu = oipc_usb_wfb_mpdu(ieee80211, ieee_len, fwd->channel_id);

        if (!mpdu.take) {
            return 0;
        }
        payload = mpdu.bytes;
        payload_len = mpdu.nbytes;
    }

    hdr_len = oipc_usb_wrxfwd_encode(hdr, sizeof(hdr), meta);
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