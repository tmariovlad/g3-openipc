/* Host tests for mod settings parsing. SPDX-License-Identifier: AGPL-3.0-or-later */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "oipc_settings.h"

static void test_source_values(void)
{
    oipc_settings_source src;

    assert(oipc_settings_parse_source("usb", &src) == 0);
    assert(src == OIPC_SETTINGS_SRC_USB);
    assert(oipc_settings_parse_source("onboard", &src) == 0);
    assert(src == OIPC_SETTINGS_SRC_ONBOARD);
    assert(oipc_settings_parse_source("wifi", &src) != 0);
    assert(oipc_settings_parse_source("", &src) != 0);
    assert(oipc_settings_parse_source(NULL, &src) != 0);
}

static void test_codec_values(void)
{
    char codec[8];

    assert(oipc_settings_parse_codec("h265", codec, sizeof codec) == 0);
    assert(!strcmp(codec, "h265"));
    assert(oipc_settings_parse_codec("h264", codec, sizeof codec) == 0);
    assert(!strcmp(codec, "h264"));
    assert(oipc_settings_parse_codec("auto", codec, sizeof codec) == 0);
    assert(!strcmp(codec, "auto"));
    assert(oipc_settings_parse_codec("av1", codec, sizeof codec) != 0);
    assert(oipc_settings_parse_codec(NULL, codec, sizeof codec) != 0);
}

static void test_channel_bounds(void)
{
    int ch;

    assert(oipc_settings_parse_channel("36", &ch) == 0 && ch == 36);
    assert(oipc_settings_parse_channel("177", &ch) == 0 && ch == 177);
    assert(oipc_settings_parse_channel("100", &ch) == 0 && ch == 100);
    assert(oipc_settings_parse_channel("35", &ch) != 0);
    assert(oipc_settings_parse_channel("178", &ch) != 0);
    assert(oipc_settings_parse_channel("-1", &ch) != 0);
    assert(oipc_settings_parse_channel("x", &ch) != 0);
    assert(oipc_settings_parse_channel("36.5", &ch) != 0);
}

static void test_width_values(void)
{
    int w;

    assert(oipc_settings_parse_width_mhz("10", &w) == 0 && w == 10);
    assert(oipc_settings_parse_width_mhz("20", &w) == 0 && w == 20);
    assert(oipc_settings_parse_width_mhz("40", &w) == 0 && w == 40);
    assert(oipc_settings_parse_width_mhz("5", &w) != 0);
    assert(oipc_settings_parse_width_mhz("80", &w) != 0);
    assert(oipc_settings_parse_width_mhz("", &w) != 0);
}

static void test_display_values(void)
{
    oipc_settings s;
    oipc_settings_env env = {0};
    int on = -1;

    oipc_settings_defaults(&s);
    assert(s.panel_lock == 0 && s.strips_direct == 0);
    assert(oipc_settings_parse_panel_lock("on", &on) == 0 && on == 1);
    assert(oipc_settings_parse_panel_lock("off", &on) == 0 && on == 0);
    assert(oipc_settings_parse_panel_lock("1", &on) != 0 && oipc_settings_parse_panel_lock("", &on) != 0);
    assert(oipc_settings_parse_panel_lock(NULL, &on) != 0 && on == 0);
    assert(oipc_settings_parse_strip_form("direct", &on) == 0 && on == 1);
    assert(oipc_settings_parse_strip_form("joined", &on) == 0 && on == 0);
    assert(oipc_settings_parse_strip_form("on", &on) != 0 && on == 0);
    oipc_settings_load(&s, "panel_lock=on\nstrip_form=direct\n", NULL);
    assert(s.panel_lock == 1 && s.strips_direct == 1);
    oipc_settings_load(&s, "panel_lock=yes\nstrip_form=fast\n", NULL);
    assert(s.panel_lock == 0 && s.strips_direct == 0);
    env.panel_lock = "off";
    env.strip_form = "joined";
    oipc_settings_load(&s, "panel_lock=on\nstrip_form=direct\n", &env);
    assert(s.panel_lock == 0 && s.strips_direct == 0);
}

static void test_antennas_values(void)
{
    oipc_settings s;
    oipc_settings_env env = {0};
    int n = 7;

    assert(oipc_settings_parse_antennas("4", &n) == 0 && n == 4);
    assert(oipc_settings_parse_antennas("1", &n) == 0 && n == 1);
    assert(oipc_settings_parse_antennas("2", &n) != 0 && n == 1);
    assert(oipc_settings_parse_antennas("", &n) != 0);
    assert(oipc_settings_parse_antennas("41", &n) != 0);
    assert(oipc_settings_parse_antennas(NULL, &n) != 0);

    oipc_settings_load(&s, "antennas=1\n", NULL);
    assert(s.antennas == 1);
    oipc_settings_load(&s, "antennas=3\n", NULL);
    assert(s.antennas == 4);
    env.antennas = "1";
    oipc_settings_load(&s, "antennas=4\n", &env);
    assert(s.antennas == 1);
}

static void test_link_id_bounds(void)
{
    uint32_t id;

    assert(oipc_settings_parse_link_id("0", &id) == 0 && id == 0u);
    assert(oipc_settings_parse_link_id("16777215", &id) == 0 && id == 16777215u);
    assert(oipc_settings_parse_link_id("999", &id) == 0 && id == 999u);
    assert(oipc_settings_parse_link_id("16777216", &id) != 0);
    assert(oipc_settings_parse_link_id("-1", &id) != 0);
    assert(oipc_settings_parse_link_id("0x10", &id) != 0);
}

static void test_radio_width(void)
{
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_USB, 10) == 20);
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_USB, 20) == 20);
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_USB, 40) == 40);
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_USB, 0) == 20);
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_ONBOARD, 40) == 10);
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_ONBOARD, 20) == 20);
    assert(oipc_settings_radio_width_mhz(OIPC_SETTINGS_SRC_ONBOARD, 10) == 10);
}

/* 20 MHz is what an OpenIPC unit sends out of the box: both sources get it without a choice, the onboard radio 10 MHz
 * from a user who chose that. */
static void test_untouched_width(void)
{
    oipc_settings s;

    oipc_settings_load(&s, "source=onboard\n", NULL);
    assert(oipc_settings_radio_width_mhz(s.source, s.width_mhz) == 20);
    oipc_settings_load(&s, "source=onboard\nwidth_mhz=10\n", NULL);
    assert(oipc_settings_radio_width_mhz(s.source, s.width_mhz) == 10);
    oipc_settings_load(&s, "source=usb\n", NULL);
    assert(oipc_settings_radio_width_mhz(s.source, s.width_mhz) == 20);
}

static void test_load_valid(void)
{
    oipc_settings s;
    const char *cfg =
        "source=onboard\n"
        "channel=149\n"
        "width_mhz=40\n"
        "link_id=42\n"
        "codec=h264\n";

    oipc_settings_load(&s, cfg, NULL);
    assert(s.source == OIPC_SETTINGS_SRC_ONBOARD);
    assert(s.channel == 149);
    assert(s.width_mhz == 40);
    assert(s.link_id == 42u);
    assert(!strcmp(s.codec, "h264"));
}

static void test_load_invalid_ignored(void)
{
    oipc_settings s;
    oipc_settings_env env = {0};
    const char *cfg =
        "source=bad\n"
        "channel=12\n"
        "width_mhz=80\n"
        "link_id=99999999\n"
        "codec=vp9\n";

    oipc_settings_load(&s, cfg, NULL);
    assert(s.source == OIPC_SETTINGS_SRC_ONBOARD);
    assert(s.channel == OIPC_SETTINGS_CHANNEL_DEFAULT);
    assert(s.width_mhz == OIPC_SETTINGS_WIDTH_DEFAULT);
    assert(s.link_id == OIPC_SETTINGS_LINK_ID_DEFAULT);
    assert(!strcmp(s.codec, "auto"));

    oipc_settings_load(&s, "channel=88\n", &env);
    assert(s.channel == 88);

    env.channel = "200";
    oipc_settings_load(&s, "channel=88\n", &env);
    assert(s.channel == 88);

    env.channel = "44";
    oipc_settings_load(&s, "", &env);
    assert(s.channel == 44);
}

static void test_defaults_match_manifest(void)
{
    oipc_settings s;

    oipc_settings_defaults(&s);
    assert(s.source == OIPC_SETTINGS_SRC_ONBOARD);
    assert(s.channel == 161);
    assert(s.width_mhz == 20);
    assert(s.antennas == 4);
    assert(s.link_id == 7669206u);
    assert(!strcmp(s.codec, "auto"));
}

int main(void)
{
    alarm(120);
    test_source_values();
    test_codec_values();
    test_channel_bounds();
    test_width_values();
    test_antennas_values();
    test_display_values();
    test_link_id_bounds();
    test_radio_width();
    test_untouched_width();
    test_load_valid();
    test_load_invalid_ignored();
    test_defaults_match_manifest();
    printf("oipc_settings_test: ok\n");
    return 0;
}