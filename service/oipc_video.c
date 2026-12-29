/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Glue from oipc_rtp access units to video_out (ported from tinkerglass-mod-fpvos).
 */
#define _DEFAULT_SOURCE
#include "oipc_video.h"

#include "video_out.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

struct oipc_video {
    struct oipc_rtp *rtp;
    fpvos_video_out *vout;
};

static uint64_t mono_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void on_access_unit(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    struct oipc_video *v = ctx;
    (void)keyframe;
    if (!v || !v->vout || !data || len == 0u) {
        return;
    }
    (void)fpvos_video_submit_au(v->vout, data, len, mono_us());
}

struct oipc_video *oipc_video_create(enum oipc_rtp_codec codec, int width, int height, int hide_gui,
                                     unsigned reorder_depth)
{
    struct oipc_video *v = calloc(1, sizeof *v);
    if (!v) {
        return NULL;
    }
    int vcodec = codec == OIPC_RTP_H265 ? FPVOS_CODEC_HEVC : FPVOS_CODEC_H264;
    /* Strip submit path is not connected to oipc_rtp access units yet. */
    v->vout = fpvos_video_open(vcodec, width, height, hide_gui, 0);
    if (!v->vout) {
        free(v);
        return NULL;
    }
    struct oipc_rtp_cfg cfg = {
        .codec = codec,
        .on_access_unit = on_access_unit,
        .on_ctx = v,
        .reorder_depth = reorder_depth,
    };
    v->rtp = oipc_rtp_create(&cfg);
    if (!v->rtp) {
        fpvos_video_close(v->vout);
        free(v);
        return NULL;
    }
    return v;
}

void oipc_video_destroy(struct oipc_video *v)
{
    if (!v) {
        return;
    }
    oipc_rtp_destroy(v->rtp);
    fpvos_video_close(v->vout);
    free(v);
}

struct fpvos_video_out *oipc_video_decoder(struct oipc_video *v) { return v ? v->vout : NULL; }

int oipc_video_rtp_input(struct oipc_video *v, const uint8_t *pkt, size_t len)
{
    if (!v || !v->rtp) {
        return -1;
    }
    return oipc_rtp_input(v->rtp, pkt, len);
}

void oipc_video_rtp_reset(struct oipc_video *v)
{
    if (!v || !v->rtp) {
        return;
    }
    oipc_rtp_reset(v->rtp);
}

void oipc_video_rtp_flush(struct oipc_video *v)
{
    if (!v || !v->rtp) {
        return;
    }
    oipc_rtp_flush(v->rtp);
}