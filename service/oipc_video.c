/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Glue from oipc_rtp access units to video_out (ported from tinkerglass-mod-fpvos).
 */
#define _DEFAULT_SOURCE
#include "oipc_video.h"

#include "fpvos_sps.h"
#include "oipc_h264_sps.h"
#include "video_out.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* A stream whose parameter set cannot be read is taken for the usual size of the air units. */
#define OIPC_VIDEO_DEFAULT_WIDTH 1920
#define OIPC_VIDEO_DEFAULT_HEIGHT 1080
/* About half a second at 60 pictures a second. */
#define OIPC_VIDEO_KEYFRAME_WAIT 30u
#define OIPC_VIDEO_DAMAGED_RUN 4u
/* So many pictures in a row without a free buffer, after 200 ms of waiting each (-2), or refused for another reason. */
#define OIPC_VIDEO_STALLED_FULL 5u
#define OIPC_VIDEO_STALLED_REFUSED 60u

struct oipc_video {
    struct oipc_rtp *rtp;
    fpvos_video_out *vout;
    enum oipc_rtp_codec codec;
    enum oipc_video_state state;
    int hide_gui;
    int width;
    int height;
    unsigned refused;
    unsigned refused_run;
    unsigned pictures;
};

static uint64_t mono_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int open_decoder(struct oipc_video *v, int width, int height)
{
    /* Strip submit path is not connected to oipc_rtp access units yet. */
    v->vout = fpvos_video_open(v->codec == OIPC_RTP_H265 ? FPVOS_CODEC_HEVC : FPVOS_CODEC_H264, width, height,
                               v->hide_gui, 0);
    if (!v->vout) {
        v->state = OIPC_VIDEO_NO_DECODER;
        return -1;
    }
    v->width = width;
    v->height = height;
    /* Over the video, or the menus of the goggles would open unseen and their buttons do nothing. */
    fpvos_video_show_ui(v->vout, 1);
    return 0;
}

static void on_access_unit(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    struct oipc_video *v = ctx;
    int width = 0;
    int height = 0;
    int known;
    int rc;

    if (!v || !data || len == 0u || v->state != OIPC_VIDEO_RUNNING) {
        return;
    }
    known = v->codec == OIPC_RTP_H265 ? fpvos_hevc_size(data, len, &width, &height)
                                      : oipc_h264_size(data, len, &width, &height);
    if (known < 0) {
        v->width = width;
        v->height = height;
        v->state = OIPC_VIDEO_TOO_LARGE;
        return;
    }
    if (!v->vout) {
        if (!known) {
            if (!keyframe) {
                return;
            }
            width = OIPC_VIDEO_DEFAULT_WIDTH;
            height = OIPC_VIDEO_DEFAULT_HEIGHT;
            fprintf(stderr, "oipc_video: no usable picture size in the stream, assuming %dx%d\n", width, height);
        }
        if (open_decoder(v, width, height) != 0) {
            return;
        }
    } else if (known && (width != v->width || height != v->height)) {
        v->state = OIPC_VIDEO_SIZE_CHANGED;
        return;
    }
    v->pictures++;
    rc = fpvos_video_submit_au(v->vout, data, len, mono_us());
    if (rc == 0) {
        v->refused_run = 0;
        return;
    }
    v->refused++;
    v->refused_run++;
    if (v->refused_run >= (rc == -2 ? OIPC_VIDEO_STALLED_FULL : OIPC_VIDEO_STALLED_REFUSED)) {
        v->state = OIPC_VIDEO_STALLED;
        return;
    }
    oipc_rtp_picture_lost(v->rtp);
}

struct oipc_video *oipc_video_create(enum oipc_rtp_codec codec, int width, int height, int hide_gui,
                                     unsigned reorder_depth)
{
    struct oipc_video *v = calloc(1, sizeof *v);
    if (!v) {
        return NULL;
    }
    v->codec = codec;
    v->hide_gui = hide_gui;
    struct oipc_rtp_cfg cfg = {
        .codec = codec,
        .on_access_unit = on_access_unit,
        .on_ctx = v,
        .reorder_depth = reorder_depth,
        .damaged_run_max = OIPC_VIDEO_DAMAGED_RUN,
        .keyframe_wait_max = OIPC_VIDEO_KEYFRAME_WAIT,
    };
    v->rtp = oipc_rtp_create(&cfg);
    if (!v->rtp || (width > 0 && open_decoder(v, width, height) != 0)) {
        oipc_video_destroy(v);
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

enum oipc_video_state oipc_video_state(const struct oipc_video *v) { return v ? v->state : OIPC_VIDEO_NO_DECODER; }

int oipc_video_size(const struct oipc_video *v, int *width, int *height)
{
    if (!v || (!v->vout && v->state != OIPC_VIDEO_TOO_LARGE)) {
        return 0;
    }
    *width = v->width;
    *height = v->height;
    return 1;
}

unsigned oipc_video_refused(const struct oipc_video *v) { return v ? v->refused : 0u; }

unsigned oipc_video_pictures(const struct oipc_video *v) { return v ? v->pictures : 0u; }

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