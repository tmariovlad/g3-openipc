/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Glue from oipc_rtp access units to video_out (ported from tinkerglass-mod-fpvos).
 */
#define _DEFAULT_SOURCE
#include "oipc_video.h"

#include "fpvos_sps.h"
#include "oipc_h264_sps.h"
#include "oipc_join.h"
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
/* The stream begins anew after a silence. Picture numbers that go on by no more than a camera can have made meanwhile are those of the
 * same air unit, and say what was missed; after a longer silence it was more likely switched off and on. */
#define OIPC_VIDEO_GAP_US 30000000u
#define OIPC_VIDEO_GAP_PICTURE_US 4000u
#define OIPC_VIDEO_GAP_LEAST 32u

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

    /* pictures in strips */
    struct oipc_join *join; /* NULL: none came */
    int hold;
    int rate;
    int told_unusable;
    struct oipc_strips form;
    uint64_t newest[OIPC_STRIPS_MAX];
    uint64_t before[OIPC_STRIPS_MAX]; /* the newest before the stream began anew, until the first one of that strip after it; 0: none */
    unsigned gap_most;                /* more pictures than this between the two: another stream */
    uint64_t strip_us;                /* when the last strip came */
    struct oipc_video_strip_counts count;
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
    /* Always one decoder: strips come as the pictures of one stream. */
    v->vout = v->join ? fpvos_video_open_strips(FPVOS_CODEC_HEVC, &v->form, width, height, v->hide_gui)
                      : fpvos_video_open(v->codec == OIPC_RTP_H265 ? FPVOS_CODEC_HEVC : FPVOS_CODEC_H264, width, height,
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

/* Not 0: it was not taken */
static int submit(struct oipc_video *v, const uint8_t *data, size_t len, uint64_t pts)
{
    int rc;

    v->pictures++;
    rc = fpvos_video_submit_au(v->vout, data, len, pts);
    if (rc == 0) {
        v->refused_run = 0;
        return 0;
    }
    v->refused++;
    v->refused_run++;
    if (v->refused_run >= (rc == -2 ? OIPC_VIDEO_STALLED_FULL : OIPC_VIDEO_STALLED_REFUSED)) {
        v->state = OIPC_VIDEO_STALLED;
    }
    return rc;
}

static void on_access_unit(void *ctx, const uint8_t *data, size_t len, int keyframe)
{
    struct oipc_video *v = ctx;
    int width = 0;
    int height = 0;
    int known;

    if (!v || !data || len == 0u || v->state != OIPC_VIDEO_RUNNING) {
        return;
    }
    if (v->vout && v->join) {
        v->state = OIPC_VIDEO_SIZE_CHANGED; /* whole pictures after strips */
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
        oipc_join_destroy(v->join); /* strips that came before are not what is shown */
        v->join = NULL;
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
    if (submit(v, data, len, mono_us()) != 0 && v->state == OIPC_VIDEO_RUNNING) {
        oipc_rtp_picture_lost(v->rtp);
    }
}

static void unusable(struct oipc_video *v, const char *why)
{
    v->count.unusable++;
    if (!v->told_unusable) {
        fprintf(stderr, "oipc_video: a strip cannot be used: %s\n", why);
        v->told_unusable = 1;
    }
}

static int same_form(const struct oipc_strips *a, const struct oipc_strips *b)
{
    return a->count == b->count && a->rows == b->rows && memcmp(a->top, b->top, sizeof a->top) == 0;
}

/*
 * The first picture for the decoder says how large a strip is. Returns 0 if they fit together and the decoder is open: for
 * the coded size, as it may write the rows that the conformance window cuts off.
 */
static int open_for_strips(struct oipc_video *v, int known, int width, int height, int coded_width, int coded_height)
{
    v->form.width = width;
    v->form.height = height;
    if (!known || !oipc_strips_valid(&v->form)) {
        char why[160];

        if (v->form.rows > OIPC_STRIPS_ROWS) {
            (void)snprintf(why, sizeof why, "%d strips of %dx%d make up %d rows: %d are the most", v->form.count, width, height, v->form.rows,
                           OIPC_STRIPS_ROWS);
            unusable(v, why);
            return -1;
        }
        (void)snprintf(why, sizeof why, "%d strips of %dx%d from %d,%d,%d,%d do not make up %d rows: all strips need the same size", v->form.count,
                       width, height, v->form.top[0], v->form.top[1], v->form.top[2], v->form.top[3], v->form.rows);
        unusable(v, why);
        return -1;
    }
    return open_decoder(v, coded_width, coded_height);
}

/* Counts what is missing between this strip and the one before it in the same place */
static void count_lost(struct oipc_video *v, const struct oipc_rtp_strip *s)
{
    const uint64_t now = mono_us();
    const int k = s->strip;

    if (s->begins) {
        const uint64_t quiet = now - v->strip_us;

        v->gap_most = quiet < OIPC_VIDEO_GAP_US ? OIPC_VIDEO_GAP_LEAST + (unsigned)(quiet / OIPC_VIDEO_GAP_PICTURE_US) : 0u;
        for (int i = 0; i < OIPC_STRIPS_MAX; i++) {
            v->before[i] = v->newest[i] != 0u ? v->newest[i] : v->before[i];
            v->newest[i] = 0u;
        }
    }
    v->strip_us = now;
    if (v->newest[k] != 0u) {
        v->count.lost += (unsigned)(s->picture - v->newest[k] - 1u);
    } else if (v->before[k] != 0u) {
        /* Over a beginning only the 16 bits that the packets carry go on */
        const unsigned missed = (uint16_t)(s->picture - v->before[k] - 1u);

        v->count.lost += missed <= v->gap_most ? missed : 0u;
    }
    v->before[k] = 0u;
    v->newest[k] = s->picture;
}

static void on_strip(void *ctx, const struct oipc_rtp_strip *s, const uint8_t *data, size_t len)
{
    struct oipc_video *v = ctx;
    const uint8_t *au = NULL;
    size_t au_len = 0;
    int width = 0;
    int height = 0;
    int coded_width = 0;
    int coded_height = 0;
    int known;

    if (v->state != OIPC_VIDEO_RUNNING) {
        return;
    }
    if (v->vout && (!v->join || !same_form(&v->form, &s->form))) {
        v->state = OIPC_VIDEO_SIZE_CHANGED;
        return;
    }
    if (!v->join || v->form.count != s->form.count) {
        oipc_join_destroy(v->join);
        v->join = oipc_join_create(s->form.count, v->hold);
        if (!v->join) {
            return;
        }
        oipc_join_rate(v->join, v->rate);
    }
    if (!v->vout) {
        v->form = s->form;
    }
    if (s->begins) {
        oipc_join_reset(v->join);
    }
    count_lost(v, s);

    switch (oipc_join_feed(v->join, s->strip, s->picture, data, len, &au, &au_len)) {
    case OIPC_JOIN_GIVE:
        break;
    case OIPC_JOIN_WAIT:
        v->count.waited++;
        return;
    case OIPC_JOIN_LATE:
        v->count.late++;
        return;
    default:
        unusable(v, oipc_join_why(v->join));
        return;
    }
    known = fpvos_hevc_size(au, au_len, &width, &height);
    /* The decoder writes the coded size, of which the conformance window may show any part: its limits and its buffers go by that. */
    (void)oipc_join_coded_size(v->join, &coded_width, &coded_height);
    if (known < 0 || coded_width > (int)FPVOS_MOST_WIDTH || coded_height > (int)FPVOS_MOST_HEIGHT) {
        v->width = known < 0 ? width : coded_width;
        v->height = known < 0 ? height : coded_height;
        v->state = OIPC_VIDEO_TOO_LARGE;
        return;
    }
    if (!v->vout) {
        if (open_for_strips(v, known, width, height, coded_width, coded_height) != 0) {
            oipc_join_not_taken(v->join);
            return;
        }
    } else if (coded_width != v->width || coded_height != v->height ||
               (known && (width != v->form.width || height != v->form.height))) {
        v->state = OIPC_VIDEO_SIZE_CHANGED;
        return;
    }
    if (submit(v, au, au_len, oipc_strips_number(s->form.count, s->picture, s->strip)) != 0) {
        oipc_join_not_taken(v->join);
        return;
    }
    v->count.given++;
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
    v->rate = OIPC_JOIN_RATE;
    struct oipc_rtp_cfg cfg = {
        .codec = codec,
        .on_access_unit = on_access_unit,
        .on_ctx = v,
        .reorder_depth = reorder_depth,
        .damaged_run_max = OIPC_VIDEO_DAMAGED_RUN,
        .keyframe_wait_max = OIPC_VIDEO_KEYFRAME_WAIT,
        .on_strip = on_strip,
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
    oipc_join_destroy(v->join);
    fpvos_video_close(v->vout);
    free(v);
}

void oipc_video_hold(struct oipc_video *v, int hold)
{
    if (v) {
        v->hold = hold;
    }
}

void oipc_video_rate(struct oipc_video *v, int pictures_per_second)
{
    if (v) {
        v->rate = pictures_per_second;
    }
}

void oipc_video_fec_k(struct oipc_video *v, unsigned fec_k)
{
    if (v) {
        oipc_rtp_strips_repaired(v->rtp, fec_k);
    }
}

uint64_t oipc_video_strips_due(struct oipc_video *v, uint64_t now_us) { return v ? oipc_rtp_strips_due(v->rtp, now_us) : 0u; }

int oipc_video_strips(const struct oipc_video *v, struct oipc_strips *form)
{
    if (!v || !v->vout || !v->join) {
        return 0;
    }
    *form = v->form;
    return 1;
}

struct oipc_video_strip_counts oipc_video_strip_counts(const struct oipc_video *v)
{
    const struct oipc_video_strip_counts none = {0, 0, 0, 0, 0};

    return v ? v->count : none;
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