/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OIPC_USB_OPTS_H
#define OIPC_USB_OPTS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *device;
    uint32_t channel_id;
    uint8_t wifi_channel;
    unsigned width_mhz;
    uint16_t udp_port;
    int have_channel_id;
} oipc_usb_opts;

/* 0 = parsed; 2 = usage error; 0 with --help handled by caller via usage_requested. */
int oipc_usb_opts_parse(int argc, char **argv, oipc_usb_opts *out, int *usage_requested);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_OPTS_H */