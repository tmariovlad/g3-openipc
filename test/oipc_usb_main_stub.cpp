/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdint.h>
#include <string.h>

extern "C" int oipc_usb_devourer_run(const char *usb_device_path, uint32_t channel_id, uint8_t wifi_channel,
                                     unsigned width_mhz, uint16_t udp_port)
{
    if (usb_device_path == nullptr) {
        return -1;
    }
    if (strcmp(usb_device_path, "/dev/null") != 0) {
        return -1;
    }
    if (channel_id != 0x1234abcdu || wifi_channel != 44u || width_mhz != 40u || udp_port != 5602u) {
        return -1;
    }
    return 0;
}
