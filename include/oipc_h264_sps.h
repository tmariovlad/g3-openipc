/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The picture size an H.264 stream says it has, from its sequence parameter set (ITU-T H.264, 7.3.2.1.1). */
#ifndef OIPC_H264_SPS_H
#define OIPC_H264_SPS_H

#include "fpvos_sps.h"

/* Signed Exp-Golomb; the callers only skip these. */
static inline int32_t oipc_bits_se(fpvos_bits *b)
{
    const uint32_t v = fpvos_bits_ue(b);

    return (v & 1u) ? (int32_t)(v / 2u + 1u) : -(int32_t)(v / 2u);
}

static inline void oipc_h264_skip_scaling_list(fpvos_bits *b, unsigned size)
{
    int32_t last = 8;
    int32_t next = 8;

    for (unsigned i = 0; i < size; i++) {
        if (next != 0) {
            next = (int32_t)(((uint32_t)last + (uint32_t)oipc_bits_se(b)) & 255u);
        }
        if (next != 0) {
            last = next;
        }
    }
}

/* The size of the pictures in `au` (Annex B), as cropped for display. 1: found. 0: no sequence parameter set that can
 * be read, or a size the decoder path does not take; `w` and `h` are left alone. */
static inline int oipc_h264_size(const uint8_t *au, size_t len, int *w, int *h)
{
    uint8_t rbsp[256];
    size_t at = 0;
    size_t n = 0;
    unsigned zeros = 0;
    fpvos_bits b;
    uint32_t profile;
    uint32_t chroma = 1;
    uint32_t mbs_w;
    uint32_t map_h;
    uint32_t frame_only;
    uint32_t width;
    uint32_t height;

    while (at + 4u < len && !(au[at] == 0 && au[at + 1] == 0 && au[at + 2] == 1 && (au[at + 3] & 31u) == 7u)) {
        at++;
    }
    if (at + 4u >= len) {
        return 0;
    }
    /* without the emulation prevention bytes */
    for (size_t i = at + 4u; i < len && n < sizeof rbsp; i++) {
        if (zeros >= 2u && au[i] == 3u) {
            zeros = 0;
            continue;
        }
        if (zeros >= 2u && au[i] == 1u) {
            break;
        }
        zeros = au[i] ? 0u : zeros + 1u;
        rbsp[n++] = au[i];
    }
    b = (fpvos_bits){rbsp, n, 0};
    profile = fpvos_bits_get(&b, 8);
    (void)fpvos_bits_get(&b, 16); /* constraint flags, level */
    (void)fpvos_bits_ue(&b);      /* seq_parameter_set_id */
    if (profile == 100u || profile == 110u || profile == 122u || profile == 244u || profile == 44u ||
        profile == 83u || profile == 86u || profile == 118u || profile == 128u) {
        chroma = fpvos_bits_ue(&b);
        if (chroma > 3u) {
            return 0;
        }
        if (chroma == 3u) {
            (void)fpvos_bits_get(&b, 1);
        }
        (void)fpvos_bits_ue(&b); /* bit depths */
        (void)fpvos_bits_ue(&b);
        (void)fpvos_bits_get(&b, 1);
        if (fpvos_bits_get(&b, 1)) {
            for (unsigned i = 0; i < (chroma == 3u ? 12u : 8u); i++) {
                if (fpvos_bits_get(&b, 1)) {
                    oipc_h264_skip_scaling_list(&b, i < 6u ? 16u : 64u);
                }
            }
        }
    }
    (void)fpvos_bits_ue(&b); /* log2_max_frame_num */
    switch (fpvos_bits_ue(&b)) {
    case 0:
        (void)fpvos_bits_ue(&b);
        break;
    case 1: {
        uint32_t cycle;

        (void)fpvos_bits_get(&b, 1);
        (void)oipc_bits_se(&b);
        (void)oipc_bits_se(&b);
        cycle = fpvos_bits_ue(&b);
        if (cycle > 255u) {
            return 0;
        }
        while (cycle--) {
            (void)oipc_bits_se(&b);
        }
        break;
    }
    case 2:
        break;
    default:
        return 0;
    }
    (void)fpvos_bits_ue(&b); /* max_num_ref_frames */
    (void)fpvos_bits_get(&b, 1);
    mbs_w = fpvos_bits_ue(&b);
    map_h = fpvos_bits_ue(&b);
    if (mbs_w > 511u || map_h > 511u) {
        return 0;
    }
    frame_only = fpvos_bits_get(&b, 1);
    width = 16u * (mbs_w + 1u);
    height = 16u * (map_h + 1u) * (2u - frame_only);
    if (!frame_only) {
        (void)fpvos_bits_get(&b, 1);
    }
    (void)fpvos_bits_get(&b, 1);
    if (fpvos_bits_get(&b, 1)) { /* cropping, in chroma samples */
        const uint32_t l = fpvos_bits_ue(&b);
        const uint32_t r = fpvos_bits_ue(&b);
        const uint32_t t = fpvos_bits_ue(&b);
        const uint32_t bot = fpvos_bits_ue(&b);
        const uint32_t sx = chroma == 1u || chroma == 2u ? 2u : 1u;
        const uint32_t sy = (chroma == 1u ? 2u : 1u) * (2u - frame_only);

        if (l > 4096u || r > 4096u || t > 4096u || bot > 4096u || sx * (l + r) >= width || sy * (t + bot) >= height) {
            return 0;
        }
        width -= sx * (l + r);
        height -= sy * (t + bot);
    }
    if (b.bit > 8u * n || width < 64u || height < 64u) {
        return 0;
    }
    *w = (int)width;
    *h = (int)height;
    return width > 1920u || height > 1088u ? -1 : 1;
}

#endif /* OIPC_H264_SPS_H */
