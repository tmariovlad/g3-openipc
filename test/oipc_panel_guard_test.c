/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Whatever happens to the program that set the panel's timing, DJI's own comes back: real processes, a real SIGKILL, and
 * a made-up panel that outlives them (oipc_panel_fake.c). This program is also the viewer and, as oipc_view is on the
 * goggles, its guard.
 */
#define _GNU_SOURCE
#include "oipc_panel_fake.h"
#include "oipc_view.h"
#include "panel_out.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: not so: %s\n", __FILE__, __LINE__, #x); failed = 1; } } while (0)
#define ROWS 1236

static int failed;

static void passed(const char *name)
{
    printf("%s: %s\n", name, failed ? "FAILED" : "ok");
    if (failed) {
        exit(1);
    }
}
static char dir[256];

/* ---- the viewer ---- */

static int viewer(const char *how)
{
    void *const hal = dlopen("libduml_hal.so", RTLD_NOW);
    static int display;
    panel_out p;
    double refresh = 0.0;

    if (panel_out_open(&p, hal, &display) != 0) {
        return 10;
    }
    if (panel_out_align(&p, 2135, ROWS, fake_now(), &refresh) != 0) {
        return 11;
    }
    if (!strcmp(how, "hang")) {
        signal(SIGTERM, SIG_IGN);
        pause();
    }
    while (!strcmp(how, "look")) {
        if (panel_out_guarded(&p) != 0) {
            return 13;
        }
        usleep(50000);
    }
    if (panel_out_align(&p, 2135, ROWS, fake_now(), &refresh) != 0) { /* as after a drift */
        return 11;
    }
    return panel_out_restore(&p) == 0 ? 0 : 12;
}

/* ---- the test ---- */

struct run { char file[300]; struct fake_panel *panel; pid_t pid; };

static void begin(struct run *r, const char *name, int n)
{
    int fd;

    snprintf(r->file, sizeof r->file, "%s/%s-%d", dir, name, n);
    fd = open(r->file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, sizeof *r->panel) != 0) {
        perror(r->file);
        exit(1);
    }
    r->panel = mmap(NULL, sizeof *r->panel, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    fake_panel_state = r->panel;
    fake_panel_boot();
}

static void start(struct run *r, const char *how)
{
    fflush(NULL);
    r->pid = fork();
    if (r->pid == 0) {
        setenv("OIPC_FAKE_PANEL", r->file, 1);
        execl("/proc/self/exe", "viewer", "viewer", how, (char *)NULL);
        _exit(99);
    }
}

static int own(const struct fake_panel *p)
{
    return p->on && p->mode == 0 && p->h == FAKE_OWN_H && p->v == FAKE_OWN_V && p->said[9] == FAKE_OWN_V;
}

static int own_within(const struct run *r, int ms)
{
    for (; ms > 0 && !own(r->panel); ms -= 10) {
        usleep(10000);
    }
    return own(r->panel);
}

/* How many calls a program other than `but` made; the first of its process ids goes to *pid */
static unsigned others(const struct fake_panel *p, int but, int *pid)
{
    unsigned n = 0;

    for (uint32_t i = 0; i < p->calls && i < FAKE_LOG; i++) {
        if (p->log[i].pid != but) {
            if (pid && !n) {
                *pid = p->log[i].pid;
            }
            n++;
        }
    }
    return n;
}

/* Waits until nothing is asked of the panel any more, which is when the guard is done */
static void settle(const struct fake_panel *p)
{
    uint32_t before;

    do {
        before = p->calls;
        usleep(300000);
    } while (p->calls != before);
}

static void test_clean_end(unsigned *calls)
{
    struct run r;
    int st = 0;

    begin(&r, "clean", 0);
    start(&r, "once");
    CHECK(waitpid(r.pid, &st, 0) == r.pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(own(r.panel));
    settle(r.panel);
    CHECK(others(r.panel, r.pid, NULL) == 0); /* the guard had nothing to do */
    *calls = r.panel->calls;
    passed("test_clean_end");
}

/* SIGKILL before and after each single call: output off, the new timing, output on, each wait, and in the restore too */
static void test_killed_at_every_call(unsigned calls)
{
    enum { TOGETHER = 8 };
    unsigned changed = 0;

    for (unsigned first = 0; first < 2u * calls; first += TOGETHER) {
        struct run r[TOGETHER];
        unsigned n = 0;

        for (; n < TOGETHER && first + n < 2u * calls; n++) {
            begin(&r[n], "kill", (int)(first + n));
            r[n].panel->kill_nth = (first + n) / 2u + 1u;
            r[n].panel->kill_after = (first + n) % 2u;
            start(&r[n], "once");
        }
        for (unsigned i = 0; i < n; i++) {
            int st = 0;

            CHECK(waitpid(r[i].pid, &st, 0) == r[i].pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
            changed += r[i].panel->left;
            if (!own_within(&r[i], 3000)) {
                fprintf(stderr, "killed %s call %u: output %u, mode %u, %u x %u\n", r[i].panel->kill_after ? "after" : "before",
                        (first + i) / 2u + 1u, r[i].panel->on, r[i].panel->mode, r[i].panel->h, r[i].panel->v);
                failed = 1;
            }
            munmap(r[i].panel, sizeof *r[i].panel);
        }
    }
    /* All but those before the first change and those after the last one: of 22 calls, the 2nd switches the output
     * off and the 12th sets DJI's timing. So it is changed after the 2nd, before and after the 3rd to the 11th, and before
     * the 12th. Else the kills missed what they are for. */
    CHECK(calls == 22u);
    CHECK(changed == 20u);
    printf("  %u kills, %u of them with the panel changed\n", 2u * calls, changed);
    passed("test_killed_at_every_call");
}

/* Does /proc/<pid>/<what> hold this, its strings separated by zeros as they are? */
static int proc_has(const char *pid, const char *what, const char *wanted, size_t len)
{
    static char text[65536];
    char path[300];
    size_t n;
    FILE *f;

    snprintf(path, sizeof path, "/proc/%s/%s", pid, what);
    f = fopen(path, "r");
    if (!f) {
        return 0;
    }
    n = fread(text, 1, sizeof text, f);
    fclose(f);
    return memmem(text, n, wanted, len) != NULL;
}

/* The guard of this panel's viewer, 0: none */
static pid_t guard_of(const struct run *r)
{
    static const char name[] = "oipc_view\0panel-guard";
    DIR *const d = opendir("/proc");
    const struct dirent *e;
    char env[340];
    const int len = snprintf(env, sizeof env, "OIPC_FAKE_PANEL=%s", r->file) + 1;
    pid_t found = 0;

    while (d && !found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] >= '1' && e->d_name[0] <= '9' && proc_has(e->d_name, "cmdline", name, sizeof name) &&
            proc_has(e->d_name, "environ", env, (size_t)len)) {
            found = (pid_t)atoi(e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    return found;
}

static void until_changed(const struct run *r)
{
    for (int i = 0; i < 300 && r->panel->mode == 0; i++) {
        usleep(10000);
    }
    CHECK(r->panel->mode != 0);
    usleep(200000);
}

static void end(const struct run *r)
{
    int st = 0;

    kill(r->pid, SIGKILL);
    CHECK(waitpid(r->pid, &st, 0) == r->pid);
}

/* The driver refuses for a while: the guard goes on trying, longer than one restore does */
static void test_reset_refused(void)
{
    struct run r;

    begin(&r, "refused", 0);
    start(&r, "hang");
    until_changed(&r);
    r.panel->refuse_mode = 15;
    end(&r);
    CHECK(own_within(&r, 10000));
    passed("test_reset_refused");
}

/* The guard's first call of the library fails, or the first opening of the display: its next try has to be a whole one */
static void test_first_call_fails(void)
{
    for (int i = 0; i < 2; i++) {
        struct run r;

        begin(&r, "first", i);
        start(&r, "hang");
        until_changed(&r);
        *(i == 0 ? &r.panel->refuse_init : &r.panel->refuse_display) = 2;
        end(&r);
        CHECK(own_within(&r, 3000));
        CHECK(r.panel->refuse_init == 0 && r.panel->refuse_display == 0);
    }
    passed("test_first_call_fails");
}

/* tinkerglass stops a mod with a SIGTERM to all of its programs, the guard too, and a SIGKILL 3 s later. A viewer that hangs
 * is still alive then, so the guard must not wait for its end. */
static void test_hangs_while_stopped(void)
{
    struct run r;
    pid_t guard;

    begin(&r, "hang", 0);
    start(&r, "hang");
    until_changed(&r);
    guard = guard_of(&r);
    CHECK(guard > 1);
    if (guard > 1) {
        kill(r.pid, SIGTERM);
        kill(guard, SIGTERM);
        usleep(1000000);
        CHECK(!own(r.panel)); /* a viewer that can still end by itself is given the time */
        CHECK(own_within(&r, 1800));
        CHECK(waitpid(r.pid, NULL, WNOHANG) == 0);
    }
    end(&r);
    CHECK(own_within(&r, 3000));
    passed("test_hangs_while_stopped");
}

/* The guard dies first: the viewer notices, and has another one */
static void test_guard_dies(void)
{
    struct run r;
    pid_t guard, next;

    begin(&r, "guard", 0);
    start(&r, "look");
    until_changed(&r);
    guard = guard_of(&r);
    CHECK(guard > 1);
    if (guard > 1) {
        kill(guard, SIGKILL);
    }
    usleep(500000);
    next = guard_of(&r);
    CHECK(next > 1 && next != guard);
    end(&r);
    CHECK(own_within(&r, 3000));
    passed("test_guard_dies");
}

/* No guard can be had: then the panel is not touched */
static void test_no_guard(void)
{
    struct run r;
    int st = 0;

    begin(&r, "none", 0);
    setenv("OIPC_TEST_NO_GUARD", "1", 1);
    start(&r, "once");
    unsetenv("OIPC_TEST_NO_GUARD");
    CHECK(waitpid(r.pid, &st, 0) == r.pid && WIFEXITED(st) && WEXITSTATUS(st) == 11);
    CHECK(r.panel->calls == 0);
    CHECK(own(r.panel));
    passed("test_no_guard");
}

/* oipc_view panel-guard </dev/null, for somebody at a shell; what it says goes to the file `says`. Returns its exit code. */
static int by_hand(struct run *r, const char *says)
{
    int st = 0;

    r->panel->mode = 1000;
    r->panel->v = r->panel->said[9] = ROWS;
    r->panel->on = 0;
    fflush(NULL);
    r->pid = fork();
    if (r->pid == 0) {
        const int null = open("/dev/null", O_RDONLY), log = open(says, O_WRONLY | O_CREAT | O_TRUNC, 0600);

        setenv("OIPC_FAKE_PANEL", r->file, 1);
        (void)dup2(null, 0);
        (void)dup2(log, 2);
        execl("/proc/self/exe", "oipc_view", "panel-guard", (char *)NULL);
        _exit(99);
    }
    CHECK(waitpid(r->pid, &st, 0) == r->pid && WIFEXITED(st));
    return WEXITSTATUS(st);
}

static void test_by_hand(void)
{
    struct run r;
    char says[320];

    begin(&r, "hand", 0);
    snprintf(says, sizeof says, "%s-says", r.file);
    CHECK(by_hand(&r, says) == 0);
    CHECK(own(r.panel));
    passed("test_by_hand");
}

/* All of its tries fail: it says what that means, as nobody else can any more */
static void test_all_tries_fail(void)
{
    struct run r;
    char says[320], text[8192];
    FILE *f;
    size_t n = 0;

    begin(&r, "never", 0);
    snprintf(says, sizeof says, "%s-says", r.file);
    r.panel->refuse_init = 100000;
    CHECK(by_hand(&r, says) == 1);
    CHECK(!own(r.panel));
    f = fopen(says, "r");
    if (f) {
        n = fread(text, 1, sizeof text - 1u, f);
        fclose(f);
    }
    text[n] = '\0';
    CHECK(strstr(text, "panel: KEEPS OUR TIMING: restart the goggles before playing a video") != NULL);
    passed("test_all_tries_fail");
}

int main(int argc, char **argv)
{
    unsigned calls = 0;

    if (argc == 2 && !strcmp(argv[1], "panel-guard")) {
        return getenv("OIPC_TEST_NO_GUARD") ? 1 : oipc_view_main_entry(argc, argv);
    }
    if (argc == 3 && !strcmp(argv[1], "viewer")) {
        return viewer(argv[2]);
    }
    if (argc != 2) {
        return 2;
    }
    snprintf(dir, sizeof dir, "%s", argv[1]);
    test_clean_end(&calls);
    test_killed_at_every_call(calls);
    test_reset_refused();
    test_first_call_fails();
    test_hangs_while_stopped();
    test_guard_dies();
    test_no_guard();
    test_by_hand();
    test_all_tries_fail();
    return failed;
}
