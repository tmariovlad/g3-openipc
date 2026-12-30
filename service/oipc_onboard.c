/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include "falcon_rx_transport.h"
#include "oipc_onboard_fwd.h"
#include "oipc_session.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Whether the decoder takes 20 MHz: HT20 at 30.72 MS/s. 0 refuses --width 20 before the radio is touched. */
#ifndef OIPC_ONBOARD_20MHZ
#define OIPC_ONBOARD_20MHZ 1
#endif

#define STATS_EVERY_S 10

typedef struct {
    oipc_onboard_fwd *fwd;
    uint32_t channel_id;
    uint8_t wifi_channel;
    unsigned width_mhz;
    uint64_t forwarded;
    uint64_t filtered;
    uint64_t send_fail;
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
        __atomic_fetch_add(&run->forwarded, 1u, __ATOMIC_RELAXED);
    } else if (rc == 0) {
        __atomic_fetch_add(&run->filtered, 1u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&run->send_fail, 1u, __ATOMIC_RELAXED);
    }
}

static time_t seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

/* What was received so far, for the log. A frame that is not the air unit's is filtered. */
static void tell(falcon_rx_transport_t *transport, const onboard_run_t *run)
{
    char stats[640];
    if (falcon_transport_sparrow2_sdr.format_stats != NULL &&
        falcon_transport_sparrow2_sdr.format_stats(transport, stats, sizeof(stats)) > 0) {
        fprintf(stderr, "oipc_onboard: transport %s\n", stats);
    }
    fprintf(stderr, "oipc_onboard: forwarded=%llu filtered=%llu send_fail=%llu\n",
            (unsigned long long)__atomic_load_n(&run->forwarded, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&run->filtered, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&run->send_fail, __ATOMIC_RELAXED));
}

static int onboard_wifi_channel_ok(int ch)
{
    uint32_t freq_mhz;

    if (ch <= 0 || ch > 255) {
        return 0;
    }
    freq_mhz = 5000u + (uint32_t)ch * 5u;
    return freq_mhz >= 5470u && freq_mhz <= 5969u;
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
            "usage: %s --channel-id HEX --wifi-channel N --width 10|20 --udp-port PORT\n"
            "       [--antennas 1|4] [--iq-file PATH]\n"
            "  wifi-channel must map to Sparrow2 Band-4 (5470..5969 MHz, e.g. channels 94..193).\n"
            "  antennas: how many receive at 20 MHz, 4 without this. At 10 MHz it is always all four.\n",
            name);
}

int main(int argc, char **argv)
{
    const char *ch_hex = NULL;
    const char *wifi_str = NULL;
    const char *width_str = NULL;
    const char *port_str = NULL;
    const char *iq_file = NULL;
    const char *antennas_str = "4";
    uint32_t channel_id = 0;
    int wifi_channel = 0;
    int width_mhz = 10;
    int udp_port = 0;
    falcon_rx_transport_t transport;
    onboard_run_t run;
    uint8_t buf[FALCON_RX_MAX_PACKET];
    int exit_code = 0;
    int i;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN); /* the radio's guardian may be gone: that is an error to handle */

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--channel-id") == 0 && i + 1 < argc) {
            ch_hex = argv[++i];
        } else if (strcmp(argv[i], "--wifi-channel") == 0 && i + 1 < argc) {
            wifi_str = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width_str = argv[++i];
        } else if (strcmp(argv[i], "--udp-port") == 0 && i + 1 < argc) {
            port_str = argv[++i];
        } else if (strcmp(argv[i], "--antennas") == 0 && i + 1 < argc) {
            antennas_str = argv[++i];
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
    if (udp_port <= 0 || udp_port > 65535) {
        fprintf(stderr, "oipc_onboard: invalid --udp-port\n");
        return 2;
    }
    if (strcmp(width_str, "10") != 0 && strcmp(width_str, "20") != 0) {
        fprintf(stderr, "oipc_onboard: onboard radio is 10 or 20 MHz only (--width %s)\n", width_str);
        return 2;
    }
    if (strcmp(antennas_str, "1") != 0 && strcmp(antennas_str, "4") != 0) {
        fprintf(stderr, "oipc_onboard: --antennas is 1 or 4, not %s\n", antennas_str);
        return 2;
    }
    if (width_mhz == 20 && !OIPC_ONBOARD_20MHZ) {
        fprintf(stderr, "oipc_onboard: this build cannot decode 20 MHz yet\n");
        return 2;
    }
    if (!onboard_wifi_channel_ok(wifi_channel)) {
        fprintf(stderr, "oipc_onboard: wifi-channel %d outside Sparrow2 Band-4 (5470..5969 MHz)\n", wifi_channel);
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
    opts.bw_mhz = width_mhz;
    opts.antennas = atoi(antennas_str);
    opts.onboard_frame_cb = on_frame;
    opts.onboard_frame_user = &run;
    opts.stop = &g_stop;

    if (falcon_transport_sparrow2_sdr.open(&transport, &opts) != 0) {
        fprintf(stderr, "oipc_onboard: transport open failed: %s\n", transport.status);
        oipc_onboard_fwd_close(run.fwd);
        return transport.refused ? OIPC_ONBOARD_EXIT_REFUSED : 1;
    }

    time_t told = seconds();
    while (!g_stop) {
        if (seconds() - told >= STATS_EVERY_S) {
            told = seconds();
            tell(&transport, &run);
        }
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
        fprintf(stderr, "oipc_onboard: read error: %s (%s)\n", transport.status, strerror(errno));
        exit_code = 1;
        break;
    }

    tell(&transport, &run);

    falcon_transport_sparrow2_sdr.close(&transport);
    oipc_onboard_fwd_close(run.fwd);
    return exit_code;
}
