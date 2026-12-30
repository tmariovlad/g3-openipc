/*
 * radio_guard.c -- see radio_guard.h.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "radio_guard.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOCK_FILE     "radio.lock"
#define MARKER_FILE   "radio"
#define FLYING_FILE   "flying"
#define BOOT_ID       "/proc/sys/kernel/random/boot_id"
#define POLL_MS       100
#define RESTORE_TRIES 2
#define GONE_MS       1000 /* a killed process ends within this time, or hangs in the kernel */

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int read_text(const char *path, char *out, size_t cap)
{
    const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    const ssize_t n = read(fd, out, cap - 1);
    close(fd);
    out[n > 0 ? n : 0] = 0;
    return n > 0 ? 0 : -1;
}

/* ---- temperature ---- */

int oipc_soc_read(const char *dir, int milli[OIPC_SOC_SENSORS])
{
    char path[300], b[32];
    int n = 0;
    snprintf(path, sizeof path, "%s/start", dir);
    if (read_text(path, b, sizeof b) != 0 || atoi(b) == 0) return 0;
    for (int i = 0; i < OIPC_SOC_SENSORS; i++) {
        snprintf(path, sizeof path, "%s/temp%d", dir, i);
        if (read_text(path, b, sizeof b) != 0) break;
        const int v = atoi(b);
        if (v > 0 && v < 150000) milli[n++] = v;
    }
    return n;
}

void oipc_heat_init(oipc_heat_watch *w, const char *dir, int warm_c, int hot_c, int64_t now_ms)
{
    memset(w, 0, sizeof *w);
    w->dir = dir;
    w->warm_c = warm_c;
    w->hot_c = hot_c;
    w->good_ms = w->changed_ms = now_ms;
}

oipc_heat oipc_heat_step(oipc_heat_watch *w, int64_t now_ms)
{
    int t[OIPC_SOC_SENSORS], top = 0;
    const int n = oipc_soc_read(w->dir, t);
    if (n == 0) return now_ms - w->good_ms >= OIPC_HEAT_BLIND_MS ? OIPC_HEAT_UNKNOWN : OIPC_HEAT_OK;
    w->good_ms = now_ms;
    if (n != w->n || memcmp(t, w->milli, (size_t)n * sizeof t[0]) != 0) {
        memcpy(w->milli, t, (size_t)n * sizeof t[0]);
        w->n = n;
        w->changed_ms = now_ms;
    }
    for (int i = 0; i < n; i++) if (t[i] > top) top = t[i];
    w->c = top / 1000;
    if (w->c >= w->hot_c) {
        if (++w->hot_seen >= 2) return OIPC_HEAT_HOT;
    } else {
        w->hot_seen = 0;
    }
    if (now_ms - w->changed_ms >= OIPC_HEAT_STUCK_MS) return OIPC_HEAT_UNKNOWN;
    return w->c >= w->warm_c ? OIPC_HEAT_WARM : OIPC_HEAT_OK;
}

/* ---- aircraft ---- */

static unsigned long long number_after(const char *text, const char *key)
{
    const size_t k = strlen(key);
    for (const char *p = text; p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (strncmp(p, key, k) == 0) return strtoull(p + k, NULL, 10);
    return 0;
}

/* The writer's own lines in a tinkerglass status file: pid= and the start time of /proc/<pid>/stat. */
static int writer_runs(const char *status)
{
    char path[64], stat[512];
    const unsigned long long pid = number_after(status, "pid="), start = number_after(status, "start=");
    if (pid < 2) return 0;
    snprintf(path, sizeof path, "/proc/%llu/stat", pid);
    if (read_text(path, stat, sizeof stat) != 0) return 0;
    const char *p = strrchr(stat, ')');
    if (!p || p[1] != ' ' || p[2] == 'Z') return 0;
    if (!start) return 1;
    p += 2;
    for (int field = 3; field < 22 && p; field++) p = strchr(p, ' ') ? strchr(p, ' ') + 1 : NULL;
    return p && strtoull(p, NULL, 10) == start;
}

oipc_aircraft oipc_aircraft_state(const char *analog_dir, const char *run_root)
{
    char path[512], status[1024];
    snprintf(path, sizeof path, "%s/" FLYING_FILE, analog_dir);
    if (access(path, F_OK) == 0) return OIPC_AIRCRAFT_ARMED;
    snprintf(path, sizeof path, "%s/analog/status", run_root);
    return read_text(path, status, sizeof status) == 0 && writer_runs(status) ? OIPC_AIRCRAFT_NONE : OIPC_AIRCRAFT_UNKNOWN;
}

/* ---- locks ---- */

static int held(const char *path)
{
    const int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return 0;
    const int taken = flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    close(fd);
    return taken;
}

void oipc_radio_init(oipc_radio *r)
{
    memset(r, 0, sizeof *r);
    r->own_fd = r->analog_fd = r->pipe_fd = -1;
}

int oipc_radio_claim(oipc_radio *r, const char *run_dir, const char *run_root, int wait_ms,
                     const volatile sig_atomic_t *stop, char *err, size_t errlen)
{
    static const struct { const char *dir, *name; } OTHERS[] = {
        { "open_ofdm", "OpenOFDM" }, { "twotoz_analog", "Raven" }, { "fpvos", "fpvOS" }, { "walksnail", "Walksnail" },
    };
    char path[512];
    snprintf(path, sizeof path, "%s/" LOCK_FILE, run_dir);
    const int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        snprintf(err, errlen, "cannot create %s: %s", path, strerror(errno));
        return -1;
    }
    for (const int64_t end = mono_ms() + wait_ms; flock(fd, LOCK_EX | LOCK_NB) != 0;) {
        if ((stop && *stop) || mono_ms() >= end) {
            snprintf(err, errlen, "%s", stop && *stop ? "stopped while waiting for the radio"
                                                      : "the last receiver's radio is still being put back");
            close(fd);
            return -1;
        }
        usleep(POLL_MS * 1000);
    }
    for (size_t i = 0; i <= sizeof OTHERS / sizeof *OTHERS; i++) {
        const int more = i < sizeof OTHERS / sizeof *OTHERS;
        if (more) snprintf(path, sizeof path, "%s/%s/view.lock", run_root, OTHERS[i].dir);
        else snprintf(path, sizeof path, "/data/raven/run/session.lock");
        if (held(path)) {
            snprintf(err, errlen, "%s has the radio", more ? OTHERS[i].name : "Raven");
            close(fd);
            return -1;
        }
    }
    r->own_fd = fd;
    return 0;
}

/* ---- the guardian ---- */

static volatile sig_atomic_t g_told;
static void on_term(int sig) { (void)sig; g_told = 1; }

#define UNTOUCHED 'u'       /* over the pipe; any other byte is a sign of life */

/* As read(). */
static ssize_t hear(int fd, int *untouched)
{
    char b[64];
    const ssize_t n = read(fd, b, sizeof b);
    if (n > 0 && memchr(b, UNTOUCHED, (size_t)n)) *untouched = 1;
    return n;
}

/* Until the radio has to go back. 1 when it was never reset. */
static int wait_for_end(int fd, const oipc_radio_ops *ops, pid_t receiver)
{
    int untouched = 0;
    const int load_ms = ops->load_ms ? ops->load_ms : OIPC_RADIO_LOAD_MS;
    const int alive_ms = ops->alive_ms ? ops->alive_ms : OIPC_RADIO_ALIVE_MS;
    int64_t last = mono_ms();
    int limit = load_ms;
    while (!g_told) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, POLL_MS) > 0) {
            const ssize_t n = hear(fd, &untouched);
            if (n == 0) return untouched;       /* ended, or died */
            if (n > 0) {
                last = mono_ms();
                limit = alive_ms;
            }
        }
        if (mono_ms() - last > limit) {
            fprintf(stderr, "radio: the receiver hangs\n");
            break;
        }
    }
    /* It may be in the middle of a load, and two must not work on the radio: not before it is gone. */
    if (getppid() == receiver) (void)kill(receiver, SIGKILL);
    for (const int64_t end = mono_ms() + GONE_MS; getppid() == receiver && mono_ms() < end;) usleep(1000);
    while (hear(fd, &untouched) > 0) { }        /* what it still said */
    return untouched;
}

static int restore(const oipc_radio_ops *ops, int untouched, const char *marker)
{
    if (untouched) {
        ops->resume(ops->ctx);
        (void)unlink(marker);
        return 0;
    }
    for (int i = 0; i < RESTORE_TRIES; i++) {
        if (ops->put_back(ops->ctx, i) == 0 && ops->is_back(ops->ctx)) {
            (void)unlink(marker);
            return 0;
        }
        fprintf(stderr, "radio: DJI's firmware did not come back (%d of %d)\n", i + 1, RESTORE_TRIES);
    }
    return -1;
}

static int write_marker(const char *path)
{
    char id[64];
    if (read_text(BOOT_ID, id, sizeof id) != 0) return -1;
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    const ssize_t len = (ssize_t)strlen(id);
    const int ok = write(fd, id, (size_t)len) == len;
    close(fd);
    if (!ok) (void)unlink(path);
    return ok ? 0 : -1;
}

static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

int oipc_radio_begin(oipc_radio *r, const char *analog_dir, int analog_fd, const oipc_radio_ops *ops, char *err,
                     size_t errlen)
{
    int p[2];
    r->analog_fd = analog_fd;
    if (analog_fd < 0) {
        snprintf(err, errlen, "no lock on the Analog mod's directory");
        return -1;
    }
    snprintf(r->marker, sizeof r->marker, "%s/" MARKER_FILE, analog_dir);
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) != 0) {
        snprintf(err, errlen, "no pipe: %s", strerror(errno));
        return -1;
    }
    if (write_marker(r->marker) != 0) {
        snprintf(err, errlen, "cannot write %s", r->marker);
        close(p[0]);
        close(p[1]);
        return -1;
    }
    const pid_t receiver = getpid();
    /* Blocked over the fork: a SIGTERM must not find the guardian with the receiver's handler. */
    sigset_t term, old;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigprocmask(SIG_BLOCK, &term, &old);
    const pid_t pid = fork();
    if (pid == 0) {
        g_told = 0;
        signal(SIGTERM, on_term);
        signal(SIGINT, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        signal(SIGPIPE, SIG_IGN);
        sigprocmask(SIG_SETMASK, &old, NULL);
        close(p[1]);
        const int untouched = wait_for_end(p[0], ops, receiver);
        _exit(restore(ops, untouched, r->marker) == 0 ? 0 : 1);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    close(p[0]);
    if (pid < 0) {
        snprintf(err, errlen, "no guardian: %s", strerror(errno));
        close(p[1]);
        (void)unlink(r->marker);
        return -1;
    }
    r->pipe_fd = p[1];
    r->guardian = pid;
    r->ops = ops;
    return 0;
}

int oipc_radio_alive(oipc_radio *r)
{
    if (r->pipe_fd < 0) return -1;
    return write(r->pipe_fd, "", 1) == 1 || errno == EAGAIN ? 0 : -1;
}

int oipc_radio_guarded(const oipc_radio *r)
{
    /* The guardian has the only reading end. */
    struct pollfd p = { .fd = r->pipe_fd };
    return r->pipe_fd >= 0 && poll(&p, 1, 0) >= 0 && !(p.revents & (POLLERR | POLLHUP | POLLNVAL)) ? 0 : -1;
}

void oipc_radio_untouched(oipc_radio *r)
{
    const char word = UNTOUCHED;
    r->untouched = 1;
    if (r->pipe_fd >= 0) (void)!write(r->pipe_fd, &word, 1);
}

/* A closed pipe alone does not say that it cannot reset the radio any more: only its exit status does. */
static int guardian_dead(pid_t guardian)
{
    (void)kill(guardian, SIGKILL);
    for (const int64_t end = mono_ms() + GONE_MS;;) {
        const pid_t got = waitpid(guardian, NULL, WNOHANG);
        if (got == guardian || (got < 0 && errno == ECHILD)) return 1;
        if (mono_ms() >= end) return 0;
        usleep(1000);
    }
}

void oipc_radio_end(oipc_radio *r)
{
    if (r->pipe_fd >= 0 && oipc_radio_guarded(r) != 0) {
        fprintf(stderr, "radio: the guardian is gone, putting DJI's firmware back without it\n");
        if (guardian_dead(r->guardian)) (void)restore(r->ops, r->untouched, r->marker);
    }
    /* The guardian has copies of the locks, so they stay taken until it ends. */
    close_fd(&r->pipe_fd);
    close_fd(&r->analog_fd);
    close_fd(&r->own_fd);
}
