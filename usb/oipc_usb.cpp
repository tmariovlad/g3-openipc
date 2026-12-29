/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Receive OpenIPC (wfb-ng) frames from an RTL8812EU USB adapter and forward them
 * as wrxfwd UDP datagrams on the loopback interface.
 */
#include "oipc_usb_devourer.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s --device PATH --channel-id HEX --wifi-channel N [--width 20|40] [--udp-port N]\n",
            prog);
}

static int parse_u32_hex(const char *s, uint32_t *out)
{
    char *end = nullptr;
    unsigned long v = strtoul(s, &end, 16);
    if (end == s || *end != '\0' || v > 0xfffffffful) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_u16(const char *s, uint16_t *out)
{
    char *end = nullptr;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || *end != '\0' || v > 0xfffful) {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

int main(int argc, char **argv)
{
    const char *device = nullptr;
    uint32_t channel_id = 0;
    uint8_t wifi_channel = 36;
    unsigned width_mhz = 20;
    uint16_t udp_port = 5600;
    int have_channel_id = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            device = argv[++i];
        } else if (strcmp(argv[i], "--channel-id") == 0 && i + 1 < argc) {
            if (parse_u32_hex(argv[++i], &channel_id) != 0) {
                usage(argv[0]);
                return 2;
            }
            have_channel_id = 1;
        } else if (strcmp(argv[i], "--wifi-channel") == 0 && i + 1 < argc) {
            unsigned long ch = strtoul(argv[++i], nullptr, 10);
            if (ch == 0 || ch > 255) {
                usage(argv[0]);
                return 2;
            }
            wifi_channel = (uint8_t)ch;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            unsigned long w = strtoul(argv[++i], nullptr, 10);
            if (w != 20 && w != 40) {
                usage(argv[0]);
                return 2;
            }
            width_mhz = (unsigned)w;
        } else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc) {
            if (parse_u16(argv[++i], &udp_port) != 0) {
                usage(argv[0]);
                return 2;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (device == nullptr || !have_channel_id) {
        usage(argv[0]);
        return 2;
    }

    int rc = oipc_usb_devourer_run(device, channel_id, wifi_channel, width_mhz, udp_port);
    if (rc != 0) {
        fprintf(stderr, "oipc_usb: run failed (%d)\n", rc);
        return 1;
    }
    return 0;
}