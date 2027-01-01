/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * service/oipc_video.c with its packets from stdin and, in place of video_out, a decoder that writes down what it is given.
 * test/oipc_strips_test.py drives it.
 *
 *   oipc_strips_rig HOLD [PICTURES_PER_SECOND] < records > records
 *
 * In: 'P' length (2) packet; 'X': the decoder refuses the next picture; 'R': oipc_video_rtp_reset().
 * Out: 'O' width (4) height (4): opened; 'A' pts (8) length (4) access unit: given to the decoder; 'N' pts (8): refused; at the end 'E'
 * state, given, lost, late, waited, unusable, then the strips: count (0: none), width, height, rows, four tops, four seams (4 each).
 * Numbers have the high byte first.
 */
#include "oipc_video.h"
#include "video_out.h"

#include <stdio.h>
#include <stdlib.h>

static int refuse_next;
static int the_decoder;

static void put(uint64_t v, int bytes)
{
    while (bytes-- > 0) {
        putchar((int)(v >> (8 * bytes) & 0xffu));
    }
}

fpvos_video_out *fpvos_video_open(int codec, int width, int height, int hide_gui, int strips)
{
    if (codec != FPVOS_CODEC_HEVC || hide_gui != 0 || strips != 0) {
        abort();
    }
    putchar('O');
    put((uint64_t)width, 4);
    put((uint64_t)height, 4);
    return (fpvos_video_out *)&the_decoder;
}

/* The same for strips: with the size that the decoder writes */
fpvos_video_out *fpvos_video_open_strips(int codec, const struct oipc_strips *strips, int coded_width, int coded_height, int hide_gui)
{
    if (!oipc_strips_valid(strips) || strips->width > coded_width || strips->height > coded_height) {
        abort();
    }
    return fpvos_video_open(codec, coded_width, coded_height, hide_gui, 0);
}

void fpvos_video_show_ui(fpvos_video_out *v, int show)
{
    (void)v;
    (void)show;
}

int fpvos_video_submit_au(fpvos_video_out *v, const uint8_t *au, size_t len, uint64_t pts_us)
{
    (void)v;
    putchar(refuse_next ? 'N' : 'A');
    put(pts_us, 8);
    if (refuse_next) {
        refuse_next = 0;
        return -1;
    }
    put(len, 4);
    fwrite(au, 1, len, stdout);
    return 0;
}

void fpvos_video_close(fpvos_video_out *v) { (void)v; }

int main(int argc, char **argv)
{
    static const uint8_t none[1];
    struct oipc_video *v = oipc_video_create(OIPC_RTP_H265, 0, 0, 0, 0);
    struct oipc_strips form = {0, 0, 0, 0, {0, 0, 0, 0}};
    struct oipc_video_strip_counts n;
    int op;

    if (argc < 2 || v == NULL) {
        return 2;
    }
    oipc_video_hold(v, atoi(argv[1]));
    if (argc > 2) {
        oipc_video_rate(v, atoi(argv[2]));
    }
    while ((op = getchar()) != EOF) {
        if (op == 'X') {
            refuse_next = 1;
        } else if (op == 'R') {
            oipc_video_rtp_reset(v);
        } else {
            const int high = getchar();
            const size_t len = (size_t)(high << 8 | getchar());
            uint8_t *pkt = malloc(len); /* of this length, so that a step past its end is seen */

            if (fread(pkt, 1, len, stdin) != len) {
                return 2;
            }
            (void)oipc_video_rtp_input(v, pkt != NULL ? pkt : none, len);
            free(pkt);
        }
    }
    n = oipc_video_strip_counts(v);
    putchar('E');
    put((uint64_t)oipc_video_state(v), 4);
    put(n.given, 4);
    put(n.lost, 4);
    put(n.late, 4);
    put(n.waited, 4);
    put(n.unusable, 4);
    if (oipc_video_strips(v, &form) == 0) {
        form.count = 0;
    }
    put((uint64_t)form.count, 4);
    put((uint64_t)form.width, 4);
    put((uint64_t)form.height, 4);
    put((uint64_t)form.rows, 4);
    for (int k = 0; k < 4; k++) {
        put((uint64_t)form.top[k], 4);
    }
    for (int k = 1; k <= 4; k++) {
        put((uint64_t)oipc_strips_seam(&form, k), 4);
    }
    oipc_video_destroy(v);
    return 0;
}
