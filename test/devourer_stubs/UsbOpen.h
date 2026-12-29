/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_USBOPEN_H
#define TEST_DEVOURER_STUBS_USBOPEN_H

#include <initializer_list>
#include <memory>

#include "libusb.h"

class Logger;

namespace devourer {

class UsbDeviceLock {
  public:
    virtual ~UsbDeviceLock() = default;
};

int find_wifi_interface(libusb_device_handle *handle);

int claim_interface_then_reset(libusb_device_handle *handle, int iface, std::shared_ptr<Logger> logger,
                               bool force_reset, std::shared_ptr<UsbDeviceLock> &usb_lock,
                               std::initializer_list<int> options, libusb_context *ctx);

} /* namespace devourer */

#endif
