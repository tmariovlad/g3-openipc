/*
 * test_radio_guard.c -- host tests of service/onboard/radio_guard.c. The radio is lines in a file.
 *
 * With OIPC_FAKE_RADIO_LOG set the program is a stand-in for oipc_onboard, started by the real oipc_session.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "radio_guard.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) \
    do { \
        if (!(c)) { \
            fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #c); \
            exit(1); \
        } \
    } while (0)

static char g_dir[200], g_run_root[256], g_run[256], g_analog[256], g_soc[256], g_log[256];
static int g_put_back_ms, g_fail_put_back, g_fail_back, g_slow_kill_ms;
static pid_t g_receiver;

/* A killed process that is inside a system call ends only after it. */
int __real_kill(pid_t pid, int sig);
int __wrap_kill(pid_t pid, int sig)
{
    if (g_slow_kill_ms == 0 || sig != SIGKILL) return __real_kill(pid, sig);
    if (fork() != 0) return 0;
    usleep((useconds_t)g_slow_kill_ms * 1000u);
    _exit(__real_kill(pid, sig));
}

static void put(const char *dir, const char *name, const char *text)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "w");
    CHECK(f != NULL);
    fputs(text, f);
    fclose(f);
}

static int there(const char *dir, const char *name)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return access(p, F_OK) == 0;
}

static void gone(const char *dir, const char *name)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    (void)unlink(p);
}

static void event(const char *what)
{
    const char *path = getenv("OIPC_FAKE_RADIO_LOG");
    char b[64];
    const int n = snprintf(b, sizeof b, "%s\n", what);
    const int fd = open(path ? path : g_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    CHECK(fd >= 0 && write(fd, b, (size_t)n) == n);
    close(fd);
}

static const char *events(void)
{
    static char b[2048];
    const int fd = open(g_log, O_RDONLY | O_CLOEXEC);
    const ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = 0;
    return b;
}

static int put_back(void *ctx, int attempt)
{
    (void)ctx;
    (void)attempt;
    event(g_receiver && getppid() == g_receiver ? "restore beside the receiver" : "restore begins");
    usleep((useconds_t)g_put_back_ms * 1000u);
    if (g_fail_put_back > 0) {
        g_fail_put_back--;
        event("restore failed");
        return -1;
    }
    return 0;
}

static int is_back(void *ctx)
{
    (void)ctx;
    if (g_fail_back > 0) {
        g_fail_back--;
        event("no answer");
        return 0;
    }
    event("restore ends");
    return 1;
}

static void resume(void *ctx)
{
    (void)ctx;
    event("service on");
}

static oipc_radio_ops g_ops = { put_back, is_back, resume, NULL, 0, 0 };

static int analog_lock(void)
{
    char p[600];
    snprintf(p, sizeof p, "%s/service.lock", g_analog);
    const int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    CHECK(fd >= 0);
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
    close(fd);
    return -1;
}

static int wait_free(int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        const int fd = analog_lock();
        if (fd >= 0) { close(fd); return 1; }
        usleep(10000);
    }
    return 0;
}

static void fresh(void)
{
    (void)unlink(g_log);
    gone(g_analog, "radio");
    gone(g_analog, "flying");
    g_put_back_ms = 50;
    g_fail_put_back = g_fail_back = g_slow_kill_ms = 0;
    g_receiver = 0;
    g_ops.load_ms = g_ops.alive_ms = 0;
}

/* a receiver: claims the radio, "loads" it, tells through the pipe, then waits for a signal or does what `how` says */
enum { UNTIL_KILLED, END, HANG };
static pid_t receiver(int how)
{
    int p[2];
    CHECK(pipe(p) == 0);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        oipc_radio r;
        char err[200] = "";
        close(p[0]);
        oipc_radio_init(&r);
        if (oipc_radio_claim(&r, g_run, g_run_root, 10000, NULL, err, sizeof err) != 0) _exit(3);
        if (oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) != 0) _exit(4);
        event("load");
        oipc_radio_alive(&r);
        CHECK(fcntl(p[1], F_SETFD, FD_CLOEXEC) == 0 && write(p[1], "r", 1) == 1);
        close(p[1]);
        if (how == END) { oipc_radio_end(&r); _exit(0); }
        for (;;) {
            if (how != HANG) oipc_radio_alive(&r);
            usleep(20000);
        }
    }
    char c;
    close(p[1]);
    CHECK(read(p[0], &c, 1) == 1);
    close(p[0]);
    return pid;
}

static void test_soc(void)
{
    int t[OIPC_SOC_SENSORS];
    char name[16], text[16];
    CHECK(oipc_soc_read("/nonexistent", t) == 0);
    put(g_soc, "start", "1\n");
    CHECK(oipc_soc_read(g_soc, t) == 0);
    for (int i = 0; i < 8; i++) {
        snprintf(name, sizeof name, "temp%d", i);
        snprintf(text, sizeof text, "%d\n", 49000 + i * 500);
        put(g_soc, name, text);
    }
    CHECK(oipc_soc_read(g_soc, t) == 8 && t[0] == 49000 && t[7] == 52500);

    oipc_heat_watch w;
    oipc_heat_init(&w, g_soc, 75, 82, 0);
    CHECK(oipc_heat_step(&w, 5000) == OIPC_HEAT_OK && w.c == 52);
    /* the hottest sensor counts, and one reading alone does not stop anything */
    put(g_soc, "temp3", "76000\n");
    CHECK(oipc_heat_step(&w, 10000) == OIPC_HEAT_WARM && w.c == 76);
    put(g_soc, "temp3", "82000\n");
    CHECK(oipc_heat_step(&w, 15000) == OIPC_HEAT_WARM);
    put(g_soc, "temp3", "82100\n");
    CHECK(oipc_heat_step(&w, 20000) == OIPC_HEAT_HOT);
    put(g_soc, "temp3", "51000\n");
    CHECK(oipc_heat_step(&w, 25000) == OIPC_HEAT_OK);

    /* a stopped monitor keeps its last values */
    put(g_soc, "start", "0\n");
    CHECK(oipc_soc_read(g_soc, t) == 0);
    CHECK(oipc_heat_step(&w, 30000) == OIPC_HEAT_OK);
    CHECK(oipc_heat_step(&w, 25000 + OIPC_HEAT_BLIND_MS) == OIPC_HEAT_UNKNOWN);
    put(g_soc, "start", "1\n");
    put(g_soc, "temp3", "51500\n");
    CHECK(oipc_heat_step(&w, 45000) == OIPC_HEAT_OK);

    /* running, but nothing changes any more */
    CHECK(oipc_heat_step(&w, 45000 + OIPC_HEAT_STUCK_MS - 1) == OIPC_HEAT_OK);
    CHECK(oipc_heat_step(&w, 45000 + OIPC_HEAT_STUCK_MS) == OIPC_HEAT_UNKNOWN);
    put(g_soc, "temp0", "49100\n");
    CHECK(oipc_heat_step(&w, 120000) == OIPC_HEAT_OK);

    /* not a temperature */
    for (int i = 0; i < 8; i++) {
        snprintf(name, sizeof name, "temp%d", i);
        put(g_soc, name, i ? "0\n" : "-273000\n");
    }
    CHECK(oipc_soc_read(g_soc, t) == 0);
}

static void test_aircraft(void)
{
    char dir[600], text[200], stat[512];
    fresh();
    CHECK(oipc_aircraft_state(g_analog, g_run_root) == OIPC_AIRCRAFT_UNKNOWN);
    snprintf(dir, sizeof dir, "%s/analog", g_run_root);
    CHECK(mkdir(dir, 0755) == 0);
    snprintf(text, sizeof text, "pid=%d\ntitle=Off\n", (int)getpid());
    put(dir, "status", text);
    CHECK(oipc_aircraft_state(g_analog, g_run_root) == OIPC_AIRCRAFT_NONE);
    put(g_analog, "flying", "");
    CHECK(oipc_aircraft_state(g_analog, g_run_root) == OIPC_AIRCRAFT_ARMED);
    gone(g_analog, "flying");

    /* the start time tells a later process with the same number apart */
    const int fd = open("/proc/self/stat", O_RDONLY);
    const ssize_t n = read(fd, stat, sizeof stat - 1);
    close(fd);
    CHECK(n > 0);
    stat[n] = 0;
    const char *p = strrchr(stat, ')') + 2;
    for (int f = 3; f < 22; f++) p = strchr(p, ' ') + 1;
    const unsigned long long start = strtoull(p, NULL, 10);
    snprintf(text, sizeof text, "pid=%d\nstart=%llu\n", (int)getpid(), start);
    put(dir, "status", text);
    CHECK(oipc_aircraft_state(g_analog, g_run_root) == OIPC_AIRCRAFT_NONE);
    snprintf(text, sizeof text, "pid=%d\nstart=%llu\n", (int)getpid(), start + 1);
    put(dir, "status", text);
    CHECK(oipc_aircraft_state(g_analog, g_run_root) == OIPC_AIRCRAFT_UNKNOWN);
    put(dir, "status", "title=Off\n");
    CHECK(oipc_aircraft_state(g_analog, g_run_root) == OIPC_AIRCRAFT_UNKNOWN);

    CHECK(!oipc_gfsk_may_stop(59999) && oipc_gfsk_may_stop(60000));
}

static void test_claim(void)
{
    oipc_radio r;
    char err[200] = "", dir[600], lock[700];
    fresh();
    static const char *const others[] = { "open_ofdm", "twotoz_analog", "fpvos", "walksnail" };
    for (size_t i = 0; i < sizeof others / sizeof *others; i++) {
        snprintf(dir, sizeof dir, "%s/%s", g_run_root, others[i]);
        CHECK(mkdir(dir, 0755) == 0);
        snprintf(lock, sizeof lock, "%s/view.lock", dir);
        const int fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        CHECK(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0);
        oipc_radio_init(&r);
        err[0] = 0;
        CHECK(oipc_radio_claim(&r, g_run, g_run_root, 100, NULL, err, sizeof err) != 0);
        CHECK(strstr(err, "has the radio") != NULL);
        close(fd);
    }
    oipc_radio_init(&r);
    CHECK(oipc_radio_claim(&r, g_run, g_run_root, 100, NULL, err, sizeof err) == 0);
    CHECK(there(g_run, "radio.lock"));

    /* a second one waits, but not for longer than told and not after a stop */
    oipc_radio second;
    oipc_radio_init(&second);
    CHECK(oipc_radio_claim(&second, g_run, g_run_root, 100, NULL, err, sizeof err) != 0);
    volatile sig_atomic_t stop = 1;
    const time_t t0 = time(NULL);
    CHECK(oipc_radio_claim(&second, g_run, g_run_root, 60000, &stop, err, sizeof err) != 0);
    CHECK(time(NULL) - t0 < 5);
    /* nothing was touched: the lock is free at once and nobody restores */
    oipc_radio_end(&r);
    CHECK(oipc_radio_claim(&second, g_run, g_run_root, 100, NULL, err, sizeof err) == 0);
    oipc_radio_end(&second);
    CHECK(events()[0] == 0);
    oipc_radio_init(&r);
    CHECK(oipc_radio_claim(&r, "/nonexistent/dir", g_run_root, 100, NULL, err, sizeof err) != 0);
}

static void test_end(void)
{
    int st;
    fresh();
    const pid_t a = receiver(END);
    CHECK(waitpid(a, &st, 0) == a && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(wait_free(5000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore ends\n") == 0);
    CHECK(!there(g_analog, "radio"));
}

/* the next receiver starts while the killed one's radio is being put back */
static void test_killed_then_next(void)
{
    int st;
    fresh();
    g_put_back_ms = 700;
    const pid_t a = receiver(UNTIL_KILLED);
    CHECK(there(g_analog, "radio"));
    CHECK(kill(a, SIGKILL) == 0 && waitpid(a, &st, 0) == a);
    const pid_t b = receiver(END);
    CHECK(waitpid(b, &st, 0) == b && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(wait_free(5000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore ends\nload\nrestore begins\nrestore ends\n") == 0);
}

static void test_failed_restore(void)
{
    int st;
    fresh();
    g_fail_put_back = 1;
    pid_t a = receiver(END);
    CHECK(waitpid(a, &st, 0) == a && wait_free(5000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore failed\nrestore begins\nrestore ends\n") == 0);
    CHECK(!there(g_analog, "radio"));

    fresh();
    g_fail_put_back = 1;
    g_fail_back = 1;
    a = receiver(END);
    CHECK(waitpid(a, &st, 0) == a && wait_free(5000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore failed\nrestore begins\nno answer\n") == 0);
    CHECK(there(g_analog, "radio"));
    char mark[80] = "", boot[80] = "";
    char p[600];
    snprintf(p, sizeof p, "%s/radio", g_analog);
    FILE *f = fopen(p, "r");
    CHECK(f && fgets(mark, sizeof mark, f));
    fclose(f);
    f = fopen("/proc/sys/kernel/random/boot_id", "r");
    CHECK(f && fgets(boot, sizeof boot, f));
    fclose(f);
    CHECK(strcmp(mark, boot) == 0);
}

static void test_hang(void)
{
    int st;
    fresh();
    g_ops.alive_ms = 400;
    const pid_t a = receiver(HANG);
    CHECK(waitpid(a, &st, 0) == a && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CHECK(wait_free(5000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore ends\n") == 0);
}

/* tinkerglass asks every program of the mod to stop, the guardian too, and kills them 3 s later */
static void test_guardian_told_to_stop(void)
{
    int st;
    fresh();
    int p[2];
    CHECK(pipe(p) == 0);
    const pid_t a = fork();
    if (a == 0) {
        oipc_radio r;
        char err[200];
        oipc_radio_init(&r);
        CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
        CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
        event("load");
        CHECK(write(p[1], &r.guardian, sizeof r.guardian) == (ssize_t)sizeof r.guardian);
        for (;;) pause(); /* in the middle of a load that does not look at signals */
    }
    pid_t guardian = 0;
    CHECK(read(p[0], &guardian, sizeof guardian) == (ssize_t)sizeof guardian && guardian > 1);
    close(p[0]);
    close(p[1]);
    CHECK(kill(guardian, SIGTERM) == 0);
    CHECK(waitpid(a, &st, 0) == a && WIFSIGNALED(st));
    CHECK(wait_free(2000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore ends\n") == 0);
}

static void test_guardian_killed(void)
{
    int st;
    fresh();
    const pid_t a = fork();
    if (a == 0) {
        oipc_radio r;
        char err[200];
        signal(SIGPIPE, SIG_IGN);
        oipc_radio_init(&r);
        CHECK(oipc_radio_alive(&r) != 0);
        CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
        CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
        CHECK(oipc_radio_alive(&r) == 0);
        CHECK(kill(r.guardian, SIGKILL) == 0 && waitpid(r.guardian, NULL, 0) == r.guardian);
        _exit(oipc_radio_alive(&r) != 0 ? 0 : 1);
    }
    CHECK(waitpid(a, &st, 0) == a && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(there(g_analog, "radio"));
}

/* A guardian that lost its pipe but still runs could restore as well: it ends before the receiver touches the radio. */
static void test_end_with_a_lost_pipe(void)
{
    int st;
    fresh();
    const pid_t a = fork();
    if (a == 0) {
        oipc_radio r;
        char err[200];
        int q[2];
        signal(SIGPIPE, SIG_IGN);
        oipc_radio_init(&r);
        CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
        CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
        event("load");
        CHECK(pipe(q) == 0 && close(q[0]) == 0);
        r.pipe_fd = q[1];                       /* its own pipe stays open, so the guardian notices nothing */
        CHECK(oipc_radio_guarded(&r) != 0 && kill(r.guardian, 0) == 0);
        oipc_radio_end(&r);
        CHECK(waitpid(r.guardian, NULL, WNOHANG) < 0);
        CHECK(strcmp(events(), "load\nrestore begins\nrestore ends\n") == 0);
        _exit(0);
    }
    CHECK(waitpid(a, &st, 0) == a && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(wait_free(2000));
    CHECK(strcmp(events(), "load\nrestore begins\nrestore ends\n") == 0);
}

/* The guardian alone was killed: the receiver sees it, puts the radio back itself and keeps the locks until then. */
static void test_end_without_guardian(void)
{
    int st;
    for (int fails = 0; fails < 2; fails++) {
        fresh();
        g_put_back_ms = 400;
        g_fail_put_back = fails;
        int p[2];
        CHECK(pipe(p) == 0);
        const pid_t a = fork();
        if (a == 0) {
            oipc_radio r;
            char err[200];
            signal(SIGPIPE, SIG_IGN);
            oipc_radio_init(&r);
            CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
            CHECK(oipc_radio_guarded(&r) != 0);
            CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
            CHECK(oipc_radio_guarded(&r) == 0);
            event("load");
            CHECK(kill(r.guardian, SIGKILL) == 0);
            for (int i = 0; i < 200 && oipc_radio_guarded(&r) == 0; i++) usleep(5000);
            CHECK(oipc_radio_guarded(&r) != 0);
            CHECK(write(p[1], "r", 1) == 1);
            oipc_radio_end(&r);
            CHECK(waitpid(r.guardian, NULL, WNOHANG) < 0);  /* it was dead before the radio was touched */
            _exit(0);
        }
        char c;
        CHECK(read(p[0], &c, 1) == 1);
        close(p[0]);
        close(p[1]);
        const pid_t b = receiver(END);
        CHECK(waitpid(a, &st, 0) == a && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK(waitpid(b, &st, 0) == b && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK(wait_free(5000));
        CHECK(strcmp(events(), fails ? "load\nrestore begins\nrestore failed\nrestore begins\nrestore ends\nload\n"
                                       "restore begins\nrestore failed\nrestore begins\nrestore ends\n"
                                     : "load\nrestore begins\nrestore ends\nload\nrestore begins\nrestore ends\n") == 0);
        CHECK(!there(g_analog, "radio"));
    }
}

/* Asking whether the guardian lives is no sign of life: a load that takes too long still ends. */
static void test_guarded_is_no_sign_of_life(void)
{
    int st;
    fresh();
    g_ops.load_ms = 400;
    const pid_t a = fork();
    if (a == 0) {
        oipc_radio r;
        char err[200];
        oipc_radio_init(&r);
        CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
        CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
        for (int i = 0; i < 250; i++) {
            CHECK(oipc_radio_guarded(&r) == 0);
            usleep(20000);
        }
        _exit(0);
    }
    CHECK(waitpid(a, &st, 0) == a && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CHECK(wait_free(5000));
}

/* An aircraft was armed before the radio was reset: only DJI's service starts again. Also when tinkerglass stops the
 * guardian, and when the guardian was killed. */
static void test_untouched(void)
{
    enum { ENDS, GUARDIAN_TOLD, GUARDIAN_KILLED };
    for (int how = ENDS; how <= GUARDIAN_KILLED; how++) {
        int st;
        fresh();
        const pid_t a = fork();
        if (a == 0) {
            oipc_radio r;
            char err[200];
            signal(SIGPIPE, SIG_IGN);
            oipc_radio_init(&r);
            CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
            CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
            if (how == GUARDIAN_KILLED) {
                CHECK(kill(r.guardian, SIGKILL) == 0);
                for (int i = 0; i < 200 && oipc_radio_guarded(&r) == 0; i++) usleep(5000);
            }
            if (how == GUARDIAN_TOLD) CHECK(kill(r.guardian, SIGSTOP) == 0);
            oipc_radio_untouched(&r);
            if (how == GUARDIAN_TOLD) {
                CHECK(kill(r.guardian, SIGTERM) == 0 && kill(r.guardian, SIGCONT) == 0);
                for (;;) pause();
            }
            oipc_radio_end(&r);
            _exit(0);
        }
        CHECK(waitpid(a, &st, 0) == a && (how == GUARDIAN_TOLD ? WIFSIGNALED(st) : WIFEXITED(st) && WEXITSTATUS(st) == 0));
        CHECK(wait_free(5000));
        CHECK(strcmp(events(), "service on\n") == 0);
        CHECK(!there(g_analog, "radio"));
    }
}

/* The guardian kills a receiver that hangs, and touches the radio only once it is gone. */
static void test_receiver_ends_late(void)
{
    int st;
    fresh();
    g_ops.load_ms = 200;
    g_slow_kill_ms = 300;
    const pid_t a = fork();
    if (a == 0) {
        oipc_radio r;
        char err[200];
        g_receiver = getpid();
        oipc_radio_init(&r);
        CHECK(oipc_radio_claim(&r, g_run, g_run_root, 1000, NULL, err, sizeof err) == 0);
        CHECK(oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) == 0);
        for (;;) pause();
    }
    CHECK(waitpid(a, &st, 0) == a && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    CHECK(wait_free(5000));
    CHECK(strcmp(events(), "restore begins\nrestore ends\n") == 0);
}

static volatile sig_atomic_t g_stop;
static void on_term(int sig) { (void)sig; g_stop = 1; }

static int fake_onboard(void)
{
    oipc_radio r;
    char err[200] = "";
    signal(SIGTERM, on_term);
    snprintf(g_run, sizeof g_run, "%s", getenv("TG_RUN_DIR"));
    snprintf(g_run_root, sizeof g_run_root, "%s", getenv("TG_RUN_ROOT"));
    snprintf(g_analog, sizeof g_analog, "%s", getenv("OIPC_FAKE_ANALOG_DIR"));
    g_put_back_ms = 3000;
    oipc_radio_init(&r);
    if (oipc_radio_claim(&r, g_run, g_run_root, 20000, &g_stop, err, sizeof err) != 0 ||
        oipc_radio_begin(&r, g_analog, analog_lock(), &g_ops, err, sizeof err) != 0) {
        fprintf(stderr, "fake onboard: %s\n", err);
        return 1;
    }
    event("load");
    while (!g_stop) {
        oipc_radio_alive(&r);
        usleep(20000);
    }
    oipc_radio_end(&r);
    return 0;
}

int main(void)
{
    if (getenv("OIPC_FAKE_RADIO_LOG")) return fake_onboard();
    char tmp[] = "/tmp/oipc_guard_XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    snprintf(g_dir, sizeof g_dir, "%s", tmp);
    snprintf(g_run_root, sizeof g_run_root, "%s/run", g_dir);
    snprintf(g_run, sizeof g_run, "%s/run/openipc", g_dir);
    snprintf(g_analog, sizeof g_analog, "%s/analog", g_dir);
    snprintf(g_soc, sizeof g_soc, "%s/soc", g_dir);
    snprintf(g_log, sizeof g_log, "%s/events", g_dir);
    CHECK(mkdir(g_run_root, 0755) == 0 && mkdir(g_run, 0755) == 0 && mkdir(g_analog, 0755) == 0 && mkdir(g_soc, 0755) == 0);
    test_soc();
    test_aircraft();
    test_claim();
    test_end();
    test_killed_then_next();
    test_failed_restore();
    test_hang();
    test_guardian_told_to_stop();
    test_guardian_killed();
    test_end_without_guardian();
    test_end_with_a_lost_pipe();
    test_guarded_is_no_sign_of_life();
    test_receiver_ends_late();
    test_untouched();
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_dir);
    CHECK(system(cmd) == 0);
    printf("test_radio_guard: ok\n");
    return 0;
}
