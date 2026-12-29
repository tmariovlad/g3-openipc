/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Receive-only devourer backend for RTL8812EU (0bda:a81a). This source expects
 * devourer headers and libraries from commit
 * 8bb97044b9d59fd167ec3f3cd0c84fd76f72b816:
 * https://github.com/OpenIPC/devourer/tree/8bb97044b9d59fd167ec3f3cd0c84fd76f72b816
 * The integration targets the 8822E path only.
 */
#include "oipc_usb_devourer.h"

#include "oipc_usb_fwd.h"
#include "oipc_usb_meta.h"
#include "oipc_usb_pkt.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <thread>
#include <unistd.h>

#include <libusb.h>

#include "DeviceConfig.h"
#include "RxPacket.h"
#include "SelectedChannel.h"
#include "SignalStop.h"
#include "UsbOpen.h"
#include "WiFiDriver.h"

namespace {

constexpr uint16_t kVid = 0x0bda;
constexpr uint16_t kPid = 0xa81a;

struct RunState {
    oipc_usb_fwd *fwd = nullptr;
    uint8_t wifi_channel = 36;
    unsigned width_mhz = 20;
};

static oipc_usb_rx_phy phy_from_attrib(const rx_pkt_attrib &a)
{
    oipc_usb_rx_phy phy{};
    phy.data_rate = a.data_rate;
    phy.bw = a.bw;
    for (unsigned i = 0; i < OIPC_USB_RX_ANT_MAX; ++i) {
        phy.rssi_pwdb[i] = a.rssi[i];
        phy.snr_half_db[i] = a.snr[i];
    }
    return phy;
}

static void on_packet(RunState *st, const Packet &packet)
{
    if (st == nullptr || st->fwd == nullptr || packet.Data.empty()) {
        return;
    }
    const oipc_usb_rx_phy phy = phy_from_attrib(packet.RxAtrib);
    const int fcs = packet.RxAtrib.fcs_present ? 1 : 0;
    (void)oipc_usb_pkt_forward(st->fwd, &phy, st->wifi_channel, st->width_mhz, packet.Data.data(), packet.Data.size(),
                               fcs, packet.RxAtrib.crc_err ? 1 : 0, packet.RxAtrib.icv_err ? 1 : 0);
}

static ChannelWidth_t width_enum(unsigned mhz)
{
    if (mhz >= 80) {
        return CHANNEL_WIDTH_80;
    }
    if (mhz >= 40) {
        return CHANNEL_WIDTH_40;
    }
    return CHANNEL_WIDTH_20;
}

} /* namespace */

extern "C" int oipc_usb_devourer_run(const char *usb_device_path, uint32_t channel_id, uint8_t wifi_channel,
                                     unsigned width_mhz, uint16_t udp_port)
{
    RunState st{};
    std::unique_ptr<IRadio> radio;
    libusb_device_handle *handle = nullptr;
    libusb_context *ctx = nullptr;
    int usb_fd = -1;
    int rc = 0;

    st.wifi_channel = wifi_channel;
    st.width_mhz = width_mhz;
    st.fwd = oipc_usb_fwd_open(channel_id, udp_port);
    if (st.fwd == nullptr) {
        return -errno;
    }

    if (usb_device_path == nullptr || usb_device_path[0] == '\0') {
        oipc_usb_fwd_close(st.fwd);
        return -EINVAL;
    }

    usb_fd = open(usb_device_path, O_RDWR | O_CLOEXEC);
    if (usb_fd < 0) {
        rc = -errno;
        oipc_usb_fwd_close(st.fwd);
        return rc;
    }

    if (libusb_init(&ctx) != 0) {
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -EIO;
    }

    rc = libusb_wrap_sys_device(ctx, static_cast<intptr_t>(usb_fd), &handle);
    if (rc != 0 || handle == nullptr) {
        libusb_exit(ctx);
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -EIO;
    }

    {
        libusb_device *dev = libusb_get_device(handle);
        struct libusb_device_descriptor desc{};
        if (libusb_get_device_descriptor(dev, &desc) != 0) {
            libusb_close(handle);
            libusb_exit(ctx);
            close(usb_fd);
            oipc_usb_fwd_close(st.fwd);
            return -EIO;
        }
        if (desc.idVendor != kVid || desc.idProduct != kPid) {
            libusb_close(handle);
            libusb_exit(ctx);
            close(usb_fd);
            oipc_usb_fwd_close(st.fwd);
            return -ENODEV;
        }
    }

    auto logger = std::make_shared<Logger>();
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    const int iface = devourer::find_wifi_interface(handle);
    rc = devourer::claim_interface_then_reset(handle, iface, logger, true, usb_lock, {}, ctx);
    if (rc != 0) {
        libusb_close(handle);
        libusb_exit(ctx);
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -EBUSY;
    }

    {
        WiFiDriver driver(logger);
        const devourer::DeviceConfig cfg{};
        radio = driver.CreateRadio(handle, ctx, usb_lock, cfg);
    }
    if (!radio) {
        libusb_close(handle);
        libusb_exit(ctx);
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -ENODEV;
    }

    SelectedChannel ch{};
    ch.Channel = wifi_channel;
    ch.ChannelOffset = oipc_usb_wifi_channel_offset(wifi_channel, width_mhz);
    ch.ChannelWidth = width_enum(width_mhz);

    install_devourer_signal_handlers();
    std::atomic<bool> rx_failed{false};
    std::thread rx_thread([&]() {
        try {
            auto proc = [&st](const Packet &p) { on_packet(&st, p); };
            radio->Init(proc, ch);
            if (!g_devourer_should_stop.load()) {
                rx_failed.store(true);
            }
        } catch (...) {
            rx_failed.store(true);
        }
        g_devourer_should_stop.store(true);
    });

    while (!g_devourer_should_stop.load()) {
        usleep(200000);
    }

    radio->StopRxLoop();
    if (rx_thread.joinable()) {
        rx_thread.join();
    }
    if (rx_failed.load()) {
        rc = -EIO;
    }

    radio.reset();
    usb_lock.reset();

    oipc_usb_fwd_close(st.fwd);
    libusb_close(handle);
    libusb_exit(ctx);
    close(usb_fd);
    return rc;
}