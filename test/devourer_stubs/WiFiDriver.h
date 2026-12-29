/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TEST_DEVOURER_STUBS_WIFIDRIVER_H
#define TEST_DEVOURER_STUBS_WIFIDRIVER_H

#include <functional>
#include <memory>

#include "DeviceConfig.h"
#include "RxPacket.h"
#include "SelectedChannel.h"
#include "UsbOpen.h"

class Logger {
  public:
    virtual ~Logger() = default;
};

class IRadio {
  public:
    virtual ~IRadio() = default;
    virtual void Init(std::function<void(const Packet &)> proc, SelectedChannel ch) = 0;
    virtual void StopRxLoop() = 0;
};

class WiFiDriver {
  public:
    explicit WiFiDriver(std::shared_ptr<Logger> logger);

    std::unique_ptr<IRadio> CreateRadio(libusb_device_handle *handle, libusb_context *ctx,
                                        std::shared_ptr<devourer::UsbDeviceLock> usb_lock,
                                        const devourer::DeviceConfig &cfg);

  private:
    std::shared_ptr<Logger> logger_;
};

#endif
