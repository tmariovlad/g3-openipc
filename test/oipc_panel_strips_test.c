/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Pictures in strips on the made-up panel (oipc_panel_fake.c), in virtual time (oipc_virtual_clock.c): every row that the panel reads is
 * looked at. Is it the right row, of the right strip, whole, and how old is it?
 *
 * Arguments: a size (1600x896 in four, in two, in four that share rows; 1280x720 in four; 640x480 in four, in three; 1920x1080 in two), direct or joined, lock or free, and what
 * happens: nothing, loss, late, refuse, busy (a copy now and then takes much longer), blind or blinded (the driver does not say, or not any
 * more, when the panel refreshes).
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
#define PICTURES 8192u
#define ROW_US   11.79 /* the camera's, 1600x896 */

static const struct { const char *name; struct oipc_strips q; } sizes[] = {
    { "1600", { 4, 1600, 224, 896, { 0, 224, 448, 672 } } }, { "1600/2", { 2, 1600, 448, 896, { 0, 448, 0, 0 } } },
    { "1600+", { 4, 1600, 240, 896, { 0, 208, 432, 656 } } }, { "1280", { 4, 1280, 192, 720, { 0, 176, 352, 528 } } },
    { "640", { 4, 640, 128, 480, { 0, 112, 224, 352 } } },   { "640/3", { 3, 640, 160, 480, { 0, 160, 320, 0 } } },
    { "1920/2", { 2, 1920, 544, 1080, { 0, 536, 0, 0 } } },
};

static int failed;
static struct oipc_strips q;
static int place, shown_rows;
static double captured[PICTURES][OIPC_STRIPS_MAX]; /* the strip's last row */
static unsigned char lost[PICTURES][OIPC_STRIPS_MAX];

/* By refresh: the picture in each strip, and when its first row was read */
static struct { uint32_t n[OIPC_STRIPS_MAX]; double t[OIPC_STRIPS_MAX]; } seen[PICTURES];
static unsigned seens, last_refresh = ~0u, wrong, rows_read;

static void on_row(unsigned refresh, int row, uint32_t number, int from, double t)
{
    const int y = (row - place) * q.rows / shown_rows;
    int k = 0;

    if (number == UINT32_MAX || seens >= PICTURES - 1u) {
        wrong += seens != 0u; /* never written, and it was shown */
        return;
    }
    while (k < q.count - 1 && y >= oipc_strips_seam(&q, k + 1)) {
        k++;
    }
    rows_read++;
    if ((int)(number % (uint32_t)q.count) != k || from != y - q.top[k]) {
        if (!wrong++) {
            fprintf(stderr, "  row %d of the picture is row %d of number %u\n", y, from, number);
        }
        return;
    }
    if (refresh != last_refresh) {
        last_refresh = refresh;
        seens++;
        memset(&seen[seens], 0, sizeof seen[0]);
    }
    if (!seen[seens].t[k]) {
        seen[seens].n[k] = number / (uint32_t)q.count;
        seen[seens].t[k] = t;
    }
}

/* Each strip has its rows of the picture, and no other, and is written once: no row is left out between two of them */
static unsigned char copies[PICTURES][OIPC_STRIPS_MAX];
static unsigned whole_ones, odd_ones;

static void on_copy(uint32_t number, int from_row, int from_rows, int to_row, int rows)
{
    const int k = (int)(number % (uint32_t)q.count);

    if (from_rows == q.rows) { /* the whole picture enlarged, or strips of an older one taken over */
        int seams = to_row == 0 && rows == shown_rows;

        for (int i = 0; i < q.count; i++) {
            seams |= to_row == oipc_strips_seam(&q, i) && to_row + rows == oipc_strips_seam(&q, i + 1);
        }
        odd_ones += !seams;
        return;
    }
    if (to_row != oipc_strips_seam(&q, k) || rows != oipc_strips_seam(&q, k + 1) - to_row || from_row != to_row - q.top[k] ||
        from_row + rows > q.height) {
        odd_ones++;
        return;
    }
    copies[number / (uint32_t)q.count % PICTURES][k]++;
}

static uint32_t next_picture = 1u;
static double next_capture;
static unsigned late_strip; /* the number of one that comes 6 ms late */

struct sent { double at; uint64_t number; };

static int by_time(const void *a, const void *b)
{
    const double x = ((const struct sent *)a)->at, y = ((const struct sent *)b)->at;

    return x < y ? -1 : x > y;
}

/* So many seconds of a camera: each strip comes some 3 ms after its last row was read */
static void stream(fpvos_video_out *v, double hz, double seconds, int loss)
{
    static const uint8_t au[64] = { 0, 0, 0, 1, 2, 1 };
    static struct sent s[PICTURES * OIPC_STRIPS_MAX];
    unsigned m = 0;

    if (next_capture < fake_now() - 1e5) { /* else the camera goes on: its last strips come after its next picture began */
        next_capture = fake_now() + 1000.0;
    }
    for (const double end = next_capture + seconds * 1e6; next_capture < end; next_capture += 1e6 / hz, next_picture++) {
        for (int k = 0; k < q.count; k++) {
            const uint64_t number = oipc_strips_number(q.count, next_picture, k);

            captured[next_picture % PICTURES][k] = next_capture + (q.top[k] + q.height) * ROW_US * 896.0 / q.rows;
            if (loss && rand() % 100 < loss) {
                lost[next_picture % PICTURES][k] = 1;
                continue;
            }
            s[m].at = captured[next_picture % PICTURES][k] + 2700.0 + rand() % 600 + (number == late_strip ? 6000.0 : 0.0);
            s[m++].number = number;
        }
    }
    qsort(s, m, sizeof s[0], by_time);
    for (unsigned i = 0; i < m; i++) {
        fake_sleep_to(s[i].at);
        (void)fpvos_video_submit_au(v, au, sizeof au, s[i].number);
    }
}

struct result {
    double mixed;  /* refreshes in a hundred with strips of more than one picture */
    double once;   /* and those whose first strip is the next picture's */
    double age[OIPC_STRIPS_MAX]; /* from a strip's last row in the camera to its first row on the panel, ms; 95 in 100 are below it */
};

static int by_size(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

static struct result judge(unsigned from)
{
    static double age[PICTURES];
    struct result r = { 0 };
    unsigned mixed = 0, next = 0, n = 0;

    for (unsigned i = from + 1u; i < seens; i++) { /* the last may not be complete */
        int same = 1;

        for (int k = 1; k < q.count; k++) {
            same = same && seen[i].n[k] == seen[i].n[0];
        }
        mixed += !same;
        next += seen[i].n[0] == seen[i - 1u].n[0] + 1u;
        n++;
    }
    r.mixed = n ? 100.0 * mixed / n : 100.0;
    r.once = n ? 100.0 * next / n : 0.0;
    for (int k = 0; k < q.count; k++) {
        unsigned m = 0;

        for (unsigned i = from + 1u; i < seens; i++) {
            if (seen[i].n[k] != seen[i - 1u].n[k]) {
                age[m++] = seen[i].t[k] - captured[seen[i].n[k] % PICTURES][k];
            }
        }
        qsort(age, m, sizeof age[0], by_size);
        r.age[k] = m ? age[m * 95u / 100u] / 1e3 : 1e3;
    }
    return r;
}

int main(int argc, char **argv)
{
    struct fpvos_video_prefs prefs = { 0 };
    struct result r;
    fpvos_video_out *v;
    unsigned from, kept = 0, changed = 0;
    int direct, lock, loss, refuse, late, busy, blind, blinded, reported;
    char line[200];
    const char *at;

    if (argc == 2 && !strcmp(argv[1], "panel-guard")) {
        return oipc_view_main_entry(argc, argv);
    }
    if (argc != 5) {
        return 2;
    }
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        if (!strcmp(sizes[i].name, argv[1])) {
            q = sizes[i].q;
        }
    }
    direct = prefs.direct = !strcmp(argv[2], "direct");
    lock = prefs.lock = !strcmp(argv[3], "lock");
    loss = !strcmp(argv[4], "loss") ? 3 : 0;
    late = !strcmp(argv[4], "late");
    refuse = !strcmp(argv[4], "refuse");
    busy = !strcmp(argv[4], "busy");
    blind = !strcmp(argv[4], "blind");
    blinded = !strcmp(argv[4], "blinded");
    if (blind || blinded) {
        fake_conf.sync_lasts = blind ? 0u : 300u; /* 3 s */
    }
    fake_conf.copy_late_us = busy ? 4000 : 0;
    if (!q.count) {
        return 2;
    }
    srand(9);
    fake_panel_boot();
    fake_conf.no_2d_shown = refuse;
    fake_conf.scan_rows = 24;
    fake_conf.wake_late_us = 2500;
    fake_on_row = on_row;
    fake_on_copy = on_copy;
    shown_rows = direct || (q.rows != 480 && q.rows != 720) ? q.rows : 1080; /* joined ones are enlarged */
    place = (1080 - shown_rows) / 2 & ~1;
    fake_strip_n = q.count;
    for (int k = 0; k <= q.count; k++) {
        fake_strip_row[k] = place + (oipc_strips_seam(&q, k) * shown_rows + q.rows - 1) / q.rows;
    }

    fpvos_video_prefer(&prefs);
    v = fpvos_video_open_strips(FPVOS_CODEC_HEVC, &q, 0, (q.height + 31) & ~31, 0); /* coded in blocks of 32 rows */
    CHECK(v != NULL);
    if (!v) {
        return 1;
    }
    stream(v, 90.42, lock ? 18.0 : 2.0, 0);
    CHECK(fake_panel_own() == !lock);
    from = seens;
    late_strip = late ? (unsigned)oipc_strips_number(q.count, next_picture + 90u, 1) : 0u;
    stream(v, 90.42, 5.0, loss);
    r = judge(from);

    CHECK(fpvos_video_strip_status(v, line, sizeof line) == 1);
    fprintf(stderr, "  %s\n", line);
    at = strstr(line, "raced=");
    reported = at ? atoi(at + 6) : -1;
    if (fpvos_video_panel_status(v, line, sizeof line)) {
        fprintf(stderr, "  %s\n", line);
    }
    fprintf(stderr, "  %u refreshes: %.1f %% with the next picture, %.1f %% with more than one; 95 %% of the strips younger than", seens - from, r.once,
            r.mixed);
    for (int k = 0; k < q.count; k++) {
        fprintf(stderr, " %.1f", r.age[k]);
    }
    fprintf(stderr, " ms; written while read: %u, by its own count %d; torn %u\n", fake_seen.raced,
            reported, fake_seen.torn);

    CHECK(rows_read > 10000u && seens - from > 400u);
    CHECK(wrong == 0u);
    for (uint32_t n = 1u; n + 2u < next_picture; n++) {
        int all = 1;

        for (int k = 0; k < q.count; k++) {
            CHECK(copies[n][k] <= 1);
            all &= copies[n][k] == 1;
        }
        whole_ones += (unsigned)all;
    }
    CHECK(odd_ones == 0u);
    CHECK(whole_ones * 100u > next_picture * (loss || blind ? 90u : 97u));
    CHECK(fake_seen.overrun == 0u);
    CHECK(fake_seen.starved == 0u);
    /* Only a copy that takes longer than any before it can be read while it is written, and the program knows of it */
    CHECK(busy || fake_seen.raced == 0u);
    CHECK((int)fake_seen.raced <= reported + 2 && reported <= (busy ? 100 : 0));
    CHECK(fake_seen.torn <= fake_seen.raced);
    if (!direct && !lock) {
        CHECK(r.mixed == 0.0);
        (void)fpvos_video_strip_status(v, line, sizeof line);
        CHECK(strstr(line, " replaced=0 missing=0 ") != NULL); /* without a panel to wait for none is left out */
    } /* else a strip that is not there in time is left out, and its rows stay as they were */
    if (lock && !loss && !busy) {
        CHECK(r.once > (direct ? 95.0 : 90.0)); /* joined ones that come after their refresh are not shown, 2 in 100 */
        CHECK(r.mixed < 5.0);
    }
    if (direct && lock && !loss && !refuse && !busy) {
        double wait[OIPC_STRIPS_MAX], least = 1e9;

        /* The camera and the panel each have their time from strip to strip, so only one strip has nothing to wait for: that is some 3 ms
         * of radio, 1.4 to 2.4 of decoding, 0.6 of copying and 0.5 in hand. The others wait as much longer as the two differ. */
        for (int k = 0; k < q.count; k++) {
            wait[k] = (place + oipc_strips_seam(&q, k)) * 1e3 / 90.42 / 1216.0 - (q.top[k] + q.height) * ROW_US / 1e3 * 896.0 / q.rows;
            least = fmin(least, wait[k]);
        }
        for (int k = 0; k < q.count; k++) {
            CHECK(r.age[k] < 10.5 + wait[k] - least);
        }
    }
    if (loss) { /* a strip that never came: its rows are an older picture's, and those of the other strips are not */
        for (unsigned i = from + 1u; i < seens; i++) {
            for (int k = 0; k < q.count; k++) {
                CHECK(!lost[seen[i].n[k] % PICTURES][k] || seen[i].n[k] < next_picture - 455u);
                kept += seen[i].n[k] == seen[i - 1u].n[k] && seen[i].n[(k + 1) % q.count] != seen[i - 1u].n[(k + 1) % q.count];
                changed += seen[i].n[k] != seen[i - 1u].n[k];
            }
        }
        fprintf(stderr, "  strips that stayed while the next one changed: %u, that changed: %u\n", kept, changed);
        CHECK(kept > 20u && changed > 1000u);
        CHECK(r.once > 85.0); /* nor does a lost strip cost the others their refresh */
    }
    if (late) { /* only its own rows are a refresh late, and only once */
        for (unsigned i = from + 1u; i < seens; i++) {
            changed += seen[i].n[1] + 1u == seen[i].n[0] && seen[i].n[0] == late_strip / (unsigned)q.count;
            CHECK(seen[i].n[1] + 2u > seen[i].n[0]);
        }
        CHECK(changed == 1u);
    }
    if (blind || blinded) { /* then nobody knows when the rows of the shown picture may be written: whole pictures go on */
        CHECK(!blind || r.mixed == 0.0);
        CHECK(seen[seens - 1u].n[0] + 10u > next_picture);
    }
    if (refuse || blind || blinded) {
        (void)fpvos_video_strip_status(v, line, sizeof line);
        CHECK(strstr(line, "joined") != NULL);
    }
    fpvos_video_close(v);
    CHECK(fake_panel_own());
    printf("%s %s %s %s: %s\n", argv[1], argv[2], argv[3], argv[4], failed ? "FAILED" : "ok");
    return failed;
}
