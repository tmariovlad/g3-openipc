/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The panel locked to the camera, whole pictures: a made-up camera, radio link, decoder and panel (oipc_panel_fake.c) around
 * the real video_out.c, in virtual time (oipc_virtual_clock.c). One case a process: its name is the argument.
 */
#define _GNU_SOURCE
#include "oipc_panel_fake.h"
#include "oipc_view.h"
#include "video_out.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: not so: %s\n", __FILE__, __LINE__, #x); failed = 1; } } while (0)
#define PICTURES 20000u

static int failed;
static double captured[PICTURES];

/* What was on the panel: for each refresh the picture in the row looked at, and when */
static struct { uint32_t n; double t; } seen[PICTURES];
static unsigned seens;

static void on_row(unsigned refresh, int row, uint32_t number, int from, double t)
{
    (void)from, (void)refresh;
    if (row == 0 && number != UINT32_MAX && seens < PICTURES) {
        seen[seens].n = number;
        seen[seens++].t = t;
    }
}

static unsigned next_picture = 1u;
static double next_capture;

/* So many seconds of a camera: every picture comes 8 to 9 ms after it was captured, one in 50 up to 3 ms later */
static void stream(fpvos_video_out *v, double hz, double seconds, unsigned late, double late_us)
{
    static const uint8_t au[64] = { 0, 0, 0, 1, 2, 1 };

    if (next_capture < fake_now() - 1e5) {
        next_capture = fake_now();
    }
    for (const double end = next_capture + seconds * 1e6; next_capture < end; next_capture += 1e6 / hz) {
        captured[next_picture] = next_capture;
        fake_sleep_to(next_capture + 8000.0 + rand() % 1000 + (rand() % 50 == 0 ? rand() % 3000 : 0) + (next_picture == late ? late_us : 0.0));
        (void)fpvos_video_submit_au(v, au, sizeof au, next_picture++);
    }
}

static int by_size(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

/* Over the refreshes from `from` on: how many pictures in a hundred were shown for exactly one of them, and how much the time from
 * capture to panel varies (9 in 10 of them) */
static void judge(unsigned from, double *once, double *spread, double *age)
{
    static double ages[PICTURES];
    unsigned n = 0, good = 0;

    for (unsigned i = from + 1u; i < seens; i++) {
        good += seen[i].n == seen[i - 1u].n + 1u;
        if (seen[i].n != seen[i - 1u].n) {
            ages[n++] = seen[i].t - captured[seen[i].n];
        }
    }
    qsort(ages, n, sizeof ages[0], by_size);
    *once = n ? 100.0 * good / (seens - from - 1u) : 0.0;
    *spread = n ? ages[n * 95u / 100u] - ages[n * 5u / 100u] : 1e9;
    *age = n ? ages[n / 2u] : 1e9;
}

static fpvos_video_out *start(int lock)
{
    const struct fpvos_video_prefs prefs = { .lock = lock };
    fpvos_video_out *v;

    fake_conf.scan_rows = 1080; /* only the first row */
    fake_conf.wake_late_us = 2500;
    fake_on_row = on_row;
    fpvos_video_prefer(&prefs);
    v = fpvos_video_open(FPVOS_CODEC_HEVC, 1920, 1080, 0, 0);
    if (!v) {
        fprintf(stderr, "no video\n");
        exit(1);
    }
    return v;
}

static void tell(fpvos_video_out *v)
{
    char line[200];

    if (fpvos_video_panel_status(v, line, sizeof line)) {
        fprintf(stderr, "  %s\n", line);
    }
}

/* At this rate the panel follows: the pictures once each, all equally old. The same unlocked, for comparison. One in 50 may come
 * after its refresh: then a refresh has the one before again, and the next has the one after. */
static void follows(double hz)
{
    double once, spread, age, once0, spread0, age0;
    unsigned from;
    fpvos_video_out *v = start(1);

    stream(v, hz, 9.0, 0, 0.0);
    CHECK(!fake_panel_touched()); /* it is still measuring */
    judge(seens / 2u, &once0, &spread0, &age0);
    stream(v, hz, 10.0, 0, 0.0);
    from = seens;
    stream(v, hz, 10.0, 0, 0.0);
    tell(v);
    judge(from, &once, &spread, &age);
    fprintf(stderr, "  %.2f Hz: free %.1f %% once, %.1f ms old, 90 %% within %.1f; locked %.1f %% once, %.1f ms old, within %.1f\n", hz, once0,
            age0 / 1e3, spread0 / 1e3, once, age / 1e3, spread / 1e3);
    CHECK(fabs(fake_panel_hz() / hz - 1.0) < 120e-6);
    CHECK(once > 90.0);
    CHECK(spread < 1500.0 && spread < spread0 / 2.0);
    CHECK(age < age0 + 1500.0);
    fpvos_video_close(v);
    CHECK(fake_panel_own());
}

/* Above what the panel can do: nothing is changed, and it says so */
static void too_fast(void)
{
    fpvos_video_out *v = start(1);
    char line[200] = "";

    stream(v, 120.0, 14.0, 0, 0.0);
    CHECK(!fake_panel_touched());
    CHECK(fpvos_video_panel_status(v, line, sizeof line) == 1 && strstr(line, "120.0") && strstr(line, "not locked"));
    fprintf(stderr, "  %s\n", line);
    fpvos_video_close(v);
    CHECK(!fake_panel_touched());
}

/* Without the setting nothing is asked of the panel, whatever the camera does */
static void switched_off(void)
{
    fpvos_video_out *v = start(0);
    char line[200];

    stream(v, 90.0, 14.0, 0, 0.0);
    CHECK(fpvos_video_panel_status(v, line, sizeof line) == 0);
    fpvos_video_close(v);
    CHECK(!fake_panel_touched());
}

/* No pictures for a while: a short pause changes nothing, after ten seconds DJI's timing is back. Then they come again. */
static void stops(void)
{
    fpvos_video_out *v = start(1);
    uint32_t h, calls;

    stream(v, 90.42, 17.0, 0, 0.0);
    CHECK(!fake_panel_own());
    h = fake_panel_state->h;
    usleep(4000000);
    next_capture += floor((fake_now() - next_capture) / (1e6 / 90.42) + 1.0) * (1e6 / 90.42); /* the camera went on */
    stream(v, 90.42, 3.0, 0, 0.0);
    CHECK(!fake_panel_own() && fake_panel_state->h == h);
    calls = 0;
    for (uint32_t i = 0; i < fake_panel_state->calls && i < FAKE_LOG; i++) {
        calls += fake_panel_state->log[i].op == FAKE_TIMING;
    }
    CHECK(calls == 1u);
    usleep(8000000);
    CHECK(!fake_panel_own());
    usleep(3500000);
    CHECK(fake_panel_own());
    next_capture = 0.0;
    stream(v, 90.42, 18.0, 0, 0.0);
    CHECK(!fake_panel_own() && fabs(fake_panel_hz() / 90.42 - 1.0) < 120e-6);
    fpvos_video_close(v);
    CHECK(fake_panel_own());
}

/* The air unit changes from 90 to 60 pictures a second */
static void changes(void)
{
    fpvos_video_out *v = start(1);

    stream(v, 90.0, 17.0, 0, 0.0);
    CHECK(fabs(fake_panel_hz() / 90.0 - 1.0) < 120e-6);
    stream(v, 60.0, 20.0, 0, 0.0);
    CHECK(fabs(fake_panel_hz() / 60.0 - 1.0) < 120e-6);
    stream(v, 120.0, 12.0, 0, 0.0); /* and to one that it cannot follow */
    CHECK(fake_panel_own());
    fpvos_video_close(v);
    CHECK(fake_panel_own());
}

/* One picture comes 9 ms late: the one before stays for a refresh longer, the late one or the next follows, and after that
 * all is as before */
static void late(void)
{
    fpvos_video_out *v = start(1);
    double once, spread, age, spread1, age1;
    unsigned from, last;
    char line[200] = "";

    stream(v, 90.0, 17.0, 0, 0.0);
    CHECK(!fake_panel_own());
    from = seens;
    stream(v, 90.0, 3.0, 0, 0.0);
    judge(from, &once, &spread, &age);
    from = seens;
    last = next_picture + 90u;
    stream(v, 90.0, 4.0, last, 9000.0);
    for (unsigned i = from + 1u; i < seens; i++) {
        const double old = seen[i].t - captured[seen[i].n];

        if (seen[i].n >= last - 2u && seen[i].n <= last + 2u) {
            fprintf(stderr, "  picture %+d: %.1f ms old\n", (int)(seen[i].n - last), old / 1e3);
        }
        CHECK(seen[i].n <= seen[i - 1u].n + 2u && seen[i].n >= seen[i - 1u].n);
    }
    for (from = seens - 1u; seen[from - 1u].n > last + 2u; from--) {
    }
    judge(from, &once, &spread1, &age1);
    fprintf(stderr, "  before %.1f ms old, within %.1f; after %.1f ms, within %.1f\n", age / 1e3, spread / 1e3, age1 / 1e3, spread1 / 1e3);
    CHECK(spread < 1500.0 && spread1 < 1500.0 && fabs(age1 - age) < 500.0);
    CHECK(fpvos_video_panel_status(v, line, sizeof line) == 1 && strstr(line, "set 1 times")); /* not locked anew for it */
    CHECK(!strstr(line, "late=0 ")); /* and it was counted */
    fprintf(stderr, "  %s\n", line);
    fpvos_video_close(v);
    CHECK(fake_panel_own());
}

/* The panel does not take a timing though its driver says so, and a start with somebody else's timing still there */
static void mends(void)
{
    fpvos_video_out *v;

    fake_panel_state->mode = 1000;
    fake_panel_state->v = fake_panel_state->said[9] = 1236;
    fake_panel_state->said[7] = 1220;
    fake_panel_state->said[8] = 1222;
    v = start(1);
    CHECK(fake_panel_own());
    fake_panel_state->deaf = 1;
    stream(v, 90.0, 22.0, 0, 0.0);
    CHECK(fabs(fake_panel_hz() / 90.0 - 1.0) < 120e-6);
    fpvos_video_close(v);
    CHECK(fake_panel_own());
}

/* Viewer and guard were both killed, and then the setting was switched off: the timing that was left does not stay for it. One that this
 * program never sets is not touched. */
static void left(uint32_t khz)
{
    fpvos_video_out *v;

    fake_panel_state->mode = 1000;
    fake_panel_state->said[0] = khz;
    fake_panel_state->v = fake_panel_state->said[9] = 1236;
    fake_panel_state->said[7] = 1220;
    fake_panel_state->said[8] = 1222;
    v = start(0);
    stream(v, 90.0, 1.0, 0, 0.0);
    fpvos_video_close(v);
}

static void left_switched_off(void)
{
    left(237600);
    CHECK(fake_panel_own());
}

static void not_ours(void)
{
    left(148500);
    CHECK(!fake_panel_touched());
}

/* The driver refuses: it stays at its own, and the pictures go on */
static void refused(void)
{
    fpvos_video_out *v = start(1);
    unsigned from;

    fake_panel_state->refuse = 100;
    stream(v, 90.0, 18.0, 0, 0.0);
    CHECK(fake_panel_own());
    from = seens;
    stream(v, 90.0, 2.0, 0, 0.0);
    CHECK(seens > from + 150u && seen[seens - 1u].n > seen[from].n + 150u);
    fpvos_video_close(v);
    CHECK(fake_panel_own());
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } cases[] = {
        { "too_fast", too_fast }, { "switched_off", switched_off }, { "stops", stops }, { "changes", changes }, { "late", late },
        { "mends", mends }, { "refused", refused }, { "left_switched_off", left_switched_off }, { "not_ours", not_ours },
    };

    if (argc != 2) {
        return 2;
    }
    if (!strcmp(argv[1], "panel-guard")) {
        return oipc_view_main_entry(argc, argv);
    }
    srand(4);
    fake_panel_boot();
    if (atof(argv[1]) > 0.0) {
        follows(atof(argv[1]));
    } else {
        unsigned i = 0;

        while (i < sizeof cases / sizeof cases[0] && strcmp(cases[i].name, argv[1]) != 0) {
            i++;
        }
        if (i == sizeof cases / sizeof cases[0]) {
            return 2;
        }
        cases[i].run();
    }
    CHECK(fake_seen.starved == 0u);
    printf("%s: %s\n", argv[1], failed ? "FAILED" : "ok");
    return failed;
}
