/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Which RTP stream on the port is the video, and in which codec: told by its parameter sets.
 *
 * An air unit can send sound or parity to the same port, as RTP streams of their own (another SSRC and payload type). Their
 * sequence numbers have nothing to do with the video's, so mixing them looks like packet loss.
 */
#ifndef OIPC_STREAM_H
#define OIPC_STREAM_H

#include <stddef.h>
#include <stdint.h>

#include "oipc_rtp.h"

#define OIPC_STREAM_UNKNOWN (-1)
/* A stream with another payload type is taken for the video only once the present one has been silent for so long. */
#define OIPC_STREAM_SILENT_US 500000u

struct oipc_stream {
    int codec;        /* enum oipc_rtp_codec, or OIPC_STREAM_UNKNOWN until parameter sets came */
    uint32_t ssrc;
    uint8_t type;     /* RTP payload type */
    uint64_t last_us; /* of the video's last packet */
};

enum oipc_stream_verdict {
    OIPC_STREAM_UNDECIDED = 0, /* no parameter set has come yet */
    OIPC_STREAM_VIDEO = 1,
    OIPC_STREAM_VIDEO_NEW = 2, /* the same, and the first packet of a stream */
    OIPC_STREAM_OTHER = 3,
};

/* The codec whose parameter set this NAL unit is. An H.265 one of the base layer begins with 0x40 (VPS) or 0x42 (SPS) and
 * 0x01; an H.264 SPS has type 7 and one of few profiles. */
static inline int oipc_stream_nal_codec(const uint8_t *nal, size_t len)
{
    if (len >= 6u && nal[0] == 0x40u && nal[1] == 0x01u && nal[4] == 0xffu && nal[5] == 0xffu) {
        return OIPC_RTP_H265; /* the VPS has 16 reserved ones there */
    }
    if (len >= 8u && nal[0] == 0x42u && nal[1] == 0x01u && (nal[2] & 0x0fu) != 0x0fu) {
        return OIPC_RTP_H265;
    }
    if (len >= 5u && (nal[0] & 0x9fu) == 7u && (nal[2] & 3u) == 0u) {
        switch (nal[1]) {
        case 66: case 77: case 88: case 100: case 110: case 122: case 244:
            return OIPC_RTP_H264;
        default:
            break;
        }
    }
    return OIPC_STREAM_UNKNOWN;
}

/* The same for an RTP payload, which may carry several NAL units (H.264 STAP-A, H.265 AP). */
static inline int oipc_stream_payload_codec(const uint8_t *pay, size_t len)
{
    const int codec = oipc_stream_nal_codec(pay, len);
    size_t at;

    if (codec != OIPC_STREAM_UNKNOWN || len < 4u) {
        return codec;
    }
    if ((pay[0] & 0x9fu) == 24u) {
        at = 1u;
    } else if (pay[0] == 0x60u && pay[1] == 0x01u) {
        at = 2u;
    } else {
        return OIPC_STREAM_UNKNOWN;
    }
    {
        const int want = at == 1u ? OIPC_RTP_H264 : OIPC_RTP_H265;

        while (at + 2u < len) {
            const size_t n = ((size_t)pay[at] << 8) | pay[at + 1u];

            at += 2u;
            if (n == 0u || n > len - at) {
                break;
            }
            if (oipc_stream_nal_codec(pay + at, n) == want) {
                return want;
            }
            at += n;
        }
    }
    return OIPC_STREAM_UNKNOWN;
}

/* Where the payload of an RTP packet begins; 0 if it is none. */
static inline size_t oipc_stream_payload(const uint8_t *pkt, size_t len)
{
    size_t at;

    if (len < 12u || (pkt[0] >> 6) != 2u) {
        return 0u;
    }
    at = 12u + 4u * (size_t)(pkt[0] & 15u);
    if ((pkt[0] & 0x10u) != 0u) {
        if (at + 4u > len) {
            return 0u;
        }
        at += 4u + 4u * (((size_t)pkt[at + 2u] << 8) | pkt[at + 3u]);
    }
    return at < len ? at : 0u;
}

static inline void oipc_stream_init(struct oipc_stream *s)
{
    s->codec = OIPC_STREAM_UNKNOWN;
    s->ssrc = 0u;
    s->type = 0u;
    s->last_us = 0u;
}

static inline enum oipc_stream_verdict oipc_stream_look(struct oipc_stream *s, const uint8_t *pkt, size_t len,
                                                        uint64_t now_us)
{
    const size_t at = oipc_stream_payload(pkt, len);
    uint32_t ssrc;
    uint8_t type;
    int codec;

    if (len < 12u || (pkt[0] >> 6) != 2u) {
        return OIPC_STREAM_OTHER;
    }
    ssrc = ((uint32_t)pkt[8] << 24) | ((uint32_t)pkt[9] << 16) | ((uint32_t)pkt[10] << 8) | pkt[11];
    type = pkt[1] & 0x7fu;
    if (at == 0u) { /* nothing in it, but its sequence number is one of its stream */
        return s->codec != OIPC_STREAM_UNKNOWN && ssrc == s->ssrc && type == s->type ? OIPC_STREAM_VIDEO : OIPC_STREAM_OTHER;
    }
    codec = oipc_stream_payload_codec(pkt + at, len - at);
    if (s->codec != OIPC_STREAM_UNKNOWN && ssrc == s->ssrc && type == s->type &&
        (codec == OIPC_STREAM_UNKNOWN || codec == s->codec)) {
        s->last_us = now_us;
        return OIPC_STREAM_VIDEO;
    }
    if (codec == OIPC_STREAM_UNKNOWN) {
        return s->codec == OIPC_STREAM_UNKNOWN ? OIPC_STREAM_UNDECIDED : OIPC_STREAM_OTHER;
    }
    if (s->codec != OIPC_STREAM_UNKNOWN && type != s->type && now_us - s->last_us < OIPC_STREAM_SILENT_US) {
        return OIPC_STREAM_OTHER;
    }
    s->codec = codec;
    s->ssrc = ssrc;
    s->type = type;
    s->last_us = now_us;
    return OIPC_STREAM_VIDEO_NEW;
}

#endif /* OIPC_STREAM_H */
