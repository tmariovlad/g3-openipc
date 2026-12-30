/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_VIDEO_H
#define OIPC_VIDEO_H

#include "oipc_rtp.h"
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
 * Strip mode is not wired through this glue: it never calls
 * fpvos_video_submit_strip(), and always opens video_out in whole-picture mode.
 *
 * Not verified in this repository (no NDK or goggles in host tests):
 * Android/NDK packaging build; real libduml_hal / libduml_vcodec ABI (struct
 * layouts and HAL offsets); core.display gui_hide lease and timing paths; 2D
 * engine draw, strip decoders, panel scan-out and lead timing. lane-o-video.sh
 * exercises submit_au -> fake duss_hal_vdec_decstrm stream bytes only.
 */
struct oipc_video *oipc_video_create(enum oipc_rtp_codec codec, int width, int height, int hide_gui,
                                   unsigned reorder_depth);
void oipc_video_destroy(struct oipc_video *v);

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