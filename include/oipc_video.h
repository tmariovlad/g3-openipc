/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_VIDEO_H
#define OIPC_VIDEO_H

#include "oipc_rtp.h"
#include "oipc_strips.h"
#include "video_out.h"

#ifdef __cplusplus
extern "C" {
#endif

struct oipc_video;

enum oipc_video_state {
    OIPC_VIDEO_RUNNING = 0,
    OIPC_VIDEO_SIZE_CHANGED = 1,
    OIPC_VIDEO_NO_DECODER = 2,
    OIPC_VIDEO_TOO_LARGE = 3, /* oipc_video_size() says how large */
    OIPC_VIDEO_STALLED = 4,   /* the decoder takes no more pictures */
};

/*
 * RTP depacketiser feeding whole-picture Annex-B access units into the
 * hardware video_out path (VC8000D + VIDEO0). hide_gui: acquire
 * core.display gui_hide lease. Reorder depth matches oipc_rtp
 * (0 => default 64).
 *
 * width 0: the decoder is opened by the first picture that says its size, so
 * until then the goggles' own interface stays. The decoder cannot be opened a
 * second time in one process: when the size changes or the decoder stops taking
 * pictures, the state says so and the caller has to end.
 *
 * Pictures that come in strips (docs/strips.md) are joined to one stream (oipc_join.h) for the same single decoder, which is
 * opened with the coded size of a strip: that can be more rows than the strip has (oipc_join_coded_size()). Each goes to fpvos_video_submit_au() with its number (oipc_strips.h) as pts_us, which
 * video_out gives back with the decoded picture; oipc_video_strips() says where it belongs. Until video_out puts them in
 * their place, it shows them one after the other, as small pictures. fpvos_video_submit_strip(), which opens a decoder for
 * each strip, is not used.
 *
 * Not verified in this repository (no NDK or goggles in host tests):
 * Android/NDK packaging build; real libduml_hal / libduml_vcodec ABI (struct
 * layouts and HAL offsets); core.display gui_hide lease and timing paths; 2D
 * engine draw, strip decoders, panel scan-out and lead timing. lane-o-video.sh
 * exercises submit_au -> fake duss_hal_vdec_decstrm stream bytes only.
 */
/* How many strips of pictures came, and what became of them */
struct oipc_video_strip_counts {
    unsigned given;    /* to the decoder */
    unsigned lost;     /* never came whole. Known when a later one of the same place comes, so what is missing at the very end is not in it */
    unsigned late;     /* came behind what the decoder already had of the same strip */
    unsigned waited;   /* could not be used before the strip's next keyframe */
    unsigned unusable; /* damaged, or coded in a way that cannot be joined */
};

struct oipc_video *oipc_video_create(enum oipc_rtp_codec codec, int width, int height, int hide_gui,
                                   unsigned reorder_depth);
void oipc_video_destroy(struct oipc_video *v);

/* After a lost strip: 0 (the default) goes on from the strip's last picture, 1 stands still until its next keyframe. */
void oipc_video_hold(struct oipc_video *v, int hold);

/* See oipc_join_rate(); without it, OIPC_JOIN_RATE. Before the first strip, as oipc_video_hold(). */
void oipc_video_rate(struct oipc_video *v, int pictures_per_second);

/* See oipc_rtp_strips_repaired(), for which this is, and oipc_rtp_strips_due(). */
void oipc_video_fec_k(struct oipc_video *v, unsigned fec_k);
uint64_t oipc_video_strips_due(struct oipc_video *v, uint64_t now_us);

/* 1: the decoder is open for pictures in strips, as `form` says. 0: whole pictures, or no decoder yet */
int oipc_video_strips(const struct oipc_video *v, struct oipc_strips *form);
struct oipc_video_strip_counts oipc_video_strip_counts(const struct oipc_video *v);

/* NULL until the decoder is open. */
struct fpvos_video_out *oipc_video_decoder(struct oipc_video *v);

enum oipc_video_state oipc_video_state(const struct oipc_video *v);
/* The size the decoder was opened with, or the one that is too large for it; 0 while there is none. */
int oipc_video_size(const struct oipc_video *v, int *width, int *height);
/* Pictures the decoder did not take. */
unsigned oipc_video_refused(const struct oipc_video *v);
/* Pictures that came whole out of the packets and were given to it. */
unsigned oipc_video_pictures(const struct oipc_video *v);

int oipc_video_rtp_input(struct oipc_video *v, const uint8_t *pkt, size_t len);
void oipc_video_rtp_reset(struct oipc_video *v);
void oipc_video_rtp_flush(struct oipc_video *v);

#ifdef __cplusplus
}
#endif

#endif