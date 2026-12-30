/*
 * iq_cap_safety.h — Verbatim I12 01.00.1600 firmware-word guards & preflight safety checks.
 *
 * Host-testable pure C11 module shared by falcon_iq_cap and tests/test_iq_cap.c.
 * Reuses exact addresses & stock words from tinkerglass/mods/analog/view/load.c and
 * hook/cp_offload.h — ZERO TX writes. At 10 MHz the radio runs the Analog mod's unmodified radio_hook.bin,
 * at 20 MHz this mod's own openipc_radio_hook.bin.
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
#define IQCAP_OWN_HOOK_NAME      "openipc_radio_hook.bin"
#define IQCAP_OWN_SECOND_NAME    "openipc_radio_cp.bin"     /* next to it: the program for the radio's second core */
#define IQCAP_OWN_HOOK_DEFAULT_PATH "/vendor/tinkerglass/current/mods/openipc/assets/" IQCAP_OWN_HOOK_NAME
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

/* The program for the radio's second core, as fw/hook/g3_fw.h has it (derived there from DJI's firmware 01.00.1600):
 * where it lies seen from the boot loader, the free room there, the page both cores share, and the jump to the program
 * that takes the place of the idle loop's word. */
#define IQCAP_CP_HOOK_LOAD       0x7006e500u
#define IQCAP_CP_HOOK_MIN_BYTES  512u
#define IQCAP_CP_HOOK_MAX_BYTES  0x1b00u
#define IQCAP_CP_CTRL            0x611ff000u
#define IQCAP_CP_IDLE_OURS       0xb9f2f06au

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

/* The radio's search list is moved to a channel no O4 aircraft uses, or DJI's firmware, which still runs under the
 * hook, links with one that is switched on. scan: the list's first word. */
#define IQCAP_PARK_CH  (2284u + 5633u - 5470u)
typedef enum { IQCAP_PARK_WAIT = 0, IQCAP_PARK_WRITE, IQCAP_PARK_CHECK } iqcap_park_action_t;
iqcap_park_action_t iqcap_park_next(uint32_t scan);
/* Whether the radio listens on the parking channel, or on ours already. */
int iqcap_park_tuned(uint32_t tuned, uint32_t ours);

/* Sleeps for the whole time, whatever signals arrive: a pulse on a line of the radio must not be cut short. */
void iqcap_hold_ms(int ms);

typedef int (*iqcap_read_word_cb)(uint32_t addr, uint32_t *out_val, void *ctx);

/* Verifies ALL 10 01.00.1600 AP+CP firmware words before touching Sparrow2 RAM.
 * Returns 0 iff every word matches; returns -1 and writes mismatch detail into errbuf on failure. */
int iqcap_verify_fw_words(iqcap_read_word_cb read_cb, void *ctx, char *errbuf, size_t errlen);

/* The program for the second core, which four antennas at 20 MHz need. */
typedef struct {
    char path[512];
    int  loaded;            /* out: the second core will run it */
    char why[160];          /* out: if not, why */
} iqcap_second_t;

/* The boot loader's reach into the radio's memory: 0, or -1. put() copies n bytes, a multiple of 4, to at. */
typedef struct {
    iqcap_read_word_cb read_word;
    int (*set_word)(uint32_t addr, uint32_t v, void *ctx);
    int (*put)(uint32_t at, const uint8_t *b, size_t n, void *ctx);
    const volatile sig_atomic_t *stop;
    void *ctx;
} iqcap_second_io_t;

#define IQCAP_LOAD_AGAIN 1
#define IQCAP_UNTOUCHED  2
/* Puts it where the second core will find it, after the firmware's words were verified and before any core is started. The
 * core runs it only through its idle loop's word, so that is written last, once the whole image was read back and
 * the shared page does not say ready, and only over DJI's word. image has n bytes and 3 more, or is NULL.
 * 0: `loaded` says whether four antennas are possible; if not, DJI's idle loop is in place and the radio can start.
 * IQCAP_LOAD_AGAIN: the boot loader or the idle word is in doubt. Do not start the radio: load it again without this. */
int iqcap_load_second(const iqcap_second_io_t *io, const uint8_t *image, size_t n, iqcap_second_t *second);

/* What the boot loader's console has answered so far to a read of one word: 1 with the word once its line and the prompt
 * after it are there, 0 while anything is missing. The echo of the command may hold a prompt too: that one is not the end. */
int iqcap_word_answer(const char *text, uint32_t addr, uint32_t *out);

uint32_t iqcap_clamp_dur_ms(long req_ms);
int      iqcap_clamp_gain_db(int req_db);
uint64_t iqcap_needed_bytes(uint32_t dur_ms);
int      iqcap_check_free_space(const char *out_path, uint64_t needed_bytes,
                                uint64_t *avail_out, char *errbuf, size_t errlen);

/* Preflight checks (only takes, and if need be creates, service.lock).
 * Refuses start if FILES_FLYING exists, service.lock is held, or hook file missing/bad size. */
int iqcap_check_live_preflight(const char *analog_dir, const char *hook_path,
                               int *out_lock_fd, char *errbuf, size_t errlen);

/* Preflight checks (only takes, and if need be creates, service.lock).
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

/* The radio program of the 20 MHz stream, which comes with this mod: .../mods/openipc/bin/oipc_onboard ->
 * .../mods/openipc/assets/openipc_radio_hook.bin, else where the mod is installed. No environment variable: those name
 * the Analog mod's program. Returns 0 when the file is there; -1 with the first path that was tried in out. */
int iqcap_resolve_own_hook_path(const char *exe_path, char *out, size_t cap);

/* Reusable I12 Sparrow2 radio lifecycle helpers (implemented in iq_cap_radio.c). */
void   iqcap_gfsk_back(void);
int    iqcap_gfsk_quiet(void);
/* The two halves of a restore, for oipc_radio_ops. */
int    iqcap_radio_put_back(void *ctx, int attempt);
int    iqcap_radio_is_back(void *ctx);
void   iqcap_radio_resume(void *ctx);
/* Whether a load may go on: 0, or the reason not to in err. reset_next: the radio is still DJI's, and is reset right
 * after this, or once DJI's service has stopped; else it is ours already. */
typedef int (*iqcap_may_cb)(void *ctx, int reset_next, char *err, size_t errlen);
/* second: the second core's program too, or NULL. 0, -1, IQCAP_LOAD_AGAIN: call it again with NULL there, or
 * IQCAP_UNTOUCHED: it failed before this call reset the radio, though DJI's service may be stopped. */
int    iqcap_radio_load_unmodified(const char *hook_path, iqcap_second_t *second, iqcap_may_cb may, void *ctx,
                                   const volatile sig_atomic_t *stop, char *errbuf, size_t errlen);
int    iqcap_radio_open_hooked(int *ep_in, int *ep_out, const volatile sig_atomic_t *stop);
/* What the program in the radio answers to a PING: its protocol number, and `cap` words about its state at most.
 * The number of words, or -1 without an answer. */
int    iqcap_radio_ping(int fd, int ep_in, int ep_out, uint32_t *proto, uint32_t *words, unsigned cap);
/* Reads the running program back and compares all of it with the file. The loader reads back a few words only, over a
 * console that takes one at a time. 0, or -1 with the reason in errbuf. */
int    iqcap_radio_check_image(int fd, int ep_in, int ep_out, const char *path, char *errbuf, size_t errlen);
int    iqcap_radio_park_and_tune(int fd, int ep_in, int ep_out, uint32_t freq_mhz, int gain_db,
                                 const volatile sig_atomic_t *stop, char *errbuf, size_t errlen);
size_t iqcap_radio_build_gapless_gain_msg(void *dst, size_t cap, int db);

/* Fan and temperature lines of the log. Not used by the watchdog: no line firmware 01.00.1600 is known to write gives
 * the processor's temperature (radio_guard.h reads it from the processor's own monitor). */
int iqcap_parse_thermal_logcat_line(const char *line, int *temp_c_out, int *fan_rpm_out);
const char *iqcap_thermal_hint_cmd(void);

#ifdef __cplusplus
}
#endif
#endif /* FALCON_IQ_CAP_SAFETY_H */
