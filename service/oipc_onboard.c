/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include "falcon_rx_transport.h"
#include "oipc_onboard_fwd.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    oipc_onboard_fwd *fwd;
    uint32_t channel_id;
    uint8_t wifi_channel;
    unsigned width_mhz;
    uint64_t forwarded;
    uint64_t filtered;
} onboard_run_t;

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_frame(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    onboard_run_t *run = (onboard_run_t *)user;
    int rc;

    if (run == NULL || run->fwd == NULL) {
        return;
    }
    rc = oipc_onboard_fwd_mpdu(run->fwd, run->channel_id, run->wifi_channel, run->width_mhz, psdu, len,
                               meta);
    if (rc > 0) {
        run->forwarded++;
    } else if (rc == 0) {
        run->filtered++;
    }
}

static int parse_u32_hex(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v;

    if (s == NULL || out == NULL) {
        return -1;
    }
    v = strtoul(s, &end, 16);
    if (end == s || *end != '\0' || v > 0xfffffffful) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static void usage(const char *prog)
{
    const char *name = (prog != NULL && prog[0] != '\0') ? prog : "oipc_onboard";
    fprintf(stderr,
            "usage: %s --channel-id HEX --wifi-channel N --width 10|20|40 --udp-port PORT\n"
            "       [--iq-file PATH]\n",
            name);
}

int main(int argc, char **argv)
{
    const char *ch_hex = NULL;
    const char *wifi_str = NULL;
    const char *width_str = NULL;
    const char *port_str = NULL;
    const char *iq_file = NULL;
    uint32_t channel_id = 0;
    int wifi_channel = 0;
    int width_mhz = 10;
    int udp_port = 0;
    falcon_rx_transport_t transport;
    onboard_run_t run;
    uint8_t buf[FALCON_RX_MAX_PACKET];
    int i;

    alarm(600);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--channel-id") == 0 && i + 1 < argc) {
            ch_hex = argv[++i];
        } else if (strcmp(argv[i], "--wifi-channel") == 0 && i + 1 < argc) {
            wifi_str = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width_str = argv[++i];
        } else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc) {
            port_str = argv[++i];
        } else if (strcmp(argv[i], "--iq-file") == 0 && i + 1 < argc) {
            iq_file = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (ch_hex == NULL || wifi_str == NULL || width_str == NULL || port_str == NULL) {
        usage(argv[0]);
        return 2;
    }
    if (parse_u32_hex(ch_hex, &channel_id) != 0) {
        fprintf(stderr, "oipc_onboard: bad --channel-id\n");
        return 2;
    }
    wifi_channel = atoi(wifi_str);
    width_mhz = atoi(width_str);
    udp_port = atoi(port_str);
    if (wifi_channel <= 0 || (width_mhz != 10 && width_mhz != 20 && width_mhz != 40) || udp_port <= 0 ||
        udp_port > 65535) {
        fprintf(stderr, "oipc_onboard: invalid channel, width or port\n");
        return 2;
    }
    if (iq_file == NULL) {
        iq_file = getenv("OIPC_ONBOARD_IQ_FILE");
    }
    if (iq_file == NULL || iq_file[0] == '\0') {
        iq_file = getenv("FALCON_SPARROW2_IQ_FILE");
    }

    memset(&transport, 0, sizeof(transport));
    transport.ops = &falcon_transport_sparrow2_sdr;
    memset(&run, 0, sizeof(run));
    run.channel_id = channel_id;
    run.wifi_channel = (uint8_t)wifi_channel;
    run.width_mhz = (unsigned)width_mhz;

    run.fwd = oipc_onboard_fwd_open(channel_id, (uint16_t)udp_port);
    if (run.fwd == NULL) {
        fprintf(stderr, "oipc_onboard: forwarder open failed\n");
        return 1;
    }

    falcon_rx_transport_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.source = iq_file;
    opts.channel = wifi_channel;
    opts.bw_mhz = (width_mhz == 20) ? 20 : 10;
    opts.onboard_frame_cb = on_frame;
    opts.onboard_frame_user = &run;

    if (falcon_transport_sparrow2_sdr.open(&transport, &opts) != 0) {
        fprintf(stderr, "oipc_onboard: transport open failed: %s\n", transport.status);
        oipc_onboard_fwd_close(run.fwd);
        return 1;
    }

    while (!g_stop) {
        size_t len = 0;
        uint32_t ts_ms = 0;
        int rc = falcon_transport_sparrow2_sdr.read(&transport, buf, sizeof(buf), &len, &ts_ms, 200);

        if (rc > 0) {
            continue;
        }
        if (rc == 0) {
            continue;
        }
        if (errno == 0) {
            break;
        }
        fprintf(stderr, "oipc_onboard: read error: %s\n", strerror(errno));
        break;
    }

    {
        char stats[512];
        if (falcon_transport_sparrow2_sdr.format_stats != NULL &&
            falcon_transport_sparrow2_sdr.format_stats(&transport, stats, sizeof(stats)) > 0) {
            fprintf(stderr, "oipc_onboard: transport %s\n", stats);
        }
        fprintf(stderr, "oipc_onboard: forwarded=%llu filtered=%llu\n",
                (unsigned long long)run.forwarded, (unsigned long long)run.filtered);
    }

    falcon_transport_sparrow2_sdr.close(&transport);
    oipc_onboard_fwd_close(run.fwd);
    return 0;
}