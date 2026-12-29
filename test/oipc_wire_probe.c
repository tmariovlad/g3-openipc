/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Minimal CLI for lane Python: hex bytes in, parser results on stdout.
 * Usage: oipc_wire_probe <cmd> [args...]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oipc_wire.h"

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static int parse_hex(const char *hex, uint8_t *out, size_t out_cap, size_t *out_len)
{
    size_t n = 0;
    int hi = -1;

    if (hex == NULL) {
        return -1;
    }
    for (const char *p = hex; *p != '\0'; p++) {
        if (*p == ':' || *p == ' ') {
            continue;
        }
        int nib = hex_nibble(*p);
        if (nib < 0) {
            return -1;
        }
        if (hi < 0) {
            hi = nib;
        } else {
            if (n >= out_cap) {
                return -1;
            }
            out[n++] = (uint8_t)((hi << 4) | nib);
            hi = -1;
        }
    }
    if (hi >= 0) {
        return -1;
    }
    *out_len = n;
    return 0;
}

static const char *status_name(oipc_wire_status st)
{
    switch (st) {
    case OIPC_WIRE_OK:
        return "OK";
    case OIPC_WIRE_TRUNCATED:
        return "TRUNCATED";
    case OIPC_WIRE_BAD_FRAME:
        return "BAD_FRAME";
    case OIPC_WIRE_BAD_MAC:
        return "BAD_MAC";
    case OIPC_WIRE_BAD_CHANNEL:
        return "BAD_CHANNEL";
    case OIPC_WIRE_BAD_TYPE:
        return "BAD_TYPE";
    default:
        return "UNKNOWN";
    }
}

static int cmd_channel_id(int argc, char **argv)
{
    if (argc != 3) {
        return 2;
    }
    uint32_t link_id = (uint32_t)strtoul(argv[1], NULL, 0);
    unsigned long port = strtoul(argv[2], NULL, 0);
    if (port > 255u) {
        return 2;
    }
    printf("channel_id=0x%08x\n", oipc_channel_id(link_id, (uint8_t)port));
    return 0;
}

static int cmd_ieee_match(int argc, char **argv)
{
    uint8_t buf[256];
    size_t len = 0;

    if (argc != 3 || parse_hex(argv[2], buf, sizeof(buf), &len) != 0) {
        return 2;
    }
    uint32_t channel_id = (uint32_t)strtoul(argv[1], NULL, 0);
    oipc_wire_status st = oipc_ieee80211_match(buf, len, channel_id);
    printf("status=%s\n", status_name(st));
    return 0;
}

static int cmd_ieee_payload(int argc, char **argv)
{
    uint8_t buf[256];
    size_t len = 0;

    if (argc != 3 || parse_hex(argv[2], buf, sizeof(buf), &len) != 0) {
        return 2;
    }
    uint32_t channel_id = (uint32_t)strtoul(argv[1], NULL, 0);
    const uint8_t *payload = NULL;
    size_t plen = 0;
    oipc_wire_status st = oipc_ieee80211_payload(buf, len, channel_id, &payload, &plen);
    printf("status=%s\n", status_name(st));
    printf("payload_len=%zu\n", plen);
    return 0;
}

static int cmd_wrxfwd(int argc, char **argv)
{
    uint8_t buf[256];
    size_t len = 0;

    if (argc != 2 || parse_hex(argv[1], buf, sizeof(buf), &len) != 0) {
        return 2;
    }
    oipc_wrxfwd fwd;
    oipc_wire_status st = oipc_wrxfwd_decode(buf, len, &fwd);
    printf("status=%s\n", status_name(st));
    if (st != OIPC_WIRE_OK) {
        return 0;
    }
    printf("wlan_idx=%u\n", (unsigned)fwd.wlan_idx);
    printf("freq_mhz=%u\n", (unsigned)fwd.freq_mhz);
    printf("mcs_index=%u\n", (unsigned)fwd.mcs_index);
    printf("bandwidth=%u\n", (unsigned)fwd.bandwidth);
    printf("rssi0=%d\n", (int)fwd.rssi[0]);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        return 2;
    }
    if (strcmp(argv[1], "channel_id") == 0) {
        return cmd_channel_id(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "ieee_match") == 0) {
        return cmd_ieee_match(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "ieee_payload") == 0) {
        return cmd_ieee_payload(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "wrxfwd") == 0) {
        return cmd_wrxfwd(argc - 1, argv + 1);
    }
    return 2;
}