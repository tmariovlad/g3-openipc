/*
 * test_iq_cap.c — Host ASan/UBSan unit tests for falcon_iq_cap I12 safety guards.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _POSIX_C_SOURCE 200809L
#include "iq_cap_safety.h"
#include "fiq1.h"
/* Built with -I service/onboard */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int corrupt_idx; /* -1 = all valid, 0..9 = corrupt that guard word */
} mock_ctx_t;

static int mock_read_word(uint32_t addr, uint32_t *out_val, void *ctx)
{
    const mock_ctx_t *m = (const mock_ctx_t *)ctx;
    for (size_t i = 0; i < IQCAP_GUARD_COUNT; i++) {
        if (g_iqcap_fw_guards[i].addr == addr) {
            *out_val = g_iqcap_fw_guards[i].expected ^ (((int)i == m->corrupt_idx) ? 0x100u : 0u);
            return 0;
        }
    }
    return -1;
}

static void test_fw_guards_all_10(void)
{
    char err[256];
    mock_ctx_t m = { .corrupt_idx = -1 };
    assert(iqcap_verify_fw_words(mock_read_word, &m, err, sizeof(err)) == 0);

    /* Fault-inject every single one of the 10 AP+CP 01.00.1600 guard words */
    for (int i = 0; i < (int)IQCAP_GUARD_COUNT; i++) {
        m.corrupt_idx = i;
        err[0] = '\0';
        assert(iqcap_verify_fw_words(mock_read_word, &m, err, sizeof(err)) != 0);
        assert(strstr(err, "mismatch") != NULL);
    }
    printf("[PASS] all 10 01.00.1600 AP+CP firmware-word guards verified (fault injection)\n");
}

static void test_clamps_and_sizes(void)
{
    assert(iqcap_clamp_dur_ms(0) == 500u);
    assert(iqcap_clamp_dur_ms(10) == 100u);
    assert(iqcap_clamp_dur_ms(500) == 500u);
    assert(iqcap_clamp_dur_ms(99999) == 2000u);
    assert(iqcap_clamp_gain_db(-100) == -40);
    assert(iqcap_clamp_gain_db(20) == 20);
    assert(iqcap_clamp_gain_db(99) == 40);
    assert(iqcap_needed_bytes(500u) == 64ULL + 500ULL * 15360ULL * 8ULL);
    printf("[PASS] duration clamp [100..2000 ms], gain clamp [-40..40 dB], size math\n");
}

static void test_preflight_guards(void)
{
    char tmpdir[] = "/tmp/falcon_iqcap_test_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);

    char analog_dir[256], hook_path[256], out_path[256], flying[512], lock_path[512];
    snprintf(analog_dir, sizeof(analog_dir), "%s/analog", tmpdir);
    snprintf(hook_path, sizeof(hook_path), "%s/radio_hook.bin", tmpdir);
    snprintf(out_path, sizeof(out_path), "%s/cap.iq", tmpdir);
    snprintf(flying, sizeof(flying), "%s/flying", analog_dir);
    snprintf(lock_path, sizeof(lock_path), "%s/service.lock", analog_dir);
    assert(mkdir(analog_dir, 0755) == 0);

    /* Create valid dummy hook (4096 bytes) */
    int hfd = open(hook_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(hfd >= 0);
    uint8_t dummy[4096];
    memset(dummy, 0xAB, sizeof(dummy));
    assert(write(hfd, dummy, sizeof(dummy)) == (ssize_t)sizeof(dummy));
    close(hfd);

    char err[256];
    int lfd = -1;

    /* Clean preflight passes (both capture and live) */
    assert(iqcap_check_preflight(analog_dir, hook_path, out_path, 500u, &lfd, err, sizeof(err)) == 0);
    if (lfd >= 0) close(lfd);
    assert(iqcap_check_live_preflight(analog_dir, hook_path, &lfd, err, sizeof(err)) == 0);
    if (lfd >= 0) close(lfd);

    /* FILES_FLYING refusal */
    int ffd = open(flying, O_WRONLY | O_CREAT, 0644);
    assert(ffd >= 0);
    close(ffd);
    assert(iqcap_check_preflight(analog_dir, hook_path, out_path, 500u, &lfd, err, sizeof(err)) != 0);
    assert(strstr(err, "flying") != NULL);
    assert(iqcap_check_live_preflight(analog_dir, hook_path, &lfd, err, sizeof(err)) != 0);
    assert(strstr(err, "flying") != NULL);
    unlink(flying);

    /* Held service.lock refusal */
    int held = open(lock_path, O_RDWR | O_CREAT, 0644);
    assert(held >= 0);
    assert(flock(held, LOCK_EX | LOCK_NB) == 0);
    assert(iqcap_check_preflight(analog_dir, hook_path, out_path, 500u, &lfd, err, sizeof(err)) != 0);
    assert(strstr(err, "held") != NULL);
    assert(iqcap_check_live_preflight(analog_dir, hook_path, &lfd, err, sizeof(err)) != 0);
    assert(strstr(err, "held") != NULL);
    close(held);
    unlink(lock_path);

    /* No lock file yet: it is created, so two receivers never both go on without one. */
    {
        int first = -1, second = -1;
        assert(iqcap_check_live_preflight(analog_dir, hook_path, &first, err, sizeof(err)) == 0);
        assert(first >= 0 && access(lock_path, F_OK) == 0);
        assert(iqcap_check_live_preflight(analog_dir, hook_path, &second, err, sizeof(err)) != 0);
        assert(strstr(err, "held") != NULL);
        close(first);
        unlink(lock_path);
    }

    /* Missing hook refusal: real ENOENT + analog-mod-missing hint (not Permission denied). */
    unlink(hook_path);
    errno = 0;
    assert(iqcap_check_preflight(analog_dir, hook_path, out_path, 500u, &lfd, err, sizeof(err)) != 0);
    assert(errno == ENOENT);
    assert(strstr(err, "analog mod missing") != NULL);
    assert(strstr(err, "No such file or directory") != NULL);
    errno = 0;
    assert(iqcap_check_live_preflight(analog_dir, hook_path, &lfd, err, sizeof(err)) != 0);
    assert(errno == ENOENT);
    assert(strstr(err, "analog mod missing") != NULL);

    /* Relative hook resolution: <mods>/falcon/bin/falcon_rx -> <mods>/analog/assets/radio_hook.bin */
    {
        char mods[300], falcon_dir[340], bin[340], analog_dir2[340], assets[340], rel[512], rpath[512];
        snprintf(mods, sizeof mods, "%s/mods", tmpdir);
        snprintf(falcon_dir, sizeof falcon_dir, "%s/falcon", mods);
        snprintf(bin, sizeof bin, "%s/falcon/bin", mods);
        snprintf(analog_dir2, sizeof analog_dir2, "%s/analog", mods);
        snprintf(assets, sizeof assets, "%s/analog/assets", mods);
        assert(mkdir(mods, 0755) == 0);
        assert(mkdir(falcon_dir, 0755) == 0);
        assert(mkdir(bin, 0755) == 0);
        assert(mkdir(analog_dir2, 0755) == 0);
        assert(mkdir(assets, 0755) == 0);
        char exe_path[400], hook2[400];
        snprintf(exe_path, sizeof exe_path, "%s/falcon_rx", bin);
        snprintf(hook2, sizeof hook2, "%s/radio_hook.bin", assets);
        FILE *ef = fopen(exe_path, "wb");
        assert(ef != NULL);
        fclose(ef);
        int h2 = open(hook2, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        assert(h2 >= 0);
        assert(write(h2, dummy, sizeof(dummy)) == (ssize_t)sizeof(dummy));
        close(h2);
        assert(iqcap_hook_path_for_exe(exe_path, rel, sizeof(rel)) == 0);
        assert(strstr(rel, "/mods/analog/assets/radio_hook.bin") != NULL);
        assert(access(rel, R_OK) == 0);
        unsetenv("FALCON_RADIO_HOOK_PATH");
        unsetenv("FALCON_HOOK_PATH");
        assert(iqcap_resolve_hook_path(exe_path, rpath, sizeof(rpath)) == 0);
        assert(strcmp(rpath, rel) == 0);

        /* The 20 MHz stream's program lies in the mod's own assets, and no variable leads to another one. */
        char own_dir[400], own[500];
        snprintf(own_dir, sizeof own_dir, "%s/assets", falcon_dir);
        snprintf(own, sizeof own, "%s/openipc_radio_hook.bin", own_dir);
        setenv("FALCON_RADIO_HOOK_PATH", hook2, 1);
        assert(iqcap_resolve_own_hook_path(exe_path, rpath, sizeof(rpath)) != 0);
        assert(strcmp(rpath, own) == 0);
        assert(mkdir(own_dir, 0755) == 0);
        int h3 = open(own, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        assert(h3 >= 0);
        close(h3);
        assert(iqcap_resolve_own_hook_path(exe_path, rpath, sizeof(rpath)) == 0);
        assert(strcmp(rpath, own) == 0);
        assert(iqcap_resolve_own_hook_path("oipc_onboard", rpath, sizeof(rpath)) != 0);
        assert(strcmp(rpath, "/vendor/tinkerglass/current/mods/openipc/assets/openipc_radio_hook.bin") == 0);
        unsetenv("FALCON_RADIO_HOOK_PATH");
        unlink(own);
        rmdir(own_dir);
        unlink(hook2);
        unlink(exe_path);
        rmdir(assets);
        rmdir(analog_dir2);
        rmdir(bin);
        rmdir(falcon_dir);
        rmdir(mods);
    }

    /* Thermal threshold constants & parser check */
    assert(IQCAP_THERMAL_WARN_C == 75);
    assert(IQCAP_THERMAL_CUTOFF_C == 82);
    int tc = 0, rpm = 0;
    assert(iqcap_parse_thermal_logcat_line("I dji_sys: DUSS7F temp:54 fan:4200", &tc, &rpm) == 3);
    assert(tc == 54 && rpm == 4200);
    assert(iqcap_parse_thermal_logcat_line("I unrelated: temp:99 fan:9999", &tc, &rpm) == 0);
    /* What firmware 01.00.1600 is documented to log. None of it is the processor's temperature: the first is the
     * battery, in tenths. The watchdog therefore reads the processor's own monitor (radio_guard.c). */
    static const char *const real[] = {
        "I DUSS7F  : 1,10,real_soc:100,bat_on_charge:0,temperature:250,len:43",
        "I DUSS5A  : fan capture cnt[0:8]: period[0], cycle[0], duty[50], target[60], rps[120], rpm[7200]",
        "E DUSS5A  :            e3t_temperature_group, 0<-> 612,  60, 0, 0, 0",
        "E DUSS5A  :             rf_temperature_group, 0<-> 990,  60, 0, 0, 0",
    };
    for (size_t i = 0; i < sizeof real / sizeof *real; i++)
        assert((iqcap_parse_thermal_logcat_line(real[i], &tc, &rpm) & 1) == 0);

    unlink(lock_path);
    rmdir(analog_dir);
    rmdir(tmpdir);
    printf("[PASS] preflight FILES_FLYING, service.lock, hook bounds, and DUSS7F thermal parser\n");
}

static void test_gapless_gain_msg_bytes(void)
{
    /* Regression lock: these vectors intentionally freeze the current wire image so
     * future refactors cannot silently change outbound register writes. */
    static const int k_dbs[3] = {-20, 0, 31};
    static const uint32_t k_addrs[5] = {
        0x71277468u, 0x712775a4u, 0x712776e0u, 0x7127781cu, 0x71277958u
    };
    static const uint32_t k_a[5] = {
        0x0aec1900u, 0x0aec1900u, 0x0aec1900u, 0x0aec1900u, 0x0aec1900u
    };
    static const uint32_t k_b[5] = {
        0x06121e2du, 0x06121e2du, 0x06121e2du, 0x06121e28u, 0x06121e2du
    };
    static const uint32_t k_dc[8] = {
        0x7120ebd4u, 0x7120ebf0u, 0x7120ec0cu, 0x7120ec28u,
        0x7120ec44u, 0x7120ec60u, 0x7120ec7cu, 0x7120ec98u
    };
    for (int t = 0; t < 3; t++) {
        uint8_t buf[200];
        size_t n = iqcap_radio_build_gapless_gain_msg(buf, sizeof(buf), k_dbs[t]);
        assert(n == 176u); /* 24B req_t + 19 * 8B pairs */
        uint32_t hdr[6];
        memcpy(hdr, buf, 24u);
        assert(hdr[0] == 0x494a444fu && hdr[1] == 8u && hdr[2] == 19u &&
               hdr[3] == 0u && hdr[4] == 0u && hdr[5] == 0u);
        uint32_t g = (uint8_t)(int8_t)k_dbs[t];
        const uint8_t *p = buf + 24u;
        for (int i = 0; i < 5; i++) {
            uint32_t w0, v0, w1, v1;
            memcpy(&w0, p, 4u); memcpy(&v0, p + 4u, 4u); p += 8u;
            memcpy(&w1, p, 4u); memcpy(&v1, p + 4u, 4u); p += 8u;
            assert(w0 == k_addrs[i] && v0 == ((k_a[i] & 0xffffu) | (g << 16) | (g << 24)));
            assert(w1 == k_addrs[i] + 4u && v1 == ((k_b[i] & ~0xffu) | g));
        }
        for (int i = 0; i < 8; i++) {
            uint32_t wd, vd;
            memcpy(&wd, p, 4u); memcpy(&vd, p + 4u, 4u); p += 8u;
            assert(wd == k_dc[i] && vd == 0x00000100u);
        }
        uint32_t ws, vs;
        memcpy(&ws, p, 4u); memcpy(&vs, p + 4u, 4u);
        assert(ws == 0x71248f40u && vs == 1u);
    }
    printf("[PASS] gapless gain wire-message regression vectors stable (-20/0/+31 dB)\n");
}

static void test_parking(void)
{
    const uint32_t parked = 0x00040000u | IQCAP_PARK_CH, ours = 2284u + (5805u - 5470u);
    /* the firmware's own search list is there: overwrite it at once */
    assert(iqcap_park_next(0x00040a00u) == IQCAP_PARK_WRITE);
    assert(iqcap_park_next(parked) == IQCAP_PARK_CHECK);
    /* values it passes through, and one seen on other goggles that nobody has explained: never written over */
    assert(iqcap_park_next(0u) == IQCAP_PARK_WAIT);
    assert(iqcap_park_next(0x000403fcu) == IQCAP_PARK_WAIT);
    /* listening on the parking channel, or on ours when the USB link was opened again */
    assert(iqcap_park_tuned(IQCAP_PARK_CH, ours) && iqcap_park_tuned(0x00010000u | ours, ours));
    assert(!iqcap_park_tuned(2284u + (5746u - 5470u), ours));
    printf("[PASS] radio parking decisions\n");
}

/* The register that switches the power amplifiers on (0x5200c814) and its neighbours take no write from us. */
static void test_no_amplifier_writes(void)
{
    uint32_t m[64];
    const size_t n = iqcap_radio_build_gapless_gain_msg(m, sizeof m, 10);
    assert(n == 24u + 19u * 8u);
    for (size_t i = 6; i < n / 4u; i += 2) assert(m[i] < 0x5200c810u || m[i] > 0x5200c820u);
    for (size_t i = 0; i < IQCAP_BAND_COUNT; i++)
        assert(g_iqcap_band_words[i].addr < 0x5200c810u || g_iqcap_band_words[i].addr > 0x5200c820u);
    printf("[PASS] no write to the power amplifier switches\n");
}

static volatile sig_atomic_t g_ticks;
static void on_tick(int sig) { (void)sig; g_ticks++; }

/* SIGTERM reaches the guardian while it holds the radio in reset. */
static void test_hold_outlasts_signals(void)
{
    struct sigaction tick = { .sa_handler = on_tick }, was;
    const struct itimerval every = { { 0, 5000 }, { 0, 5000 } }, off = { { 0, 0 }, { 0, 0 } };
    struct timespec a, b;
    assert(sigaction(SIGALRM, &tick, &was) == 0);
    assert(setitimer(ITIMER_REAL, &every, NULL) == 0);
    clock_gettime(CLOCK_MONOTONIC, &a);
    iqcap_hold_ms(120);
    clock_gettime(CLOCK_MONOTONIC, &b);
    assert(setitimer(ITIMER_REAL, &off, NULL) == 0);
    assert(sigaction(SIGALRM, &was, NULL) == 0);
    alarm(600);
    assert(g_ticks > 0);
    assert((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec) >= 120000000LL);
}

int main(void)
{
    alarm(600);
    test_fw_guards_all_10();
    test_clamps_and_sizes();
    test_preflight_guards();
    test_gapless_gain_msg_bytes();
    test_parking();
    test_no_amplifier_writes();
    test_hold_outlasts_signals();
    printf("ALL falcon_iq_cap SAFETY TESTS PASSED\n");
    return 0;
}
