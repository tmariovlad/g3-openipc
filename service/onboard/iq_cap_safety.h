/*
 * iq_cap_safety.h — Verbatim I12 01.00.1600 firmware-word guards & preflight safety checks.
 *
 * Host-testable pure C11 module shared by falcon_iq_cap and tests/test_iq_cap.c.
 * Reuses exact addresses & stock words from tinkerglass/mods/analog/view/load.c and
 * hook/cp_offload.h — ZERO custom radio firmware binary, ZERO TX writes.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FALCON_IQ_CAP_SAFETY_H
#define FALCON_IQ_CAP_SAFETY_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IQCAP_HOOK_DEFAULT_PATH  "/vendor/tinkerglass/current/mods/analog/assets/radio_hook.bin"
#define IQCAP_ANALOG_DEFAULT_DIR "/data/tinkerglass/data/analog"
#define IQCAP_FILES_FLYING       "flying"
#define IQCAP_SERVICE_LOCK       "service.lock"
#define IQCAP_SERVICE_RADIO      "radio"

#define IQCAP_HOOK_MIN_BYTES     1024u
#define IQCAP_HOOK_MAX_BYTES     0x6000u

#define IQCAP_DUR_MIN_MS         100u
#define IQCAP_DUR_MAX_MS         2000u
#define IQCAP_DUR_DEFAULT_MS     500u
#define IQCAP_HARD_WALL_CAP_S    10u
#define IQCAP_FREE_SLACK_BYTES   (32ULL * 1024ULL * 1024ULL)

#define IQCAP_GAIN_MIN_DB        (-40)
#define IQCAP_GAIN_MAX_DB        40
#define IQCAP_GAIN_DEFAULT_DB    20
#define IQCAP_THERMAL_WARN_C     75
#define IQCAP_THERMAL_CUTOFF_C   82

/* Verbatim Goggles 3 fw 01.00.1600 words from mods/analog/view/load.c + hook/cp_offload.h */
#define IQCAP_HOOK_AT            0x51000u
#define IQCAP_START_SLOT         0x898u
#define IQCAP_START_WORD         0x0000a625u
#define IQCAP_DOWNLOAD           0x61128000u
#define IQCAP_LK_AFTER_AP        0x6110bcc9u

#define IQCAP_CP_IDLE_PATCH_GLOB 0x70004118u
#define IQCAP_CP_IDLE_ORIG_WORD  ((0xe7fdu << 16) | 0xbf30u)

typedef struct {
    uint32_t addr;
    uint32_t stock;
    uint32_t ours;
} iqcap_band_word_t;

typedef struct {
    uint32_t addr;
    uint32_t expected;
    const char *label;
} iqcap_fw_guard_t;

#define IQCAP_BAND_COUNT  8u
#define IQCAP_GUARD_COUNT 10u /* START_SLOT + 8 BAND words + CP_IDLE_PATCH_GLOB */

extern const iqcap_band_word_t g_iqcap_band_words[IQCAP_BAND_COUNT];
extern const iqcap_fw_guard_t  g_iqcap_fw_guards[IQCAP_GUARD_COUNT];

typedef int (*iqcap_read_word_cb)(uint32_t addr, uint32_t *out_val, void *ctx);

/* Verifies ALL 10 01.00.1600 AP+CP firmware words before touching Sparrow2 RAM.
 * Returns 0 iff every word matches; returns -1 and writes mismatch detail into errbuf on failure. */
int iqcap_verify_fw_words(iqcap_read_word_cb read_cb, void *ctx, char *errbuf, size_t errlen);

uint32_t iqcap_clamp_dur_ms(long req_ms);
int      iqcap_clamp_gain_db(int req_db);
uint64_t iqcap_needed_bytes(uint32_t dur_ms);
int      iqcap_check_free_space(const char *out_path, uint64_t needed_bytes,
                                uint64_t *avail_out, char *errbuf, size_t errlen);

/* Preflight checks (read-only except acquiring non-blocking flock on service.lock).
 * Refuses start if FILES_FLYING exists, service.lock is held, or hook file missing/bad size. */
int iqcap_check_live_preflight(const char *analog_dir, const char *hook_path,
                               int *out_lock_fd, char *errbuf, size_t errlen);

/* Preflight checks (read-only except acquiring non-blocking flock on service.lock).
 * Refuses start if FILES_FLYING exists, service.lock is held, hook file missing/bad size,
 * or parent filesystem lacks needed_bytes + 32 MiB free space. */
int iqcap_check_preflight(const char *analog_dir, const char *hook_path,
                          const char *out_path, uint32_t dur_ms,
                          int *out_lock_fd, char *errbuf, size_t errlen);

/* Build the sibling analog hook path from an executable path
 * (.../mods/falcon/bin/falcon_rx -> .../mods/analog/assets/radio_hook.bin).
 * Returns 0 when a directory prefix was found, -1 otherwise. */
int iqcap_hook_path_for_exe(const char *exe_path, char *out, size_t cap);
/* Resolve radio_hook.bin: FALCON_RADIO_HOOK_PATH, FALCON_HOOK_PATH, executable-relative
 * (.../mods/analog/assets/radio_hook.bin), /vendor/tinkerglass/current/..., /data/local/tmp.
 * Returns 0 when an existing readable file was found (path in out), -1 otherwise (out holds
 * the preferred path that was checked so the caller can report ENOENT accurately). */
int iqcap_resolve_hook_path(const char *exe_path, char *out, size_t cap);

/* Shared boot_id marker helpers for SERVICE_RADIO. */
int  iqcap_write_boot_id_marker(const char *analog_dir);
void iqcap_remove_boot_id_marker(const char *analog_dir);

/* Reusable I12 Sparrow2 radio lifecycle helpers (implemented in iq_cap_radio.c). */
void   iqcap_gfsk_back(void);
int    iqcap_gfsk_quiet(void);
int    iqcap_radio_stock(int wait_back);
int    iqcap_radio_load_unmodified(const char *hook_path, const volatile sig_atomic_t *stop,
                                   char *errbuf, size_t errlen);
int    iqcap_radio_open_hooked(int *ep_in, int *ep_out, const volatile sig_atomic_t *stop);
int    iqcap_radio_park_and_tune(int fd, int ep_in, int ep_out, uint32_t freq_mhz, int gain_db,
                                 const volatile sig_atomic_t *stop);
int    iqcap_radio_restore_and_park(int fd, int ep_in, int ep_out);
size_t iqcap_radio_build_gapless_gain_msg(void *dst, size_t cap, int db);

/* Thermal / fan logcat helper (Goggles 3 has no /sys/class/thermal/thermal_zone*). */
int iqcap_parse_thermal_logcat_line(const char *line, int *temp_c_out, int *fan_rpm_out);
const char *iqcap_thermal_hint_cmd(void);

#ifdef __cplusplus
}
#endif
#endif /* FALCON_IQ_CAP_SAFETY_H */
