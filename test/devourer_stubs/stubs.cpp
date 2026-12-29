/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "stub_state.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

#include "SignalStop.h"
#include "WiFiDriver.h"
#include "libusb.h"
#include "oipc_usb_fwd.h"
#include "oipc_usb_meta.h"
#include "oipc_usb_pkt.h"

namespace oipc_usb_devourer_stub {

static Config g_config;
static Stats g_stats;

Config &config()
{
    return g_config;
}

Stats &stats()
{
    return g_stats;
}

void reset()
{
    g_config = Config{};
    g_stats = Stats{};
    g_devourer_should_stop.store(false);
}

} /* namespace oipc_usb_devourer_stub */

std::atomic<bool> g_devourer_should_stop{false};

namespace {

class FakeUsbDeviceLock : public devourer::UsbDeviceLock {};

class FakeRadio : public IRadio {
  public:
    void Init(std::function<void(const Packet &)> proc, SelectedChannel ch) override
    {
        using namespace oipc_usb_devourer_stub;
        Stats &st = stats();
        const Config &cfg = config();

        st.radio_init_calls += 1;
        st.init_channel = ch.Channel;
        st.init_channel_offset = ch.ChannelOffset;
        st.init_width_mhz = (ch.ChannelWidth == CHANNEL_WIDTH_40) ? 40u : ((ch.ChannelWidth == CHANNEL_WIDTH_80) ? 80u : 20u);

        if (cfg.init_throws) {
            if (cfg.init_throws_after_stop) {
                while (!stop_.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            throw std::runtime_error("Init failure");
        }

        if (cfg.emit_packet) {
            Packet p;
            p.Data.assign({0x08u, 0x01u, 0x00u, 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x57u, 0x42u,
                           0x12u, 0x34u, 0x56u, 0x78u, 0x57u, 0x42u, 0x12u, 0x34u, 0x56u, 0x78u, 0x00u, 0x00u,
                           0xdeu, 0xadu});
            p.RxAtrib.data_rate = 0x11u;
            p.RxAtrib.bw = 1u;
            p.RxAtrib.rssi[0] = 75u;
            p.RxAtrib.snr[0] = 12;
            p.RxAtrib.fcs_present = true;
            p.RxAtrib.crc_err = false;
            p.RxAtrib.icv_err = true;
            proc(p);
        }

        if (cfg.init_returns) {
            return;
        }

        while (!stop_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void StopRxLoop() override
    {
        oipc_usb_devourer_stub::stats().radio_stop_calls += 1;
        stop_.store(true);
    }

  private:
    std::atomic<bool> stop_{false};
};

static libusb_context g_ctx;
static libusb_device_handle g_handle;
static libusb_device g_device;

} /* namespace */

extern "C" oipc_usb_fwd *oipc_usb_fwd_open(uint32_t channel_id, uint16_t udp_port)
{
    using namespace oipc_usb_devourer_stub;
    Stats &st = stats();
    st.fwd_open_calls += 1;
    st.fwd_channel_id = channel_id;
    st.fwd_udp_port = udp_port;
    if (config().fwd_open_fails) {
        errno = ENOMEM;
        return nullptr;
    }
    return reinterpret_cast<oipc_usb_fwd *>(0x1);
}

extern "C" void oipc_usb_fwd_close(oipc_usb_fwd *fwd)
{
    (void)fwd;
    oipc_usb_devourer_stub::stats().fwd_close_calls += 1;
}

extern "C" int oipc_usb_pkt_forward(oipc_usb_fwd *fwd, const oipc_usb_rx_phy *phy, uint8_t wifi_channel,
                                    unsigned width_mhz, const uint8_t *mpdu, size_t mpdu_len, int fcs_present,
                                    int crc_err, int icv_err)
{
    (void)fwd;
    using namespace oipc_usb_devourer_stub;
    Stats &st = stats();
    st.pkt_forward_calls += 1;
    st.pkt_wifi_channel = wifi_channel;
    st.pkt_width_mhz = width_mhz;
    if (phy != nullptr) {
        st.pkt_phy_data_rate = phy->data_rate;
        st.pkt_phy_bw = phy->bw;
        st.pkt_phy_rssi0 = (int8_t)phy->rssi_pwdb[0];
        st.pkt_phy_snr0 = phy->snr_half_db[0];
    }
    st.pkt_mpdu_len = mpdu_len;
    if (mpdu != nullptr && mpdu_len > 0) {
        st.pkt_mpdu_tail = mpdu[mpdu_len - 1];
    }
    st.pkt_fcs = (uint8_t)(fcs_present != 0);
    st.pkt_crc = (uint8_t)(crc_err != 0);
    st.pkt_icv = (uint8_t)(icv_err != 0);
    return 1;
}

extern "C" int libusb_init(libusb_context **ctx)
{
    using namespace oipc_usb_devourer_stub;
    if (config().libusb_init_rc != 0) {
        return config().libusb_init_rc;
    }
    *ctx = &g_ctx;
    return 0;
}

extern "C" int libusb_wrap_sys_device(libusb_context *ctx, intptr_t sys_dev, libusb_device_handle **dev_handle)
{
    (void)ctx;
    (void)sys_dev;
    using namespace oipc_usb_devourer_stub;
    if (config().libusb_wrap_rc != 0) {
        return config().libusb_wrap_rc;
    }
    *dev_handle = &g_handle;
    return 0;
}

extern "C" libusb_device *libusb_get_device(libusb_device_handle *dev_handle)
{
    (void)dev_handle;
    return &g_device;
}

extern "C" int libusb_get_device_descriptor(libusb_device *dev, struct libusb_device_descriptor *desc)
{
    (void)dev;
    using namespace oipc_usb_devourer_stub;
    if (config().libusb_desc_rc != 0) {
        return config().libusb_desc_rc;
    }
    desc->idVendor = config().vid;
    desc->idProduct = config().pid;
    return 0;
}

extern "C" void libusb_close(libusb_device_handle *dev_handle)
{
    (void)dev_handle;
    oipc_usb_devourer_stub::stats().libusb_close_calls += 1;
}

extern "C" void libusb_exit(libusb_context *ctx)
{
    (void)ctx;
    oipc_usb_devourer_stub::stats().libusb_exit_calls += 1;
}

void install_devourer_signal_handlers()
{
    using namespace oipc_usb_devourer_stub;
    stats().install_signal_calls += 1;
    g_devourer_should_stop.store(config().signal_stop_on_install);
}

namespace devourer {

int find_wifi_interface(libusb_device_handle *handle)
{
    (void)handle;
    return 0;
}

int claim_interface_then_reset(libusb_device_handle *handle, int iface, std::shared_ptr<Logger> logger, bool force_reset,
                               std::shared_ptr<UsbDeviceLock> &usb_lock, std::initializer_list<int> options,
                               libusb_context *ctx)
{
    (void)handle;
    (void)iface;
    (void)logger;
    (void)force_reset;
    (void)options;
    (void)ctx;
    using namespace oipc_usb_devourer_stub;
    stats().claim_calls += 1;
    if (config().claim_rc != 0) {
        return config().claim_rc;
    }
    usb_lock = std::make_shared<FakeUsbDeviceLock>();
    return 0;
}

} /* namespace devourer */

WiFiDriver::WiFiDriver(std::shared_ptr<Logger> logger) : logger_(std::move(logger))
{
}

std::unique_ptr<IRadio> WiFiDriver::CreateRadio(libusb_device_handle *handle, libusb_context *ctx,
                                                std::shared_ptr<devourer::UsbDeviceLock> usb_lock,
                                                const devourer::DeviceConfig &cfg)
{
    (void)handle;
    (void)ctx;
    (void)usb_lock;
    (void)cfg;
    (void)logger_;
    using namespace oipc_usb_devourer_stub;
    stats().create_radio_calls += 1;
    if (!config().create_radio) {
        return nullptr;
    }
    return std::unique_ptr<IRadio>(new FakeRadio());
}
