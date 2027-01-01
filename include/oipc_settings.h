/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_SETTINGS_H
#define OIPC_SETTINGS_H

#include <stddef.h>
#include <stdint.h>

/* Defaults match mod.json "config" and oipc_settings_defaults(). */
#define OIPC_SETTINGS_CHANNEL_DEFAULT 161 /* as OpenIPC's wfb.yaml */
#define OIPC_SETTINGS_CHANNEL_MIN 36
#define OIPC_SETTINGS_CHANNEL_MAX 177

#define OIPC_SETTINGS_WIDTH_DEFAULT 20 /* what an OpenIPC air unit sends out of the box */
#define OIPC_SETTINGS_ANTENNAS_DEFAULT 4 /* all of the goggles' own, combined; only 20 MHz has the choice */
#define OIPC_SETTINGS_PANEL_LOCK_DEFAULT 0 /* neither this nor the next has run on goggles */
#define OIPC_SETTINGS_STRIPS_DIRECT_DEFAULT 0
#define OIPC_SETTINGS_LINK_ID_DEFAULT 7669206u /* as OpenIPC's wfb.yaml */
#define OIPC_SETTINGS_LINK_ID_MAX 16777215u

typedef enum {
    OIPC_SETTINGS_SRC_USB = 0,
    OIPC_SETTINGS_SRC_ONBOARD = 1
} oipc_settings_source;

typedef struct {
    oipc_settings_source source;
    int channel;
    int width_mhz;
    int antennas;
    uint32_t link_id;
    int panel_lock;    /* the panel runs at the camera's rate */
    int strips_direct; /* pictures in strips: each is written into the picture on the panel */
    char codec[8];
} oipc_settings;

typedef struct {
    const char *source;
    const char *codec;
    const char *channel;
    const char *width_mhz;
    const char *antennas;
    const char *link_id;
    const char *panel_lock;
    const char *strip_form;
} oipc_settings_env;

void oipc_settings_defaults(oipc_settings *out);

/* Individual parsers: return 0 and write *out on accept; -1 on reject (invalid / NULL). */
int oipc_settings_parse_source(const char *value, oipc_settings_source *out);
int oipc_settings_parse_codec(const char *value, char *out, size_t cap);
int oipc_settings_parse_channel(const char *value, int *out);
int oipc_settings_parse_width_mhz(const char *value, int *out);
int oipc_settings_parse_antennas(const char *value, int *out);
int oipc_settings_parse_panel_lock(const char *value, int *out);
int oipc_settings_parse_strip_form(const char *value, int *direct);
int oipc_settings_parse_link_id(const char *value, uint32_t *out);

/* What the radio program is started with: 20 or 40 MHz for USB (10 becomes 20), 10 or 20 for onboard (40 becomes 10). */
int oipc_settings_radio_width_mhz(oipc_settings_source source, int width_mhz);

/*
 * Merge config file text (key=value lines) with optional env overrides (non-NULL/non-empty wins).
 * Unknown or out-of-range values are ignored so the previous field value is kept (defaults first).
 */
void oipc_settings_load(oipc_settings *out, const char *config_text, const oipc_settings_env *env);

#endif /* OIPC_SETTINGS_H */