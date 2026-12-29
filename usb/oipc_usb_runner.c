/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "oipc_usb_runner.h"

#include "oipc_usb_opts.h"

#include <stdio.h>

static void usage(const char *prog)
{
    const char *name = prog;
    if (name == NULL || name[0] == '\0') {
        name = "oipc_usb";
    }
    fprintf(stderr,
            "usage: %s --device PATH --channel-id HEX [--wifi-channel N] [--width 20|40] [--udp-port N]\n",
            name);
}

int oipc_usb_main_entry(int argc, char **argv, oipc_usb_run_fn run_fn)
{
    oipc_usb_opts opts;
    int usage_req = 0;
    const char *prog = (argc > 0 && argv != NULL) ? argv[0] : "oipc_usb";
    const int prc = oipc_usb_opts_parse(argc, argv, &opts, &usage_req);
    if (usage_req) {
        usage(prog);
        return 0;
    }
    if (prc != 0) {
        usage(prog);
        return 2;
    }
    if (run_fn == NULL) {
        fprintf(stderr, "oipc_usb: backend unavailable\n");
        return 1;
    }

    if (run_fn(opts.device, opts.channel_id, opts.wifi_channel, opts.width_mhz, opts.udp_port) != 0) {
        fprintf(stderr, "oipc_usb: run failed\n");
        return 1;
    }
    return 0;
}
