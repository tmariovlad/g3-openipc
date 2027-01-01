/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* oipc_beam.h against a panel that is gone through row by row */
#undef NDEBUG
#include "oipc_beam.h"
#include "oipc_strips.h"

#include <assert.h>
#include <stdio.h>

static unsigned seed = 3u;
static double rnd(void)
{
    seed = seed * 1103515245u + 12345u;
    return (double)(seed >> 8 & 0xffffu) / 65536.0;
}

/* Is any of the rows read while they are written? By going through all of them, in all refreshes near by */
static int clash(double sync, int h, int v, int from, int to, double t0, double t1)
{
    for (int k = -3; k <= 3; k++) {
        for (int y = from; y < to; y++) {
            const double t = sync + ((double)k * v + 16 + y) * h / 237.6;

            if (t + h / 237.6 > t0 && t < t1) {
                return 1;
            }
        }
    }
    return 0;
}

static void windows(const struct oipc_strips *s, int h, int v)
{
    const int place = (1080 - s->rows) / 2 & ~1;
    struct oipc_beam b = { 0 };
    int waited = 0;

    assert(oipc_strips_valid(s));
    oipc_beam_set(&b, h, v, 1e9);
    for (int i = 0; i < 20000; i++) {
        const int k = i % s->count, from = place + oipc_strips_seam(s, k), to = place + oipc_strips_seam(s, k + 1);
        const double now = 1e9 + (rnd() - 0.5) * 2.0 * b.period, cost = 100.0 + rnd() * 1000.0;
        const double at = oipc_beam_write(&b, from, to, cost, now);

        assert(at >= now && at < now + b.period);
        assert(!clash(1e9, h, v, from, to, at - OIPC_BEAM_AFTER + 1.0, at + cost + OIPC_BEAM_BEFORE - 1.0));
        assert(!oipc_beam_read_between(&b, from, to, at, at + cost));
        assert(at + cost + OIPC_BEAM_BEFORE <= oipc_beam_next(&b, from, at) + 1e-3);
        if (at > now) { /* not waited for nothing: it would have been read on the way */
            waited++;
            assert(clash(1e9, h, v, from, to, now - OIPC_BEAM_AFTER, now + cost + OIPC_BEAM_BEFORE));
        }
        assert(oipc_beam_read_between(&b, from, to, now, now + cost) == clash(1e9, h, v, from, to, now, now + cost));
    }
    assert(waited > 2000 && waited < 15000);
}

int main(void)
{
    static const struct oipc_strips sizes[] = {
        { 4, 1600, 224, 896, { 0, 224, 448, 672 } }, { 2, 1600, 448, 896, { 0, 448 } },
        { 4, 1600, 240, 896, { 0, 208, 432, 656 } }, { 4, 1280, 192, 720, { 0, 176, 352, 528 } },
        { 4, 640, 128, 480, { 0, 112, 224, 352 } }, { 3, 640, 160, 480, { 0, 160, 320, 0 } },
        { 2, 1920, 544, 1080, { 0, 536, 0, 0 } },
    };
    struct oipc_beam b = { 0 };
    double t = 7e8;

    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        windows(&sizes[i], 2135, 1112); /* its own 100 Hz */
        windows(&sizes[i], 2135, 1236); /* 90 */
        windows(&sizes[i], 2363, 1112); /* 90 with slow rows */
        windows(&sizes[i], 3465, 1144); /* 60 */
    }
    puts("windows: ok");

    /* a whole picture cannot be written at once between two readings of it */
    oipc_beam_set(&b, 2135, 1112, 1e9);
    assert(oipc_beam_write(&b, 0, 1080, 1000.0, 1e9) < 0.0);

    /* the sync followed through late wake-ups, then a panel that runs otherwise */
    oipc_beam_set(&b, 2135, 1236, 0.0);
    assert(!oipc_beam_known(&b));
    for (int i = 0; i < 3000; i++, t += b.period) {
        oipc_beam_seen(&b, t + (rnd() < 0.05 ? rnd() * 4000.0 : rnd() * 60.0));
        assert(i < 200 || (oipc_beam_known(&b) && fabs(remainder(b.sync - t, b.period)) < 120.0));
    }
    t += 4000.0;
    for (int i = 0; i < 60; i++, t += b.period) {
        oipc_beam_seen(&b, t + rnd() * 60.0);
    }
    assert(oipc_beam_known(&b) && fabs(remainder(b.sync - t, b.period)) < 120.0);
    puts("oipc_beam_test: ok");
    return 0;
}
