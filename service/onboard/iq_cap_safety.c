/*
 * iq_cap_safety.c — I12 01.00.1600 guard table, preflight checks, and DUSS7F/DUSS5A thermal parser.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _DEFAULT_SOURCE
#include "iq_cap_safety.h"
#include "fiq1.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

const iqcap_band_word_t g_iqcap_band_words[IQCAP_BAND_COUNT] = {
    { 0x71047078u, 0x09ea08ecu, 0x00000000u },
    { 0x71047084u, 0x0a8009ebu, 0x0adf08ecu },
    { 0x71047088u, 0x00575d3cu, 0x00537924u },
    { 0x71047090u, 0x0ab30a81u, 0x00000000u },
    { 0x710493f4u, 0x08ec0888u, 0x00000888u },
    { 0x710493f8u, 0x0a8109ebu, 0x000008ecu },
    { 0x71049408u, 0x009600ffu, 0x01f40000u },
    { 0x7104940cu, 0x02270032u, 0x02270000u },
};

const iqcap_fw_guard_t g_iqcap_fw_guards[IQCAP_GUARD_COUNT] = {
    { IQCAP_START_SLOT,         IQCAP_START_WORD,        "AP START_SLOT" },
    { 0x71047078u,              0x09ea08ecu,             "AP BAND[0]" },
    { 0x71047084u,              0x0a8009ebu,             "AP BAND[1]" },
    { 0x71047088u,              0x00575d3cu,             "AP BAND[2]" },
    { 0x71047090u,              0x0ab30a81u,             "AP BAND[3]" },
    { 0x710493f4u,              0x08ec0888u,             "AP BAND[4]" },
    { 0x710493f8u,              0x0a8109ebu,             "AP BAND[5]" },
    { 0x71049408u,              0x009600ffu,             "AP BAND[6]" },
    { 0x7104940cu,              0x02270032u,             "AP BAND[7]" },
    { IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_ORIG_WORD, "CP IDLE_PATCH" },
};

int iqcap_verify_fw_words(iqcap_read_word_cb read_cb, void *ctx, char *errbuf, size_t errlen)
{
    if (!read_cb) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "missing read_word callback");
        return -1;
    }
    for (size_t i = 0; i < IQCAP_GUARD_COUNT; i++) {
        uint32_t got = 0;
        if (read_cb(g_iqcap_fw_guards[i].addr, &got, ctx) != 0) {
            if (errbuf && errlen) {
                snprintf(errbuf, errlen, "failed reading %s (0x%08x)",
                         g_iqcap_fw_guards[i].label, g_iqcap_fw_guards[i].addr);
            }
            return -1;
        }
        if (got != g_iqcap_fw_guards[i].expected) {
            if (errbuf && errlen) {
                snprintf(errbuf, errlen,
                         "firmware mismatch at %s (0x%08x): got 0x%08x, expected 0x%08x",
                         g_iqcap_fw_guards[i].label, g_iqcap_fw_guards[i].addr,
                         got, g_iqcap_fw_guards[i].expected);
            }
            return -1;
        }
    }
    return 0;
}

void iqcap_hold_ms(int ms)
{
    struct timespec end;
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += ms / 1000;
    end.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (end.tv_nsec >= 1000000000L) {
        end.tv_sec++;
        end.tv_nsec -= 1000000000L;
    }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &end, NULL) == EINTR) { }
}

static int second_word_is(const iqcap_second_io_t *io, uint32_t addr, uint32_t want)
{
    for (int i = 0; i < 2; i++) {       /* the console loses a character now and then; a wrong word stays wrong */
        uint32_t got = 0;
        if (io->read_word(addr, &got, io->ctx) == 0 && got == want) return 1;
    }
    return 0;
}

int iqcap_load_second(const iqcap_second_io_t *io, const uint8_t *image, size_t n, iqcap_second_t *second)
{
    char *why = second->why;
    const size_t cap = sizeof(second->why);
    const size_t whole = (n + 3u) & ~(size_t)3u;
    uint32_t idle = 0;
    second->loaded = 0;
    why[0] = '\0';
    if (!image || n == 0u) {
        snprintf(why, cap, "%.120s cannot be read", second->path);
        return 0;
    }
    if (n < IQCAP_CP_HOOK_MIN_BYTES || n > IQCAP_CP_HOOK_MAX_BYTES) {
        snprintf(why, cap, IQCAP_OWN_SECOND_NAME " has %zu bytes, %u to %u fit", n, IQCAP_CP_HOOK_MIN_BYTES,
                 IQCAP_CP_HOOK_MAX_BYTES);
        return 0;
    }
    /* With our own word there the second core may be running the very place the image goes to. */
    if (!second_word_is(io, IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_ORIG_WORD)) {
        (void)io->read_word(IQCAP_CP_IDLE_PATCH_GLOB, &idle, io->ctx);
        snprintf(why, cap, "the second core's idle loop is not DJI's: 0x%08x", idle);
        return 0;
    }
    /* Not rounded up to a page, as the hook is: that would write past the free room. */
    if (io->put(IQCAP_CP_HOOK_LOAD, image, whole, io->ctx) != 0) {
        snprintf(why, cap, "sending " IQCAP_OWN_SECOND_NAME " failed");
        return IQCAP_LOAD_AGAIN;
    }
    for (size_t i = 0; i < whole; i += 4u) {
        uint32_t w;
        memcpy(&w, image + i, sizeof(w));
        if (io->stop && *io->stop) return 0;
        if (!second_word_is(io, IQCAP_CP_HOOK_LOAD + (uint32_t)i, w)) {
            snprintf(why, cap, IQCAP_OWN_SECOND_NAME " did not arrive whole: 0x%08x is wrong", IQCAP_CP_HOOK_LOAD + (uint32_t)i);
            return 0;
        }
    }
    /* A reset keeps memory: the page may still say that a second core of an earlier start is ready. Only this word: the rest
     * is the boot loader's until the radio starts, and the second core's program clears it before it says ready. */
    if (io->set_word(IQCAP_CP_CTRL, 0u, io->ctx) != 0) {
        snprintf(why, cap, "clearing the word that says the second core is ready failed");
        return IQCAP_LOAD_AGAIN;
    }
    if (!second_word_is(io, IQCAP_CP_CTRL, 0u)) {
        snprintf(why, cap, "the word that says the second core is ready is not clear");
        return 0;
    }
    if (!second_word_is(io, IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_ORIG_WORD)) {
        snprintf(why, cap, "the second core's idle loop changed");
        return IQCAP_LOAD_AGAIN;
    }
    if (io->set_word(IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_OURS, io->ctx) == 0 &&
        second_word_is(io, IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_OURS)) {
        second->loaded = 1;
        return 0;
    }
    snprintf(why, cap, "the second core's idle loop did not take its word");
    return io->set_word(IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_ORIG_WORD, io->ctx) == 0 &&
           second_word_is(io, IQCAP_CP_IDLE_PATCH_GLOB, IQCAP_CP_IDLE_ORIG_WORD) ? 0 : IQCAP_LOAD_AGAIN;
}

int iqcap_word_answer(const char *text, uint32_t addr, uint32_t *out)
{
    char at[16];
    const size_t k = strlen(text), len = (size_t)snprintf(at, sizeof(at), "0x%08x:", addr);
    if (k < 2u || memcmp(text + k - 2u, "] ", 2) != 0) return 0;
    for (const char *p = text; *p; p++) {
        if (strncasecmp(p, at, len) != 0) continue;
        const char *word = p + len + strspn(p + len, " \t");
        if (strncasecmp(word, "0x", 2) == 0) word += 2;
        const size_t digits = strspn(word, "0123456789abcdefABCDEF");
        if (digits == 0u || digits > 8u) return 0;
        *out = (uint32_t)strtoul(word, NULL, 16);
        return 1;
    }
    return 0;
}

uint32_t iqcap_clamp_dur_ms(long req_ms)
{
    if (req_ms <= 0) return IQCAP_DUR_DEFAULT_MS;
    if (req_ms < (long)IQCAP_DUR_MIN_MS) return IQCAP_DUR_MIN_MS;
    if (req_ms > (long)IQCAP_DUR_MAX_MS) return IQCAP_DUR_MAX_MS;
    return (uint32_t)req_ms;
}

int iqcap_clamp_gain_db(int req_db)
{
    if (req_db < IQCAP_GAIN_MIN_DB) return IQCAP_GAIN_MIN_DB;
    if (req_db > IQCAP_GAIN_MAX_DB) return IQCAP_GAIN_MAX_DB;
    return req_db;
}

uint64_t iqcap_needed_bytes(uint32_t dur_ms)
{
    /* 64-byte FIQ1 header + dur_ms * 15360 samples/ms * 8 B/sample (IQ8X4) */
    return (uint64_t)FIQ1_HDR_SIZE + (uint64_t)dur_ms * 15360ULL * 8ULL;
}

int iqcap_check_free_space(const char *out_path, uint64_t needed_bytes,
                           uint64_t *avail_out, char *errbuf, size_t errlen)
{
    if (!out_path || !out_path[0]) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "empty output path");
        return -1;
    }
    char dir_copy[512];
    snprintf(dir_copy, sizeof(dir_copy), "%s", out_path);
    const char *parent = dirname(dir_copy);

    struct statvfs st;
    if (statvfs(parent, &st) != 0) {
        if (errbuf && errlen) {
            snprintf(errbuf, errlen, "statvfs(%s) failed: %s", parent, strerror(errno));
        }
        return -1;
    }
    uint64_t avail = (uint64_t)st.f_bavail * (uint64_t)st.f_frsize;
    if (avail_out) *avail_out = avail;

    uint64_t req = needed_bytes + IQCAP_FREE_SLACK_BYTES;
    if (avail < req) {
        if (errbuf && errlen) {
            snprintf(errbuf, errlen,
                     "insufficient free space on %s: %llu MiB free, need %llu MiB (incl. 32 MiB slack)",
                     parent,
                     (unsigned long long)(avail / (1024ULL * 1024ULL)),
                     (unsigned long long)((req + 1024ULL * 1024ULL - 1ULL) / (1024ULL * 1024ULL)));
        }
        return -1;
    }
    return 0;
}

int iqcap_hook_path_for_exe(const char *exe_path, char *out, size_t cap)
{
    if (!exe_path || !exe_path[0] || !out || cap == 0) return -1;
    const char *slash = strrchr(exe_path, '/');
    if (!slash) return -1;
    /* Canonical form: <root>/mods/falcon/bin/falcon_rx -> <root>/mods/analog/assets/radio_hook.bin */
    const char *s1 = slash;                 /* before falcon_rx */
    const char *s2 = NULL, *s3 = NULL;
    for (const char *p = exe_path; p < s1; p++) {
        if (*p == '/') { s3 = s2; s2 = p; }
    }
    const char *base = NULL;
    if (s3 && s3 > exe_path) {
        base = s3;
    } else if (s2 && s2 > exe_path) {
        base = s2;
    }
    int n;
    if (base) {
        n = snprintf(out, cap, "%.*s/analog/assets/radio_hook.bin", (int)(base - exe_path), exe_path);
    } else {
        size_t dlen = (size_t)(slash - exe_path);
        if (dlen == 0) dlen = 1;
        n = snprintf(out, cap, "%.*s/../../analog/assets/radio_hook.bin", (int)dlen, exe_path);
    }
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

int iqcap_resolve_hook_path(const char *exe_path, char *out, size_t cap)
{
    if (!out || cap == 0) return -1;
    char cand[512];
    const char *envs[2] = { getenv("FALCON_RADIO_HOOK_PATH"), getenv("FALCON_HOOK_PATH") };
    for (int i = 0; i < 2; i++) {
        if (envs[i] && envs[i][0]) {
            snprintf(cand, sizeof(cand), "%s", envs[i]);
            if (access(cand, R_OK) == 0) { snprintf(out, cap, "%s", cand); return 0; }
            if (i == 0) snprintf(out, cap, "%s", cand);
        }
    }
    char rel[512];
    int have_rel = (iqcap_hook_path_for_exe(exe_path, rel, sizeof(rel)) == 0);
    if (have_rel) {
        if (access(rel, R_OK) == 0) { snprintf(out, cap, "%s", rel); return 0; }
        snprintf(out, cap, "%s", rel);
    }
#ifdef __ANDROID__
    if (access(IQCAP_HOOK_DEFAULT_PATH, R_OK) == 0) {
        snprintf(out, cap, "%s", IQCAP_HOOK_DEFAULT_PATH);
        return 0;
    }
    if (!have_rel) snprintf(out, cap, "%s", IQCAP_HOOK_DEFAULT_PATH);
#else
    const char *fallbacks[2] = { IQCAP_HOOK_DEFAULT_PATH, "/data/local/tmp/radio_hook.bin" };
    for (int i = 0; i < 2; i++) {
        if (access(fallbacks[i], R_OK) == 0) { snprintf(out, cap, "%s", fallbacks[i]); return 0; }
        if (i == 0 && !have_rel) snprintf(out, cap, "%s", fallbacks[0]);
    }
#endif
    return -1;
}

int iqcap_resolve_own_hook_path(const char *exe_path, char *out, size_t cap)
{
    if (!out || cap == 0) return -1;
    int have_rel = 0;
    const char *name = exe_path ? strrchr(exe_path, '/') : NULL;
    const char *bin = NULL;     /* the slash before the program's directory */
    for (const char *p = exe_path; name && p < name; p++) {
        if (*p == '/') bin = p;
    }
    if (bin) {
        const int n = snprintf(out, cap, "%.*s/assets/" IQCAP_OWN_HOOK_NAME, (int)(bin - exe_path), exe_path);
        have_rel = n > 0 && (size_t)n < cap;
        if (have_rel && access(out, R_OK) == 0) return 0;
    }
    const int there = access(IQCAP_OWN_HOOK_DEFAULT_PATH, R_OK) == 0;
    if (there || !have_rel) snprintf(out, cap, "%s", IQCAP_OWN_HOOK_DEFAULT_PATH);
    return there ? 0 : -1;
}

int iqcap_check_live_preflight(const char *analog_dir, const char *hook_path,
                               int *out_lock_fd, char *errbuf, size_t errlen)
{
    if (out_lock_fd) *out_lock_fd = -1;
    if (!analog_dir || !hook_path) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "invalid preflight argument");
        return -1;
    }

    char flying[512];
    snprintf(flying, sizeof(flying), "%s/%s", analog_dir, IQCAP_FILES_FLYING);
    if (access(flying, F_OK) == 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "refusing capture: %s exists (O4 aircraft armed)", flying);
        return -1;
    }

    /* Check analog service.lock (non-blocking exclusive lock). */
    char lock_path[512];
    snprintf(lock_path, sizeof(lock_path), "%s/%s", analog_dir, IQCAP_SERVICE_LOCK);
    int lfd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lfd >= 0) {
        /* Who only looks whether a service runs holds the lock for a moment too. */
        int busy = flock(lfd, LOCK_EX | LOCK_NB);
        for (int i = 0; busy != 0 && i < 20; i++) {
            usleep(10000);
            busy = flock(lfd, LOCK_EX | LOCK_NB);
        }
        if (busy != 0) {
            close(lfd);
            if (errbuf && errlen) {
                snprintf(errbuf, errlen, "refusing capture: analog %s is held", lock_path);
            }
            return -1;
        }
    } else {
        if (errbuf && errlen) {
            snprintf(errbuf, errlen, "cannot create %s: %s%s", lock_path, strerror(errno),
                     errno == ENOENT ? " -- the Analog FPV mod has never run" : "");
        }
        return -1;
    }

    /* Verify unmodified radio_hook.bin exists and is within valid I12 bounds. */
    struct stat hst;
    if (stat(hook_path, &hst) != 0) {
        int e = errno ? errno : ENOENT;
        if (lfd >= 0) close(lfd);
        if (errbuf && errlen) {
            if (e == ENOENT) {
                snprintf(errbuf, errlen,
                         "analog mod missing: hook not found: %s (No such file or directory)",
                         hook_path);
            } else {
                snprintf(errbuf, errlen, "cannot inspect hook %s: %s", hook_path, strerror(e));
            }
        }
        errno = e;
        return -1;
    }
    if (!S_ISREG(hst.st_mode)) {
        if (lfd >= 0) close(lfd);
        if (errbuf && errlen) snprintf(errbuf, errlen, "hook is not a regular file: %s", hook_path);
        errno = EINVAL;
        return -1;
    }
    if (access(hook_path, R_OK) != 0) {
        int e = errno ? errno : EACCES;
        if (lfd >= 0) close(lfd);
        if (errbuf && errlen) {
            snprintf(errbuf, errlen, "hook unreadable: %s (%s)%s", hook_path, strerror(e),
                     e == ENOENT ? " -- analog mod missing" : "");
        }
        errno = e;
        return -1;
    }
    if ((uint64_t)hst.st_size < IQCAP_HOOK_MIN_BYTES || (uint64_t)hst.st_size > IQCAP_HOOK_MAX_BYTES) {
        if (lfd >= 0) close(lfd);
        if (errbuf && errlen) {
            snprintf(errbuf, errlen, "hook size out of bounds (%lld B): %s",
                     (long long)hst.st_size, hook_path);
        }
        return -1;
    }

    if (out_lock_fd) {
        *out_lock_fd = lfd;
    } else if (lfd >= 0) {
        close(lfd);
    }
    return 0;
}

int iqcap_check_preflight(const char *analog_dir, const char *hook_path,
                          const char *out_path, uint32_t dur_ms,
                          int *out_lock_fd, char *errbuf, size_t errlen)
{
    if (out_lock_fd) *out_lock_fd = -1;
    if (!out_path) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "invalid preflight argument");
        return -1;
    }
    int lfd = -1;
    if (iqcap_check_live_preflight(analog_dir, hook_path, &lfd, errbuf, errlen) != 0) {
        return -1;
    }

    uint64_t needed = iqcap_needed_bytes(dur_ms);
    if (iqcap_check_free_space(out_path, needed, NULL, errbuf, errlen) != 0) {
        if (lfd >= 0) close(lfd);
        return -1;
    }

    if (out_lock_fd) {
        *out_lock_fd = lfd;
    } else if (lfd >= 0) {
        close(lfd);
    }
    return 0;
}

iqcap_park_action_t iqcap_park_next(uint32_t scan)
{
    if (scan == 0x00040a00u) return IQCAP_PARK_WRITE;
    return scan == (0x00040000u | IQCAP_PARK_CH) ? IQCAP_PARK_CHECK : IQCAP_PARK_WAIT;
}

int iqcap_park_tuned(uint32_t tuned, uint32_t ours)
{
    return (tuned & 0xffffu) == IQCAP_PARK_CH || (tuned & 0xffffu) == ours;
}

/* Parses Goggles 3 dji_sys logcat lines (DUSS7F / DUSS5A) for SoC temp (C) & fan RPM.
 * Returns bitmask: bit0 = temp parsed, bit1 = fan rpm parsed. */
int iqcap_parse_thermal_logcat_line(const char *line, int *temp_c_out, int *fan_rpm_out)
{
    if (!line) return 0;
    if (!strstr(line, "DUSS7F") && !strstr(line, "DUSS5A")) return 0;
    int got = 0;
    const char *p = NULL;
    if (temp_c_out && ((p = strstr(line, "temp:")) != NULL || (p = strstr(line, "temp=")) != NULL)) {
        *temp_c_out = (int)strtol(p + 5, NULL, 10);
        got |= 1;
    }
    if (fan_rpm_out && ((p = strstr(line, "fan:")) != NULL || (p = strstr(line, "fan=")) != NULL ||
                        (p = strstr(line, "rpm:")) != NULL || (p = strstr(line, "rpm=")) != NULL)) {
        *fan_rpm_out = (int)strtol(p + 4, NULL, 10);
        got |= 2;
    }
    return got;
}

const char *iqcap_thermal_hint_cmd(void)
{
    return "logcat -d | grep -E 'DUSS7F|DUSS5A' | tail -n 20";
}

/* Verbatim gapless gain message from mods/analog/view/radio.c (01.00.1600, unmodified
 * radio_hook.bin): CMD_WRITE (8), 19 address/value pairs (10 gain + 8 DC + SEARCH_STATE=1). */
size_t iqcap_radio_build_gapless_gain_msg(void *dst, size_t cap, int db)
{
    static const struct { uint32_t addr, a, b; } k_gain[5] = {
        { 0x71277468u, 0x0aec1900u, 0x06121e2du },
        { 0x712775a4u, 0x0aec1900u, 0x06121e2du },
        { 0x712776e0u, 0x0aec1900u, 0x06121e2du },
        { 0x7127781cu, 0x0aec1900u, 0x06121e28u },
        { 0x71277958u, 0x0aec1900u, 0x06121e2du },
    };
    static const uint32_t k_dc[8] = {
        0x7120ebd4u, 0x7120ebf0u, 0x7120ec0cu, 0x7120ec28u,
        0x7120ec44u, 0x7120ec60u, 0x7120ec7cu, 0x7120ec98u,
    };
    struct { uint32_t magic, cmd, a[4]; uint32_t w[19][2]; } m;
    if (!dst || cap < sizeof(m)) return 0;
    int clamped = iqcap_clamp_gain_db(db);
    uint32_t g = (uint8_t)(int8_t)clamped;
    unsigned n = 0;
    for (int i = 0; i < 5; i++) {
        m.w[n][0] = k_gain[i].addr;      m.w[n++][1] = (k_gain[i].a & 0xffffu) | (g << 16) | (g << 24);
        m.w[n][0] = k_gain[i].addr + 4u; m.w[n++][1] = (k_gain[i].b & ~0xffu) | g;
    }
    for (int i = 0; i < 8; i++) {
        m.w[n][0] = k_dc[i]; m.w[n++][1] = 0x00000100u; /* DC_TRACK */
    }
    m.w[n][0] = 0x71248f40u; m.w[n++][1] = 1u;          /* SEARCH_STATE = 1 */
    m.magic = 0x494a444fu;                              /* ODJI */
    m.cmd = 8u;                                         /* CMD_WRITE */
    m.a[0] = n; m.a[1] = 0u; m.a[2] = 0u; m.a[3] = 0u;
    memcpy(dst, &m, sizeof(m));
    return sizeof(m);
}
