/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OIPC_USB_RUNNER_H
#define OIPC_USB_RUNNER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*oipc_usb_run_fn)(const char *usb_device_path, uint32_t channel_id, uint8_t wifi_channel,
                               unsigned width_mhz, uint16_t udp_port);

/* Returns process exit code for oipc_usb. */
int oipc_usb_main_entry(int argc, char **argv, oipc_usb_run_fn run_fn);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_RUNNER_H */
