/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_RTP_H
#define OIPC_RTP_H

#include "oipc_strips.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum oipc_rtp_codec {
    OIPC_RTP_H264 = 0,
    OIPC_RTP_H265 = 1,
};

/* A strip of a picture, with all its packets there. */
struct oipc_rtp_strip {
    uint64_t picture;        /* rises from 1 on, also over a new beginning of the stream */
    int strip;
    int begins;              /* the sender began anew: what came before has nothing to do with it */
    struct oipc_strips form; /* without width and height, which are in the stream itself */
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
    /*
     * Damaged pictures are never passed on. 0: after one, nothing is until the
     * next keyframe. N: the pictures after it are, and only N damaged ones in a
     * row wait for a keyframe. Without periodic keyframes (intra refresh) 0 would
     * stop the video for good at the first loss.
     */
    unsigned damaged_run_max;
    /*
     * Go on without a keyframe after this many whole pictures were held back
     * waiting for one, with the parameter sets in front. 0: wait for ever.
     */
    unsigned keyframe_wait_max;
    /*
     * For packets with the header extension of docs/strips.md that says 2 to 4 strips, H.265 only. NULL: they are dropped.
     *
     * A strip comes out once its last missing packet is there, however late and whatever came out in between, unless a newer
     * picture's same strip has come out before (but see oipc_rtp_strips_repaired()). The settings above are not for strips: a strip
     * with a hole never comes out, those after it do, and the picture number tells what is missing. All other packets go the usual way.
     */
    void (*on_strip)(void *ctx, const struct oipc_rtp_strip *strip, const uint8_t *data, size_t len);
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

/*
 * For strips whose packets come as they were received, with repaired ones behind their neighbours. A strip is decoded from the one
 * before it in the same place, which a repair would bring too late if the newer one went out first. So the newer one waits while that
 * can happen: a block of the repair code has at most `fec_k` packets, and all its repair comes before the next block, so a packet that
 * is missing `fec_k` behind the newest is lost for good. Other places do not wait. At most OIPC_RTP_STRIP_FEC_K; 0, the default: no wait.
 */
#define OIPC_RTP_STRIP_FEC_K 64u
void oipc_rtp_strips_repaired(struct oipc_rtp *rtp, unsigned fec_k);

/*
 * The bound in time for that wait, if no packets come. To be called when all packets that are there were given to oipc_rtp_input(), and
 * again at the time that it returns (0: nothing waits), with any clock that does not go back. Gives out what has waited for
 * OIPC_RTP_STRIP_WAIT_US: more than a block of 8 packets takes at 60 pictures a second of 4 packets each. For larger blocks it is longer
 * in proportion.
 */
#define OIPC_RTP_STRIP_WAIT_US 50000u
uint64_t oipc_rtp_strips_due(struct oipc_rtp *rtp, uint64_t now_us);

/* The picture passed on last could not be decoded: counts as a damaged one. May be called from on_access_unit. */
void oipc_rtp_picture_lost(struct oipc_rtp *rtp);

/* Clears in-flight frames and reorder state; keeps learned parameter sets. Strips that wait come out first. */
void oipc_rtp_reset(struct oipc_rtp *rtp);

/* Completes the current timestamp if the marker bit was lost, and gives out the strips that wait. */
void oipc_rtp_flush(struct oipc_rtp *rtp);

#ifdef __cplusplus
}
#endif

#endif