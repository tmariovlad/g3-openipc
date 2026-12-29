/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "oipc_usb_runner.h"

typedef struct {
    int calls;
    const char *device;
    uint32_t channel_id;
    uint8_t wifi_channel;
    unsigned width_mhz;
    uint16_t udp_port;
    int rc;
} fake_runner_state;

static fake_runner_state g_state;

static int fake_runner(const char *usb_device_path, uint32_t channel_id, uint8_t wifi_channel, unsigned width_mhz,
                       uint16_t udp_port)
{
    g_state.calls += 1;
    g_state.device = usb_device_path;
    g_state.channel_id = channel_id;
    g_state.wifi_channel = wifi_channel;
    g_state.width_mhz = width_mhz;
    g_state.udp_port = udp_port;
    return g_state.rc;
}

static void reset_state(void)
{
    memset(&g_state, 0, sizeof(g_state));
}

int main(void)
{
    char a0[] = "oipc_usb";
    char a1[] = "--device";
    char a2[] = "/dev/bus/usb/001/002";
    char a3[] = "--channel-id";
    char a4[] = "1234abcd";
    char a5[] = "--wifi-channel";
    char a6[] = "44";
    char a7[] = "--width";
    char a8[] = "40";
    char a9[] = "--udp-port";
    char a10[] = "5602";
    char *argv_ok[] = {a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10};

    reset_state();
    g_state.rc = 0;
    assert(oipc_usb_main_entry(11, argv_ok, fake_runner) == 0);
    assert(g_state.calls == 1);
    assert(strcmp(g_state.device, a2) == 0);
    assert(g_state.channel_id == 0x1234abcdu);
    assert(g_state.wifi_channel == 44u);
    assert(g_state.width_mhz == 40u);
    assert(g_state.udp_port == 5602u);

    reset_state();
    g_state.rc = -5;
    assert(oipc_usb_main_entry(11, argv_ok, fake_runner) == 1);
    assert(g_state.calls == 1);

    reset_state();
    char h0[] = "oipc_usb";
    char h1[] = "--help";
    char *argv_help[] = {h0, h1};
    assert(oipc_usb_main_entry(2, argv_help, fake_runner) == 0);
    assert(g_state.calls == 0);

    reset_state();
    char b0[] = "oipc_usb";
    char b1[] = "--device";
    char b2[] = "/dev/null";
    char *argv_bad[] = {b0, b1, b2};
    assert(oipc_usb_main_entry(3, argv_bad, fake_runner) == 2);
    assert(g_state.calls == 0);

    return 0;
}
