/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A made-up camera and radio link against oipc_cadence.h: is its rate found, and noticed when it changes? */
#undef NDEBUG
#include "oipc_cadence.h"

#include <assert.h>
#include <stdio.h>

static unsigned seed = 5u;
static double rnd(void)
{
    seed = seed * 1103515245u + 12345u;
    return (double)(seed >> 8 & 0xffffu) / 65536.0;
}

struct link {
    double period, jitter; /* each picture comes 0 to so much late, */
    double late;           /* one in 50 so much later still, */
    double lost;           /* and this part never */
    int numbered;
};

struct cam { double t, before; uint64_t n; };

/* So many seconds of it. Returns how far the grid is from the truth at the end: the time of the last picture on it, less when it
 * would have come at the earliest; 1e9: there is no grid */
static double play(struct oipc_cadence *c, struct cam *cam, const struct link *l, double seconds)
{
    double off = 1e9;

    for (const double end = cam->t + seconds * 1e6; cam->t < end; cam->t += l->period, cam->n++) {
        double grid = 0.0, came = cam->t + rnd() * l->jitter + (rnd() < 0.02 ? l->late : 0.0);

        if (rnd() < l->lost) {
            continue;
        }
        came = came < cam->before + 200.0 ? cam->before + 200.0 : came; /* one after the other */
        cam->before = came;
        if (oipc_cadence_add(c, came, l->numbered ? cam->n : 0u, &grid)) {
            off = l->numbered ? grid - cam->t : remainder(grid - cam->t, l->period);
        } else {
            off = 1e9;
        }
    }
    return off;
}

static void rates(void)
{
    static const double hz[] = { 59.94, 60.3, 90.0, 90.42, 98.7, 120.0 };

    for (unsigned i = 0; i < 6u * 2u * 3u; i++) {
        const struct link l = { .period = 1e6 / hz[i % 6u], .numbered = i / 6u % 2u, .jitter = 1000.0 + 1500.0 * (i / 12u),
                                .late = 6000.0, .lost = 0.02 * (i / 12u) };
        struct oipc_cadence c = { 0 };
        struct cam cam = { .t = 5e9, .n = 17 };
        double off;

        (void)play(&c, &cam, &l, 3.0);
        assert(c.valid && c.times == 1u);
        assert(fabs(c.period / l.period - 1.0) < 2e-3);
        off = play(&c, &cam, &l, 40.0);
        assert(c.valid && c.times == 1u);
        printf("  %6.2f Hz, %4.1f ms jitter, %.0f %% lost, %s: %+.1f ppm, grid %+.0f us\n", hz[i % 6u], l.jitter / 1e3, l.lost * 100.0,
               l.numbered ? "numbered" : "counted ", (c.period / l.period - 1.0) * 1e6, off);
        assert(fabs(c.period / l.period - 1.0) < 15e-6);
        assert(off > -100.0 && off < 0.2 * l.jitter + 100.0); /* a tenth of the pictures come before the grid */
    }
    puts("rates: ok");
}

/* Pictures without a rhythm have no grid */
static void noise(void)
{
    struct oipc_cadence c = { 0 };
    double t = 1e9, grid;

    for (int i = 0; i < 5000; i++) {
        t += 2000.0 + rnd() * 18000.0;
        assert(!oipc_cadence_add(&c, t, 0u, &grid));
    }
    puts("noise: ok");
}

/* Another rate, the same at another time, a stream that starts anew: noticed, and measured anew. A pause is not: the camera went on. */
static void changes(int numbered)
{
    struct link l = { .period = 1e6 / 90.42, .jitter = 2000.0, .late = 6000.0, .numbered = numbered };
    struct oipc_cadence c = { 0 };
    struct cam cam = { .t = 5e9, .n = 1000 };

    (void)play(&c, &cam, &l, 20.0);
    assert(c.valid && c.times == 1u);

    cam.t += 450.0 * l.period; /* five seconds without radio */
    cam.n += 450u;
    assert(fabs(play(&c, &cam, &l, 5.0)) < 400.0 && c.times == 1u);

    l.period = 1e6 / 60.0;
    (void)play(&c, &cam, &l, 8.0);
    assert(c.valid && c.times == 2u && fabs(c.period / l.period - 1.0) < 1e-4);

    cam.t += 0.45 * l.period; /* the camera was switched off and on, quickly */
    (void)play(&c, &cam, &l, 10.0);
    assert(c.valid && c.times == 3u && fabs(play(&c, &cam, &l, 5.0)) < 400.0);

    cam.t += 12e6;
    (void)play(&c, &cam, &l, 1.0);
    assert(!c.valid);
    (void)play(&c, &cam, &l, 5.0);
    assert(c.valid && c.times == 4u);

    cam.n = 1u; /* numbers from the beginning */
    (void)play(&c, &cam, &l, 1.0);
    assert(c.valid == !numbered);
    (void)play(&c, &cam, &l, 5.0);
    assert(c.valid);
    printf("changes, %s: ok\n", numbered ? "numbered" : "counted");
}

/* The air unit starts anew, and its numbers go on far ahead: the old grid says nothing about them, from the first one on */
static void jumps(void)
{
    struct link l = { .period = 1e6 / 90.42, .jitter = 2000.0, .late = 6000.0, .numbered = 1 };
    struct oipc_cadence c = { 0 };
    struct cam cam = { .t = 5e9, .n = 1000 };

    (void)play(&c, &cam, &l, 20.0);
    assert(c.valid && c.times == 1u);
    cam.n += 131072u;
    (void)play(&c, &cam, &l, 0.05);
    assert(!c.valid);
    (void)play(&c, &cam, &l, 10.0);
    assert(c.valid && c.times == 2u && fabs(play(&c, &cam, &l, 5.0)) < 400.0);
    puts("numbers that jump: ok");
}

/* Two pictures in the time of three: every second one is where the old rhythm has one as well */
static void harmonic(int numbered, double from, double to)
{
    struct link l = { .period = 1e6 / from, .jitter = 2000.0, .late = 6000.0, .numbered = numbered };
    struct oipc_cadence c = { 0 };
    struct cam cam = { .t = 5e9, .n = 1000 };

    (void)play(&c, &cam, &l, 20.0);
    assert(c.valid && c.times == 1u);
    l.period = 1e6 / to;
    (void)play(&c, &cam, &l, 15.0);
    assert(c.valid && c.times == 2u && fabs(c.period / l.period - 1.0) < 1e-4);
    printf("harmonic, %.0f to %.0f, %s: ok\n", from, to, numbered ? "numbered" : "counted");
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    rates();
    noise();
    changes(0);
    changes(1);
    jumps();
    harmonic(1, 90.0, 60.0);
    harmonic(0, 90.0, 60.0);
    harmonic(0, 60.0, 90.0);
    harmonic(0, 60.0, 120.0);
    puts("oipc_cadence_test: ok");
    return 0;
}
