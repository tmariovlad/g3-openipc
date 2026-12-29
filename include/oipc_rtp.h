/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_RTP_H
#define OIPC_RTP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum oipc_rtp_codec {
    OIPC_RTP_H264 = 0,
    OIPC_RTP_H265 = 1,
};

struct oipc_rtp_cfg {
    enum oipc_rtp_codec codec;
    /*
     * Whole Annex-B access unit (0x00 0x00 0x00 0x01 NAL ...). Parameter sets
     * are included before keyframe pictures when they were learned in-band.
     */
    void (*on_access_unit)(void *ctx, const uint8_t *data, size_t len, int keyframe);
    void *on_ctx;
    /* RTP sequence reorder window (1..256). Default 64 when zero. */
    unsigned reorder_depth;
};

struct oipc_rtp;

struct oipc_rtp *oipc_rtp_create(const struct oipc_rtp_cfg *cfg);
void oipc_rtp_destroy(struct oipc_rtp *rtp);

/*
 * Feed one RTP datagram (typical UDP payload). Returns -1 only for malformed
 * RTP datagrams (bad header/layout). Payload depacketisation errors are
 * treated as picture damage and reported via normal 0 return while sync state
 * is updated to wait for the next keyframe.
 */
int oipc_rtp_input(struct oipc_rtp *rtp, const uint8_t *pkt, size_t len);

/* Clears in-flight frames and reorder state; keeps learned parameter sets. */
void oipc_rtp_reset(struct oipc_rtp *rtp);

/* Completes the current timestamp if the marker bit was lost. */
void oipc_rtp_flush(struct oipc_rtp *rtp);

#ifdef __cplusplus
}
#endif

#endif