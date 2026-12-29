/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_VIDEO_H
#define OIPC_VIDEO_H

#include "oipc_rtp.h"
#include "video_out.h"

#ifdef __cplusplus
extern "C" {
#endif

struct oipc_video;

/*
 * RTP depacketiser feeding whole-picture Annex-B access units into the
 * hardware video_out path (VC8000D + VIDEO0). hide_gui: acquire
 * core.display gui_hide lease. Reorder depth matches oipc_rtp
 * (0 => default 64).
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

struct fpvos_video_out *oipc_video_decoder(struct oipc_video *v);

int oipc_video_rtp_input(struct oipc_video *v, const uint8_t *pkt, size_t len);
void oipc_video_rtp_reset(struct oipc_video *v);
void oipc_video_rtp_flush(struct oipc_video *v);

#ifdef __cplusplus
}
#endif

#endif