/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_LIBUSB_H
#define TEST_DEVOURER_STUBS_LIBUSB_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct libusb_context {
    int unused;
} libusb_context;

typedef struct libusb_device {
    int unused;
} libusb_device;

typedef struct libusb_device_handle {
    int unused;
} libusb_device_handle;

struct libusb_device_descriptor {
    uint16_t idVendor;
    uint16_t idProduct;
};

int libusb_init(libusb_context **ctx);
int libusb_wrap_sys_device(libusb_context *ctx, intptr_t sys_dev, libusb_device_handle **dev_handle);
libusb_device *libusb_get_device(libusb_device_handle *dev_handle);
int libusb_get_device_descriptor(libusb_device *dev, struct libusb_device_descriptor *desc);
void libusb_close(libusb_device_handle *dev_handle);
void libusb_exit(libusb_context *ctx);

#ifdef __cplusplus
}
#endif

#endif
