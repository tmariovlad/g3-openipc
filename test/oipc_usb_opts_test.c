/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "oipc_usb_opts.h"

int main(void)
{
    char d0[] = "oipc_usb";
    char d1[] = "--device";
    char d2[] = "/dev/bus/usb/001/002";
    char d3[] = "--channel-id";
    char d4[] = "abcd1234";
    char d5[] = "--wifi-channel";
    char d6[] = "44";
    char d7[] = "--width";
    char d8[] = "40";
    char *argv_ok[] = {d0, d1, d2, d3, d4, d5, d6, d7, d8};
    oipc_usb_opts opts;
    int usage_req = 0;

    assert(oipc_usb_opts_parse(9, argv_ok, &opts, &usage_req) == 0);
    assert(usage_req == 0);
    assert(strcmp(opts.device, d2) == 0);
    assert(opts.channel_id == 0xabcd1234u);
    assert(opts.wifi_channel == 44);
    assert(opts.width_mhz == 40);
    assert(opts.have_channel_id == 1);

    char *argv_bad[] = {d0, d1, d2};
    assert(oipc_usb_opts_parse(3, argv_bad, &opts, &usage_req) == 2);

    return 0;
}