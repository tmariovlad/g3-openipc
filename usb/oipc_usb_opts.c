/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_opts.h"

#include <stdlib.h>
#include <string.h>

static int parse_u32_hex(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 16);
    if (end == s || *end != '\0' || v > 0xfffffffful) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_u16(const char *s, uint16_t *out)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || *end != '\0' || v > 0xfffful) {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

int oipc_usb_opts_parse(int argc, char **argv, oipc_usb_opts *out, int *usage_requested)
{
    int i;

    if (out == NULL) {
        return 2;
    }
    memset(out, 0, sizeof(*out));
    out->wifi_channel = 36;
    out->width_mhz = 20;
    out->udp_port = 5600;
    if (usage_requested != NULL) {
        *usage_requested = 0;
    }

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            out->device = argv[++i];
        } else if (strcmp(argv[i], "--channel-id") == 0 && i + 1 < argc) {
            if (parse_u32_hex(argv[++i], &out->channel_id) != 0) {
                return 2;
            }
            out->have_channel_id = 1;
        } else if (strcmp(argv[i], "--wifi-channel") == 0 && i + 1 < argc) {
            unsigned long ch = strtoul(argv[++i], NULL, 10);
            if (ch == 0 || ch > 255) {
                return 2;
            }
            out->wifi_channel = (uint8_t)ch;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            unsigned long w = strtoul(argv[++i], NULL, 10);
            if (w != 20 && w != 40) {
                return 2;
            }
            out->width_mhz = (unsigned)w;
        } else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &out->udp_port) != 0) {
                return 2;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            if (usage_requested != NULL) {
                *usage_requested = 1;
            }
            return 0;
        } else {
            return 2;
        }
    }

    if (out->device == NULL || !out->have_channel_id) {
        return 2;
    }
    return 0;
}