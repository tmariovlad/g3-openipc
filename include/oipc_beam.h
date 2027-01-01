/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Where the panel reads: when may rows of the picture on the panel be written, so that it never reads them half old and
 * half new?
 *
 * The panel reads row y of its 1080 a fixed time after each sync, 16 rows and y more of them. That and the way the sync is
 * followed (wake-ups come late, never early) are as OpenOFDM's view/genlock.h and view/beam.h say, which were measured on
 * goggles. Plain arithmetic, no clock: times in us.
 */
#ifndef OIPC_BEAM_H
#define OIPC_BEAM_H

#include <math.h>

#ifndef OIPC_BEAM_BLANK /* a test has it wrong on purpose */
#define OIPC_BEAM_BLANK   16      /* rows from the sync to the first one shown */
#endif
#define OIPC_BEAM_CLOCK   237.6   /* pixels a us */
#define OIPC_BEAM_STEADY  10      /* syncs in their place before it counts */
#define OIPC_BEAM_BEFORE  500.0   /* rows are written so long before the panel reads them, */
#define OIPC_BEAM_AFTER   200.0   /* or so long after */
#define OIPC_BEAM_STRAY   1500.0  /* a sync so far from its place is not one of this row */
#define OIPC_BEAM_STRAYS  20      /* so many: it is another rhythm */

struct oipc_beam {
    double sync;    /* a recent one */
    double period;
    double row;     /* a row of the panel, us */
    int steady, strays;
};

/* The panel has this timing from now on, pixels in a row and rows, blanking included; `sync`: one that is known, or 0 */
static inline void oipc_beam_set(struct oipc_beam *b, int h, int v, double sync)
{
    b->row = h / OIPC_BEAM_CLOCK;
    b->period = b->row * v;
    b->sync = sync;
    b->strays = 0;
    b->steady = sync != 0.0 ? OIPC_BEAM_STEADY : 0;
}

/* A wait for the sync ended at t */
static inline void oipc_beam_seen(struct oipc_beam *b, double t)
{
    const double k = floor((t - b->sync) / b->period + 0.5), e = t - b->sync - k * b->period;

    if (b->sync == 0.0) {
        b->sync = t;
        b->steady = 1;
        return;
    }
    if (fabs(e) < OIPC_BEAM_STRAY) {
        b->sync += k * b->period + e * (e < 0.0 ? 0.3 : 0.03);
        b->strays = 0;
        b->steady += b->steady < OIPC_BEAM_STEADY;
        return;
    }
    if (++b->strays >= OIPC_BEAM_STRAYS) {
        b->sync = t;
        b->strays = 0;
        b->steady = 1;
    }
}

static inline int oipc_beam_known(const struct oipc_beam *b) { return b->steady >= OIPC_BEAM_STEADY; }

/* From a sync until the panel reads its row y (0: the first one shown) */
static inline double oipc_beam_reads(const struct oipc_beam *b, int y) { return (OIPC_BEAM_BLANK + y) * b->row; }

/* When does the panel read its row y the next time after t? */
static inline double oipc_beam_next(const struct oipc_beam *b, int y, double t)
{
    const double first = b->sync + oipc_beam_reads(b, y);

    return first + (floor((t - first) / b->period) + 1.0) * b->period;
}

/* When may the panel's rows from a to b - 1 be written, which takes `cost`: the earliest time from `now` on. -1: never, it
 * reads them again before that is done. */
static inline double oipc_beam_write(const struct oipc_beam *b, int from, int to, double cost, double now)
{
    const double first = oipc_beam_reads(b, from), last = oipc_beam_reads(b, to);
    /* the last refresh that begins to read them before the writing would be done */
    const double sync = b->sync + floor((now + cost + OIPC_BEAM_BEFORE - b->sync - first) / b->period) * b->period;
    const double after = sync + last + OIPC_BEAM_AFTER;

    if (cost + OIPC_BEAM_BEFORE + OIPC_BEAM_AFTER + last - first > b->period) {
        return -1.0;
    }
    return now >= after ? now : after;
}

/* Did the panel read any of these rows between t0 and t1? */
static inline int oipc_beam_read_between(const struct oipc_beam *b, int from, int to, double t0, double t1)
{
    const double first = oipc_beam_reads(b, from), last = oipc_beam_reads(b, to);
    const double sync = b->sync + floor((t1 - b->sync - first) / b->period) * b->period;

    return sync + last > t0;
}

#endif /* OIPC_BEAM_H */
