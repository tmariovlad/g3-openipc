/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Receive-only devourer backend for RTL8812EU (0bda:a81a). Built and linked
 * against devourer at the pinned commit by the mod builder; not compiled by
 * host lane tests.
 */
#include "oipc_usb_devourer.h"

#include "oipc_usb_fwd.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
#include "env_config.h"

namespace {

constexpr uint16_t kVid = 0x0bda;
constexpr uint16_t kPid = 0xa81a;

struct RunState {
    oipc_usb_fwd *fwd = nullptr;
    uint8_t wifi_channel = 36;
    unsigned width_mhz = 20;
};

static uint16_t ieee_channel_freq_mhz(uint8_t channel)
{
    if (channel >= 1 && channel <= 14) {
        if (channel == 14) {
            return 2484;
        }
        return (uint16_t)(2407 + channel * 5);
    }
    return (uint16_t)(5000 + channel * 5);
}

static uint8_t desc_rate_to_mcs(uint16_t data_rate)
{
    if (data_rate >= 0x100) {
        return (uint8_t)((data_rate >> 4) & 0x0f);
    }
    if (data_rate >= 0x80) {
        return (uint8_t)(data_rate & 0x7f);
    }
    return (uint8_t)(data_rate & 0x0f);
}

static uint8_t attrib_bw_to_mhz(uint8_t bw, unsigned default_mhz)
{
    switch (bw) {
    case 0:
        return 20;
    case 1:
        return 40;
    case 2:
        return 80;
    default:
        return (uint8_t)default_mhz;
    }
}

static void fill_wrxfwd(const RunState &st, const rx_pkt_attrib &a, oipc_usb_wrxfwd *out)
{
    out->wlan_idx = 0;
    for (unsigned i = 0; i < OIPC_USB_RX_ANT_MAX; ++i) {
        if (i < 2 && a.rssi[i] != 0) {
            out->antenna[i] = (uint8_t)i;
            out->rssi[i] = (int8_t)a.rssi[i];
            out->noise[i] = a.snr[i] != 0 ? (int8_t)(out->rssi[i] - (int8_t)a.snr[i]) : out->rssi[i];
        } else {
            out->antenna[i] = 0xff;
            out->rssi[i] = -127;
            out->noise[i] = 127;
        }
    }
    out->freq_mhz = ieee_channel_freq_mhz(st.wifi_channel);
    out->mcs_index = desc_rate_to_mcs(a.data_rate);
    out->bandwidth = attrib_bw_to_mhz(a.bw, st.width_mhz);
}

static void on_packet(RunState *st, const Packet &packet)
{
    if (st == nullptr || st->fwd == nullptr || packet.Data.empty()) {
        return;
    }
    if (packet.RxAtrib.crc_err || packet.RxAtrib.icv_err) {
        return;
    }

    oipc_usb_wrxfwd meta{};
    fill_wrxfwd(*st, packet.RxAtrib, &meta);
    const int fcs = packet.RxAtrib.fcs_present ? 1 : 0;
    (void)oipc_usb_fwd_frame(st->fwd, &meta, packet.Data.data(), packet.Data.size(), fcs);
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

    int usb_fd = open(usb_device_path, O_RDWR | O_CLOEXEC);
    if (usb_fd < 0) {
        oipc_usb_fwd_close(st.fwd);
        return -errno;
    }

    libusb_context *ctx = nullptr;
    if (libusb_init(&ctx) != 0) {
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -EIO;
    }

    libusb_device_handle *handle = nullptr;
    int rc = libusb_wrap_sys_device(ctx, static_cast<intptr_t>(usb_fd), &handle);
    if (rc != 0 || handle == nullptr) {
        libusb_exit(ctx);
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -EIO;
    }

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

    auto logger = std::make_shared<Logger>();
    std::shared_ptr<devourer::UsbDeviceLock> usb_lock;
    int iface = devourer::find_wifi_interface(handle);
    rc = devourer::claim_interface_then_reset(handle, iface, logger, true, usb_lock, {}, ctx);
    if (rc != 0) {
        libusb_close(handle);
        libusb_exit(ctx);
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -EBUSY;
    }

    WiFiDriver driver(logger);
    std::unique_ptr<IRadio> radio = driver.CreateRadio(handle, ctx, usb_lock, devourer_config_from_env());
    if (!radio) {
        libusb_close(handle);
        libusb_exit(ctx);
        close(usb_fd);
        oipc_usb_fwd_close(st.fwd);
        return -ENODEV;
    }

    SelectedChannel ch{};
    ch.Channel = wifi_channel;
    ch.ChannelOffset = 0;
    ch.ChannelWidth = width_enum(width_mhz);

    install_devourer_signal_handlers();
    std::thread rx_thread([&]() {
        auto proc = [&st](const Packet &p) { on_packet(&st, p); };
        radio->Init(proc, ch);
    });

    while (!g_devourer_should_stop.load()) {
        usleep(200000);
    }

    radio->StopRxLoop();
    if (rx_thread.joinable()) {
        rx_thread.join();
    }

    oipc_usb_fwd_close(st.fwd);
    libusb_close(handle);
    libusb_exit(ctx);
    close(usb_fd);
    return 0;
}