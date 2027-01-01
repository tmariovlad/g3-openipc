/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cfg_line_value(const char *text, const char *key, char *out, size_t cap)
{
    size_t kl;

    if (text == NULL || key == NULL || out == NULL || cap == 0) {
        return 0;
    }
    kl = strlen(key);
    for (const char *line = text; *line != '\0';) {
        if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
            size_t len = strcspn(line + kl + 1, "\r\n");
            if (len >= cap) {
                len = cap - 1;
            }
            memcpy(out, line + kl + 1, len);
            out[len] = '\0';
            return 1;
        }
        const char *nl = strchr(line, '\n');
        if (nl == NULL) {
            break;
        }
        line = nl + 1;
    }
    return 0;
}

static int env_present(const char *s)
{
    return s != NULL && *s != '\0';
}

void oipc_settings_defaults(oipc_settings *out)
{
    if (out == NULL) {
        return;
    }
    out->source = OIPC_SETTINGS_SRC_ONBOARD;
    out->channel = OIPC_SETTINGS_CHANNEL_DEFAULT;
    out->width_mhz = OIPC_SETTINGS_WIDTH_DEFAULT;
    out->antennas = OIPC_SETTINGS_ANTENNAS_DEFAULT;
    out->link_id = OIPC_SETTINGS_LINK_ID_DEFAULT;
    out->panel_lock = OIPC_SETTINGS_PANEL_LOCK_DEFAULT;
    out->strips_direct = OIPC_SETTINGS_STRIPS_DIRECT_DEFAULT;
    (void)snprintf(out->codec, sizeof out->codec, "auto");
}

int oipc_settings_parse_source(const char *value, oipc_settings_source *out)
{
    if (value == NULL || out == NULL) {
        return -1;
    }
    if (strcmp(value, "usb") == 0) {
        *out = OIPC_SETTINGS_SRC_USB;
        return 0;
    }
    if (strcmp(value, "onboard") == 0) {
        *out = OIPC_SETTINGS_SRC_ONBOARD;
        return 0;
    }
    return -1;
}

int oipc_settings_parse_codec(const char *value, char *out, size_t cap)
{
    if (value == NULL || out == NULL || cap == 0) {
        return -1;
    }
    if (strcmp(value, "auto") == 0) {
        (void)snprintf(out, cap, "auto");
        return 0;
    }
    if (strcmp(value, "h264") == 0) {
        (void)snprintf(out, cap, "h264");
        return 0;
    }
    if (strcmp(value, "h265") == 0) {
        (void)snprintf(out, cap, "h265");
        return 0;
    }
    return -1;
}

int oipc_settings_parse_channel(const char *value, int *out)
{
    char *end = NULL;
    long x;

    if (value == NULL || out == NULL) {
        return -1;
    }
    x = strtol(value, &end, 10);
    if (end == value || *end != '\0' || x < OIPC_SETTINGS_CHANNEL_MIN || x > OIPC_SETTINGS_CHANNEL_MAX) {
        return -1;
    }
    *out = (int)x;
    return 0;
}

int oipc_settings_parse_width_mhz(const char *value, int *out)
{
    int w;

    if (value == NULL || out == NULL) {
        return -1;
    }
    if (strcmp(value, "10") == 0) {
        w = 10;
    } else if (strcmp(value, "20") == 0) {
        w = 20;
    } else if (strcmp(value, "40") == 0) {
        w = 40;
    } else {
        return -1;
    }
    *out = w;
    return 0;
}

int oipc_settings_parse_antennas(const char *value, int *out)
{
    if (value == NULL || out == NULL || (strcmp(value, "1") != 0 && strcmp(value, "4") != 0)) {
        return -1;
    }
    *out = value[0] - '0';
    return 0;
}

/* One of two words: 0 or 1 */
static int parse_either(const char *value, const char *zero, const char *one, int *out)
{
    if (value == NULL || out == NULL || (strcmp(value, zero) != 0 && strcmp(value, one) != 0)) {
        return -1;
    }
    *out = strcmp(value, one) == 0;
    return 0;
}

int oipc_settings_parse_panel_lock(const char *value, int *out) { return parse_either(value, "off", "on", out); }

int oipc_settings_parse_strip_form(const char *value, int *direct) { return parse_either(value, "joined", "direct", direct); }

int oipc_settings_parse_link_id(const char *value, uint32_t *out)
{
    char *end = NULL;
    unsigned long x;

    if (value == NULL || out == NULL) {
        return -1;
    }
    x = strtoul(value, &end, 10);
    if (end == value || *end != '\0' || x > OIPC_SETTINGS_LINK_ID_MAX) {
        return -1;
    }
    *out = (uint32_t)x;
    return 0;
}

int oipc_settings_radio_width_mhz(oipc_settings_source source, int width_mhz)
{
    if (source == OIPC_SETTINGS_SRC_ONBOARD) {
        return width_mhz == 20 ? 20 : 10;
    }
    return width_mhz == 40 ? 40 : 20;
}

static void apply_field_source(oipc_settings *s, const char *value)
{
    oipc_settings_source src;

    if (oipc_settings_parse_source(value, &src) == 0) {
        s->source = src;
    }
}

static void apply_field_codec(oipc_settings *s, const char *value)
{
    char buf[sizeof s->codec];

    if (oipc_settings_parse_codec(value, buf, sizeof buf) == 0) {
        (void)snprintf(s->codec, sizeof s->codec, "%s", buf);
    }
}

static void apply_field_channel(oipc_settings *s, const char *value)
{
    int ch;

    if (oipc_settings_parse_channel(value, &ch) == 0) {
        s->channel = ch;
    }
}

static void apply_field_width(oipc_settings *s, const char *value)
{
    int w;

    if (oipc_settings_parse_width_mhz(value, &w) == 0) {
        s->width_mhz = w;
    }
}

static void apply_field_antennas(oipc_settings *s, const char *value)
{
    int n;

    if (oipc_settings_parse_antennas(value, &n) == 0) {
        s->antennas = n;
    }
}

static void apply_field_link_id(oipc_settings *s, const char *value)
{
    uint32_t id;

    if (oipc_settings_parse_link_id(value, &id) == 0) {
        s->link_id = id;
    }
}

void oipc_settings_load(oipc_settings *out, const char *config_text, const oipc_settings_env *env)
{
    char v[64];

    if (out == NULL) {
        return;
    }
    oipc_settings_defaults(out);

    if (config_text != NULL) {
        if (cfg_line_value(config_text, "source", v, sizeof v)) {
            apply_field_source(out, v);
        }
        if (cfg_line_value(config_text, "codec", v, sizeof v)) {
            apply_field_codec(out, v);
        }
        if (cfg_line_value(config_text, "channel", v, sizeof v)) {
            apply_field_channel(out, v);
        }
        if (cfg_line_value(config_text, "width_mhz", v, sizeof v)) {
            apply_field_width(out, v);
        }
        if (cfg_line_value(config_text, "antennas", v, sizeof v)) {
            apply_field_antennas(out, v);
        }
        if (cfg_line_value(config_text, "link_id", v, sizeof v)) {
            apply_field_link_id(out, v);
        }
        if (cfg_line_value(config_text, "panel_lock", v, sizeof v)) {
            (void)oipc_settings_parse_panel_lock(v, &out->panel_lock); /* as it was if it is no valid value */
        }
        if (cfg_line_value(config_text, "strip_form", v, sizeof v)) {
            (void)oipc_settings_parse_strip_form(v, &out->strips_direct);
        }
    }

    if (env != NULL) {
        if (env_present(env->source)) {
            apply_field_source(out, env->source);
        }
        if (env_present(env->codec)) {
            apply_field_codec(out, env->codec);
        }
        if (env_present(env->channel)) {
            apply_field_channel(out, env->channel);
        }
        if (env_present(env->width_mhz)) {
            apply_field_width(out, env->width_mhz);
        }
        if (env_present(env->antennas)) {
            apply_field_antennas(out, env->antennas);
        }
        if (env_present(env->link_id)) {
            apply_field_link_id(out, env->link_id);
        }
        if (env_present(env->panel_lock)) {
            (void)oipc_settings_parse_panel_lock(env->panel_lock, &out->panel_lock);
        }
        if (env_present(env->strip_form)) {
            (void)oipc_settings_parse_strip_form(env->strip_form, &out->strips_direct);
        }
    }
}