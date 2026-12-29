/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Receive OpenIPC (wfb-ng) frames from an RTL8812EU USB adapter and forward them
 * as wrxfwd UDP datagrams on the loopback interface.
 */
#include "oipc_usb_devourer.h"
#include "oipc_usb_opts.h"

#include <cstdio>

static void usage(const char *prog)
{
    fprintf(stderr,
            "usage: %s --device PATH --channel-id HEX --wifi-channel N [--width 20|40] [--udp-port N]\n",
            prog);
}

int main(int argc, char **argv)
{
    oipc_usb_opts opts{};
    int usage_req = 0;
    const int prc = oipc_usb_opts_parse(argc, argv, &opts, &usage_req);
    if (usage_req) {
        usage(argv[0]);
        return 0;
    }
    if (prc != 0) {
        usage(argv[0]);
        return 2;
    }

    const int rc = oipc_usb_devourer_run(opts.device, opts.channel_id, opts.wifi_channel, opts.width_mhz, opts.udp_port);
    if (rc != 0) {
        fprintf(stderr, "oipc_usb: run failed (%d)\n", rc);
        return 1;
    }
    return 0;
}