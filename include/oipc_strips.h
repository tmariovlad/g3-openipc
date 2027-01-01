/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Pictures that travel in strips: what everything behind the radio has to agree on.
 *
 * The camera's picture is cut into 1 to OIPC_STRIPS_MAX strips, from top to bottom; 1 is a whole picture. All strips have
 * the same coded width and height, because one decoder gets them all as pictures of one stream. Neighbours share some rows,
 * so that the filters at a strip's edge do not show, or none; how many can differ from seam to seam. The seam is in the
 * middle of the shared rows.
 *
 * Strip k of picture n has the number count * n + k. It goes through the decoder as the picture's pts, so whoever gets a
 * decoded picture knows where it belongs, and a strip that is missing or comes late shifts nothing. Pictures count from
 * 1 on: a number is never 0, which video_out takes for "no picture".
 */
#ifndef OIPC_STRIPS_H
#define OIPC_STRIPS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OIPC_STRIPS_MAX 4
#define OIPC_STRIPS_ROWS 1088 /* of a picture, at most: as of one that comes whole */

struct oipc_strips {
    int count;                /* 1: whole pictures */
    int width;                /* of each coded strip */
    int height;               /* as shown: a coded picture can have more rows below, which its SPS cuts off */
    int rows;                 /* of the camera's picture */
    int top[OIPC_STRIPS_MAX]; /* the camera's row in each strip's first row; rising, even, top[0] is 0 */
};

static inline uint64_t oipc_strips_number(int count, uint64_t picture, int strip)
{
    return (uint64_t)count * picture + (uint64_t)strip;
}

static inline uint64_t oipc_strips_picture(int count, uint64_t number) { return number / (uint64_t)count; }

static inline int oipc_strips_strip(int count, uint64_t number) { return (int)(number % (uint64_t)count); }

/*
 * The camera's row at which strip k begins to be shown; k == count gives the end of the picture. Strip k shows the rows
 * from seam(k) to seam(k + 1) - 1, which are its own rows seam(k) - top[k] and on. Always even, as the chroma of NV12
 * has one row for two of luma.
 */
static inline int oipc_strips_seam(const struct oipc_strips *s, int k)
{
    if (k <= 0) {
        return 0;
    }
    if (k >= s->count) {
        return s->rows;
    }
    return (s->top[k - 1] + s->height + s->top[k]) / 4 * 2;
}

/* Do the strips make the whole picture, without a hole between two of them, and one that is not too high? */
static inline int oipc_strips_valid(const struct oipc_strips *s)
{
    if (s->count < 1 || s->count > OIPC_STRIPS_MAX || s->width <= 0 || s->height <= 0 || s->top[0] != 0 ||
        s->rows > OIPC_STRIPS_ROWS || s->rows % 2 != 0 || s->top[s->count - 1] + s->height != s->rows) {
        return 0;
    }
    for (int k = 1; k < s->count; k++) {
        if (s->top[k] % 2 != 0 || s->top[k] <= s->top[k - 1] || s->top[k] > s->top[k - 1] + s->height) {
            return 0;
        }
    }
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* OIPC_STRIPS_H */
