/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The H.265 streams of a picture's strips, made into one stream for one decoder.
 *
 * Only headers are written anew; the coded picture data is copied as it is. Strip k of picture n becomes a picture of its
 * own, which names as its reference the last one of strip k that the decoder was given, and asks for the other strips' last
 * ones to be kept. Each strip is handed on as it comes, also when it comes after later strips of the same picture.
 */
#ifndef OIPC_JOIN_H
#define OIPC_JOIN_H

#include "oipc_strips.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct oipc_join;

enum oipc_join_result {
    OIPC_JOIN_GIVE = 1,  /* *out is the next access unit for the decoder */
    OIPC_JOIN_WAIT = 0,  /* nothing: the strip has no picture to go on from before its next keyframe */
    OIPC_JOIN_LATE = -1, /* nothing: older than what the decoder has */
    OIPC_JOIN_BAD = -2,  /* nothing: damaged, or coded in a way that cannot be joined; oipc_join_why() says what */
};

/*
 * hold 0: after a lost picture a strip goes on from its last one, with errors until its next keyframe.
 * hold 1: it stands still until then.
 */
struct oipc_join *oipc_join_create(int strips, int hold);
void oipc_join_destroy(struct oipc_join *j);

/*
 * How many pictures a second the camera takes, for the level that the joined stream states (general_level_idc): a strip's own
 * level counts one strip for each of them, but the one decoder gets all. The level is raised to the lowest that allows so many
 * samples, and never lowered. 0: the level stays as it came. Without this call OIPC_JOIN_RATE is assumed. Call it before the
 * first strip.
 */
#define OIPC_JOIN_RATE 120
void oipc_join_rate(struct oipc_join *j, int pictures_per_second);

/* One strip of one picture, a whole Annex-B access unit. *out stays valid until the next call. */
enum oipc_join_result oipc_join_feed(struct oipc_join *j, int strip, uint64_t picture, const uint8_t *au, size_t len,
                                     const uint8_t **out, size_t *out_len);

/* The decoder did not take what the last call gave: as if that strip had never come. */
void oipc_join_not_taken(struct oipc_join *j);

/* Another stream follows: begins again with the next keyframe of strip 0. */
void oipc_join_reset(struct oipc_join *j);

/*
 * The size the strips are coded with, from the last strip given: whole coding blocks, so it can be larger than the picture that
 * the SPS's conformance window leaves (240 rows are coded as 256 if the smallest blocks are 32 high). 0: none was given yet
 */
int oipc_join_coded_size(const struct oipc_join *j, int *width, int *height);

/* Why the last one was OIPC_JOIN_BAD */
const char *oipc_join_why(const struct oipc_join *j);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_JOIN_H */
