/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OIPC_USB_DEVOURER_H
#define OIPC_USB_DEVOURER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return 0 on success; negative errno on failure. */
int oipc_usb_devourer_run(const char *usb_device_path, uint32_t channel_id, uint8_t wifi_channel,
                          unsigned width_mhz, uint16_t udp_port);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_USB_DEVOURER_H */