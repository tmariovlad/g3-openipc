/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * A made-up libduml_hal / libduml_vcodec with a panel that reads the shown picture row by row, a decoder that takes its
 * time and has only the buffers it was given, and a 2D unit that copies row by row.
 *
 * How the panel behaves is written down from the comments of panel_out.c, fpvos_panel.h and OpenOFDM's screen.h and
 * beam.h, which report what their authors saw on goggles. It is a model: that the real one does the same is not shown by
 * any test here. test/oipc_video_hal_fake.c is the other fake, without panel and time.
 *
 * The panel's state is in shared memory, as the real panel outlives the program that set it.
 */
#define _GNU_SOURCE
#include "oipc_panel_fake.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

extern void *__real_dlopen(const char *, int);
extern void *__real_dlsym(void *, const char *);
extern char *__real_dlerror(void);

#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define U64(p, o) (*(uint64_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))
enum { STRM_MEM = 0x20, STRM_LEN = 0x40, STRM_PTS = 0x1c0 };
enum { FRM_MEM = 0x20, FRM_PTS = 0x30, FRM_W = 0x38, FRM_H = 0x3c, FRM_STRIDE = 0x40, FRM_VALID_A = 0x50, FRM_UV_OFF = 0x60,
       FRM_VALID_B = 0x6c };
enum { T_KHZ, T_W, T_HSYNC, T_HSYNC_END, T_H, T_SKEW, T_ROWS, T_VSYNC, T_VSYNC_END, T_V, T_WORDS = 13 };

#define CLOCK_MHZ 237.6
#define BLANK 16          /* rows from the sync to the first one shown */
#define OWN_MODE 1000u
#define NOTHING UINT32_MAX

struct fake_panel *fake_panel_state;
struct fake_conf fake_conf = { .decode_us = 1400, .decode_more_us = 400, .decode_late_us = 1000, .copy_us = 150, .copy_row_us = 1.5, .wake_us = 60, .latch_us = 300,
                               .sync_lasts = ~0u };
struct fake_seen fake_seen;
void (*fake_on_row)(unsigned, int, uint32_t, int, double);
void (*fake_on_copy)(uint32_t number, int from_row, int from_rows, int to_row, int rows);
int fake_strip_n, fake_strip_row[9];

#define P fake_panel_state

double fake_now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

void fake_sleep_to(double t)
{
    const struct timespec ts = { .tv_sec = (time_t)(t / 1e6), .tv_nsec = (long)((t - (double)(time_t)(t / 1e6) * 1e6) * 1e3) };

    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0) { }
}

static unsigned rnd(void)
{
    static _Atomic unsigned seed = 11u;

    seed = seed * 1103515245u + 12345u;
    return seed >> 8 & 0xffffu;
}

static unsigned upto(unsigned most) { return most ? rnd() % (most + 1u) : 0u; }

static void die(const char *what)
{
    fprintf(stderr, "panel fake: %s\n", what);
    abort();
}

/* ---- the panel ---- */

static void map_state(void)
{
    const char *path = getenv("OIPC_FAKE_PANEL");
    int fd = -1;

    if (P) {
        return;
    }
    if (path) {
        fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0 || ftruncate(fd, sizeof *P) != 0) {
            die("no state file");
        }
    }
    P = mmap(NULL, sizeof *P, PROT_READ | PROT_WRITE, path ? MAP_SHARED : MAP_SHARED | MAP_ANONYMOUS, fd, 0);
    if (P == MAP_FAILED) {
        die("no state");
    }
    if (!P->said[T_KHZ]) {
        fake_panel_boot();
    }
}

static void own_timing(void)
{
    static const uint32_t own[T_WORDS] = { 237600, 1920, 2040, 2084, FAKE_OWN_H, 0, 1080, FAKE_OWN_V - 16, FAKE_OWN_V - 14, FAKE_OWN_V, 0, 0, 0 };

    memcpy(P->said, own, sizeof own);
    P->h = FAKE_OWN_H;
    P->v = FAKE_OWN_V;
    P->mode = 0;
}

void fake_panel_boot(void)
{
    if (!P) {
        map_state();
    }
    memset(P, 0, sizeof *P);
    own_timing();
    P->on = 1;
    P->sync = fake_now();
}

static double period(void) { return (double)P->h * P->v / CLOCK_MHZ; }

double fake_sync_before(double t, double *T)
{
    const double per = P->on ? period() : 0.0;

    if (T) {
        *T = per;
    }
    if (per <= 0.0 || t < P->sync) {
        return P->sync;
    }
    return P->sync + (double)(int64_t)((t - P->sync) / per) * per;
}

static void killed(void)
{
    P->left = !P->on || P->mode != 0u;
    kill(getpid(), SIGKILL);
}

int fake_panel_own(void) { return P->on && P->mode == 0u && P->h == FAKE_OWN_H && P->v == FAKE_OWN_V; }

int fake_panel_touched(void)
{
    for (uint32_t i = 0; i < P->calls && i < FAKE_LOG; i++) {
        if (P->log[i].op == FAKE_OFF || P->log[i].op == FAKE_ON || P->log[i].op == FAKE_TIMING || P->log[i].op == FAKE_MODE) {
            return 1;
        }
    }
    return 0;
}

double fake_panel_hz(void) { return CLOCK_MHZ * 1e6 / ((double)P->h * P->v); }

/* Notes the call; returns whether to die once it is done */
static int asked(uint32_t op)
{
    map_state();
    const uint32_t at = __atomic_fetch_add(&P->calls, 1, __ATOMIC_SEQ_CST);

    if (at < FAKE_LOG) {
        P->log[at].pid = (int)getpid();
        P->log[at].op = op;
        P->log[at].t = fake_now();
    }
    if (P->kill_nth == 0 || (P->kill_op && P->kill_op != op) || --P->kill_nth != 0) {
        return 0;
    }
    if (!P->kill_after) {
        killed();
    }
    return 1;
}

static int answered(int dies, int r)
{
    if (dies) {
        killed();
    }
    return r;
}

static int fake_timing_get(void *disp, void *w)
{
    (void)disp;
    map_state();
    memcpy(w, P->said, sizeof P->said);
    return 0;
}

static int fake_timing_set(void *disp, void *w)
{
    const int dies = asked(FAKE_TIMING);

    (void)disp;
    if (P->refuse) {
        P->refuse--;
        return answered(dies, -5);
    }
    memcpy(P->said, w, sizeof P->said);
    P->mode = OWN_MODE;
    /* One that is not set right after a refresh is not taken, though the driver says so */
    if (P->deaf) {
        P->deaf--;
    } else if (fake_now() - P->off_at < 3000.0) {
        P->h = P->said[T_H];
        P->v = P->said[T_V];
    }
    return answered(dies, 0);
}

static int fake_mode_set(void *disp, void *w)
{
    const int dies = asked(FAKE_MODE);

    (void)disp;
    if (P->refuse_mode) {
        P->refuse_mode--;
        return answered(dies, -5);
    }
    if (*(uint32_t *)w != 0u) {
        die("another mode than DJI's default");
    }
    own_timing();
    P->sync = fake_now();
    return answered(dies, 0);
}

static int fake_output(void *disp, unsigned char on)
{
    const int dies = asked(on ? FAKE_ON : FAKE_OFF);

    (void)disp;
    if (!on && P->on) {
        double T = 0.0;
        const double at = fake_sync_before(fake_now(), &T) + T;

        fake_sleep_to(at);
        P->off_at = at;
        P->on = 0;
    } else if (on && !P->on) {
        P->sync = fake_now() + 100.0;
        P->on = 1;
    }
    return answered(dies, 0);
}

static int fake_wait_sync(void *disp)
{
    const int dies = asked(FAKE_SYNC);
    static _Atomic unsigned times;
    double T = 0.0, at;

    (void)disp;
    if (times++ >= fake_conf.sync_lasts) {
        return answered(dies, -1);
    }
    at = fake_sync_before(fake_now(), &T) + T;
    if (T <= 0.0) {
        usleep(100000);
        return answered(dies, -1);
    }
    if (at <= fake_now()) {
        at += T;
    }
    fake_sleep_to(at + upto(fake_conf.wake_us) + (rnd() % 20u == 0u ? upto(fake_conf.wake_late_us) : 0u));
    return answered(dies, 0);
}

/* ---- memory ---- */

struct mem { uint8_t *va; size_t size; };

static int fake_mem_alloc(void *ion, void **mem, uint32_t size, uint32_t align, uint32_t a5, uint32_t a6)
{
    struct mem *m = malloc(sizeof *m);

    (void)ion, (void)align, (void)a5, (void)a6;
    if (!m) {
        return -1;
    }
    m->va = malloc(size);
    m->size = size;
    if (!m->va) {
        free(m);
        return -1;
    }
    memset(m->va, 0xff, size); /* NOTHING in every row */
    *mem = m;
    return 0;
}

static int fake_mem_map(void *mem, void **va) { *va = ((struct mem *)mem)->va; return 0; }
static int fake_mem_free(void *mem) { free(((struct mem *)mem)->va); free(mem); return 0; }

/* A row of a picture: the number of the decoded picture it is from, and which row of it, at its beginning */
static uint8_t *row_at(void *fb, int y, int uv)
{
    struct mem *m = PTR(fb, FRM_MEM);
    const size_t at = (size_t)U32(fb, FRM_STRIDE) * (size_t)y + (uv ? U32(fb, FRM_UV_OFF) : 0u);

    if (at + U32(fb, FRM_W) > m->size) {
        die("a row outside of the picture's memory");
    }
    return m->va + at;
}

/* ---- the display ---- */

typedef int (*pop_fn)(void *, int8_t, void *, void *);
static struct {
    pthread_mutex_t mu;
    pop_fn pop;
    void *user;
    void *shown;
    struct { void *fb; double t; } queue[64];
    int queued;
    int x, y;              /* the picture's place on the panel */
    int running, stop;
    pthread_t thread;
} D = { .mu = PTHREAD_MUTEX_INITIALIZER };

/* A program that is not a test of its own has the rows that the panel reads, every 16th, written to the file OIPC_FAKE_ROWS */
static FILE *rows_file;
static void rows_open(void)
{
    const char *path = getenv("OIPC_FAKE_ROWS");

    if (path && !rows_file) {
        rows_file = fopen(path, "wb");
        fake_conf.scan_rows = 16;
    }
}

/* One refresh: the newest picture that was handed over in time is taken, the others go back; then it is read from top to
 * bottom */
static void refresh(double at, double row_us)
{
    void *back[64];
    void *fb;
    int n = 0, take = -1, strip = -1, torn = 0;
    uint32_t in_strip = NOTHING;
    const unsigned k = fake_seen.refreshes++;

    pthread_mutex_lock(&D.mu);
    for (int i = 0; i < D.queued; i++) {
        if (D.queue[i].t <= at - fake_conf.latch_us) {
            take = i;
        }
    }
    if (take >= 0) {
        if (D.shown) {
            back[n++] = D.shown;
        }
        for (int i = 0; i < take; i++) {
            back[n++] = D.queue[i].fb;
        }
        D.shown = D.queue[take].fb;
        D.queued -= take + 1;
        memmove(D.queue, D.queue + take + 1, (size_t)D.queued * sizeof D.queue[0]);
    }
    fb = D.shown;
    const pop_fn pop = D.pop;
    void *user = D.user;
    pthread_mutex_unlock(&D.mu);
    for (int i = 0; i < n && pop; i++) {
        (void)pop(NULL, 4, back[i], user);
    }
    for (int y = D.y; fb && fake_conf.scan_rows > 0 && y < D.y + (int)U32(fb, FRM_H) && y < 1080 && !D.stop; y += fake_conf.scan_rows) {
        uint32_t stamp[2];

        fake_sleep_to(at + (BLANK + y) * row_us);
        if (!P->on) {
            break;
        }
        memcpy(stamp, row_at(fb, y - D.y, 0), sizeof stamp);
        for (int s = 0; s < fake_strip_n; s++) {
            if (y >= fake_strip_row[s] && y < fake_strip_row[s + 1]) {
                if (s == strip && stamp[0] != in_strip) {
                    torn = 1;
                }
                strip = s;
                in_strip = stamp[0];
            }
        }
        if (rows_file) {
            const struct { uint32_t refresh, row, number, from; double t; } r = { k, (uint32_t)y, stamp[0], stamp[1], at + (BLANK + y) * row_us };

            (void)fwrite(&r, sizeof r, 1, rows_file);
        }
        if (fake_on_row) {
            fake_on_row(k, y, stamp[0], (int)stamp[1], at + (BLANK + y) * row_us);
        }
    }
    fake_seen.torn += (unsigned)torn;
}

static void *scan_thread(void *arg)
{
    (void)arg;
    while (!D.stop) {
        double T = 0.0;
        const double at = fake_sync_before(fake_now(), &T) + T;

        if (T <= 0.0) {
            usleep(1000);
            continue;
        }
        fake_sleep_to(at);
        if (P->on && T == period()) {
            refresh(at, P->h / CLOCK_MHZ);
        }
    }
    return NULL;
}

static int fake_reg_pop(void *disp, int8_t plane, pop_fn cb, void *user)
{
    (void)disp, (void)plane;
    D.pop = cb;
    D.user = user;
    D.stop = 0;
    rows_open();
    if (!D.running && pthread_create(&D.thread, NULL, scan_thread, NULL) == 0) {
        D.running = 1;
    }
    return 0;
}

static int fake_push(void *disp, int8_t plane, void *fb)
{
    const int dies = asked(FAKE_PUSH);

    (void)disp, (void)plane;
    pthread_mutex_lock(&D.mu);
    if (D.queued == 64) {
        die("64 pictures wait for the display");
    }
    D.queue[D.queued].t = fake_now();
    D.queue[D.queued++].fb = fb;
    fake_seen.pushes++;
    pthread_mutex_unlock(&D.mu);
    return answered(dies, 0);
}

static int fake_blending(void *disp, int8_t plane, void *cfg)
{
    (void)disp, (void)plane;
    D.x = ((int32_t *)cfg)[4];
    D.y = ((int32_t *)cfg)[5];
    return 0;
}

static int fake_initialize(void *devices)
{
    (void)devices;
    map_state();
    if (P->refuse_init) {
        P->refuse_init--;
        return -1;
    }
    return 0;
}

static int display_device; /* it opens once in a process, as the decoder's does */
static int display_opens;

static int fake_display_open(void *dev, void **disp, uint8_t vop)
{
    static int d;

    (void)dev, (void)vop;
    map_state();
    if (P->refuse_display) {
        P->refuse_display--;
        return -1;
    }
    (void)answered(asked(FAKE_OPEN), 0);
    *disp = &d;
    return 0;
}

static int fake_display_close(void *dev, void **disp) { (void)dev; *disp = NULL; return 0; }
static int fake_plane(void *disp, uint8_t mode, int8_t *plane) { (void)disp, (void)mode; *plane = 4; return 0; }

static int fake_release(void *disp, int8_t plane)
{
    (void)disp, (void)plane;
    if (D.running) {
        D.stop = 1;
        pthread_join(D.thread, NULL);
        if (rows_file) {
            (void)fflush(rows_file);
        }
        D.running = 0;
    }
    D.shown = NULL;
    D.queued = 0;
    return 0;
}

/* ---- the decoder: one, as a second one is what has stopped the real goggles ---- */

static struct {
    int open;
    int (*strm_empty)(void *, void *), (*frame_full)(void *, void *);
    void *user;
    void *strm[16], *frame[32];
    int strms, frames;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} V = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void *decoder_thread(void *arg)
{
    (void)arg;
    for (;;) {
        void *s, *f;
        int starved = 0;

        pthread_mutex_lock(&V.mu);
        while (!V.strms || !V.frames) {
            starved |= V.strms && !V.frames;
            pthread_cond_wait(&V.cv, &V.mu);
        }
        s = V.strm[0];
        f = V.frame[0];
        V.strms--;
        V.frames--;
        memmove(V.strm, V.strm + 1, sizeof V.strm - sizeof V.strm[0]);
        memmove(V.frame, V.frame + 1, sizeof V.frame - sizeof V.frame[0]);
        pthread_mutex_unlock(&V.mu);
        fake_seen.starved += (unsigned)starved;
        usleep(fake_conf.decode_us + upto(fake_conf.decode_more_us) + (rnd() % 10u == 0u ? upto(fake_conf.decode_late_us) : 0u));
        for (int y = 0; y < (int)U32(f, FRM_H); y++) {
            const uint32_t stamp[2] = { (uint32_t)U64(s, STRM_PTS), (uint32_t)y };

            memcpy(row_at(f, y, 0), stamp, sizeof stamp);
            if (y % 2 == 0) {
                memcpy(row_at(f, y / 2, 1), stamp, sizeof stamp);
            }
        }
        U64(f, FRM_PTS) = U64(s, STRM_PTS);
        U32(f, FRM_VALID_A) = U32(f, FRM_STRIDE) * U32(f, FRM_H);
        U32(f, FRM_VALID_B) = U32(f, FRM_VALID_A) / 2;
        fake_seen.decoded++;
        (void)V.strm_empty(V.user, s);
        (void)V.frame_full(V.user, f);
    }
    return NULL;
}

static int fake_decstrm(void *vdec, void *req)
{
    void *const fb = ((void **)req)[0], *const s = ((void **)req)[1];

    (void)vdec;
    pthread_mutex_lock(&V.mu);
    if (fb) {
        for (int i = 0; i < V.frames; i++) {
            if (V.frame[i] == fb) {
                die("a buffer was given back twice");
            }
        }
        V.frame[V.frames++] = fb;
    } else {
        V.strm[V.strms++] = s;
    }
    pthread_cond_broadcast(&V.cv);
    pthread_mutex_unlock(&V.mu);
    return 0;
}

static int fake_device_open(const char *name, void *cfg, void **h)
{
    static int dev;

    *h = &dev;
    if (strcmp(name, "/dev/dji_display") == 0) {
        *h = &display_device;
        return display_opens++ ? (display_opens--, -16) : 0;
    }
    if (strncmp(name, "/dev/vdec", 9) != 0) {
        return 0;
    }
    if (V.open) {
        die("a second decoder");
    }
    V.open = 1;
    memcpy(&V.strm_empty, (uint8_t *)cfg + 8, sizeof(void *));
    memcpy(&V.frame_full, (uint8_t *)cfg + 24, sizeof(void *));
    memcpy(&V.user, (uint8_t *)cfg + 40, sizeof(void *));
    *h = &V;
    return 0;
}

static int fake_device_start(void *h, void *cfg)
{
    pthread_t t;

    (void)cfg;
    return h != &V || (pthread_create(&t, NULL, decoder_thread, NULL) == 0 && pthread_detach(t) == 0) ? 0 : -1;
}

static int fake_ok2(void *a, void *b) { (void)a, (void)b; return 0; }

static int fake_device_close(void *h)
{
    display_opens -= h == &display_device;
    return 0;
}

/* ---- the 2D unit ---- */

/* As service/fpvos_enlarge.c fills it */
typedef struct { uint32_t x, y, w, h; } rect;
typedef struct { uint32_t cap; rect crop; uint32_t more[7]; void *frame; } plane2d;
typedef struct {
    uint32_t blending;
    uint8_t software, enable[2], pad;
    plane2d plane[2];
    uint32_t cap;
    rect window;
    uint32_t format, rotate, more[9], one, pad2;
    void *out;
    uint32_t result, pad3;
    uint64_t pad4;
} param2d;

/* Does the panel read these rows of it, at any time from t0 to t1? */
static int read_within(const void *fb, int y, int rows, double t0, double t1)
{
    double T = 0.0;
    const double row = P->h / CLOCK_MHZ, last = fake_sync_before(t1, &T), from = (BLANK + D.y + y) * row, to = from + rows * row;

    if (fb != D.shown || T <= 0.0) {
        return 0;
    }
    for (int k = 0; k < 3; k++) {
        if (last - k * T + from < t1 && last - k * T + to > t0) {
            return 1;
        }
    }
    return 0;
}

static int fake_draw(void *inst, void *param)
{
    const int dies = asked(FAKE_DRAW);
    param2d *p = param;
    void *from = p->plane[0].frame, *to = p->out;
    static _Atomic int busy;
    const int crop = (p->plane[0].cap & 4u) != 0u;
    const rect src = crop ? p->plane[0].crop : (rect){ 0, 0, U32(from, FRM_W), U32(from, FRM_H) }, dst = p->window;
    const double t0 = fake_now();

    (void)inst;
    if (busy++) {
        die("two calls of the 2D unit at once");
    }
    if (((src.y | src.h | dst.y | dst.h) & 1u) || src.y + src.h > U32(from, FRM_H) || dst.y + dst.h > U32(to, FRM_H) ||
        src.w > U32(from, FRM_W) || dst.w > U32(to, FRM_W) || !src.h || !dst.h || (crop && (src.h != dst.h || src.w != dst.w))) {
        fake_seen.overrun++;
        busy--;
        return answered(dies, -22);
    }
    if (fake_conf.no_2d_shown && to == D.shown) {
        busy--;
        return answered(dies, -5);
    }
    fake_seen.draws++;
    if (fake_on_copy) {
        uint32_t stamp[2];

        memcpy(stamp, row_at(from, (int)src.y, 0), sizeof stamp);
        fake_on_copy(stamp[0], (int)stamp[1], (int)U32(from, FRM_H), (int)dst.y, (int)dst.h);
    }
    usleep(fake_conf.copy_us + (fake_conf.copy_late_us && rnd() % 100u == 0u ? upto(fake_conf.copy_late_us) : 0u));
    for (uint32_t r = 0; r < dst.h; r++) {
        const int y = (int)(src.y + (crop ? r : r * src.h / dst.h)), d = (int)(dst.y + r);
        uint8_t *a = row_at(from, y, 0), *b = row_at(to, d, 0);

        memcpy(b, a, 64);
        b[dst.w - 1u] = a[src.w - 1u];
        if (d % 2 == 0) {
            memcpy(row_at(to, d / 2, 1), row_at(from, y / 2, 1), 64);
        }
        if (r % 16u == 15u) {
            usleep((useconds_t)(16.0 * fake_conf.copy_row_us));
        }
    }
    if (read_within(to, (int)dst.y, (int)dst.h, t0, fake_now())) {
        fake_seen.raced++;
    }
    p->result = 0;
    busy--;
    return answered(dies, 0);
}

static int fake_2d_create(void *dev, const uint8_t *cfg, void **inst) { (void)cfg; *inst = dev; return 0; }
static int fake_2d_open(void *zero, void **dev) { *dev = zero; return 0; }

/* ---- the libraries ---- */

static int lib;

void *__wrap_dlopen(const char *name, int flags)
{
    return !strcmp(name, "libduml_hal.so") || !strcmp(name, "libduml_vcodec.so") ? (void *)&lib : __real_dlopen(name, flags);
}

char *__wrap_dlerror(void) { return __real_dlerror(); }

void *__wrap_dlsym(void *handle, const char *name)
{
    static const struct { const char *name; void *f; } F[] = {
#define S(n, f) { "duss_hal_" n, (void *)(intptr_t)(f) }
        S("initialize", fake_initialize), S("device_open", fake_device_open), S("device_start", fake_device_start),
        S("device_stop", fake_ok2), S("device_close", fake_device_close), S("mem_alloc", fake_mem_alloc), S("mem_map", fake_mem_map),
        S("mem_free", fake_mem_free), S("vdec_decstrm", fake_decstrm), S("display_open", fake_display_open),
        S("display_close", fake_display_close), S("display_aquire_plane", fake_plane), S("display_release_plane", fake_release),
        S("display_register_frame_cycle_callback", fake_reg_pop), S("display_push_frame", fake_push),
        S("display_plane_blending_set", fake_blending), S("display_wait_sync_signal", fake_wait_sync),
        S("display_timing_detail_get", fake_timing_get), S("display_timing_detail_set", fake_timing_set),
        S("display_timing_set", fake_mode_set), S("display_output_ctrl", fake_output),
        S("attach_vdec", fake_ok2), S("detach_vdec", fake_ok2), S("attach_ion_mem", fake_ok2), S("detach_ion_mem", fake_ok2),
        S("attach_disp", fake_ok2), S("detach_disp", fake_ok2),
        S("2d_draw", fake_draw), S("2d_device_open", fake_2d_open), S("2d_create_instance", fake_2d_create),
#undef S
    };

    if (handle != (void *)&lib) {
        return __real_dlsym(handle, name);
    }
    if ((fake_conf.no_sync && !strcmp(name, "duss_hal_display_wait_sync_signal")) || (fake_conf.no_2d && !strncmp(name, "duss_hal_2d_", 12))) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof F / sizeof F[0]; i++) {
        if (!strcmp(F[i].name, name)) {
            return F[i].f;
        }
    }
    return NULL;
}
