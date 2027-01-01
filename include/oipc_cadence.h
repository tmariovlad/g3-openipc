/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * The camera's rhythm, measured from when its pictures come: a period, and a grid of times that are a whole number of
 * periods apart. fpvos_panel.h locks the panel to that grid.
 *
 * The rate that is set on the camera does not do: one that is set to 90 pictures a second was seen to make 90.4, which is a
 * whole picture in two and a half seconds. Nor does the stream tell when a picture was captured. So the grid is laid
 * through the earliest arrivals of each second: a picture comes late for many reasons, and early for none.
 *
 * Pictures may have numbers (those that come in strips); else each is given the next place on the grid that fits.
 * Plain arithmetic, no clock: times in us.
 */
#ifndef OIPC_CADENCE_H
#define OIPC_CADENCE_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define OIPC_CADENCE_FIRST   128u     /* arrivals for the first look at the rate */
#define OIPC_CADENCE_SECONDS 32u      /* the line goes through the last so many */
#define OIPC_CADENCE_CLEAR   0.35     /* how much alike the arrivals' phases must be, 0 to 1: 128 at random give about 0.2 */
#define OIPC_CADENCE_OFF     1500.0   /* the earliest of a second so far from the grid: it is not the same rhythm */
#define OIPC_CADENCE_BAD     2        /* seconds in a row */
#define OIPC_CADENCE_YOUNG   5u       /* a line through fewer seconds runs off by itself, by up to 1 ms a second: then a quarter of a
                                       * period is allowed */
#define OIPC_CADENCE_EARLY   0.25     /* of a period: a picture without a number may be so much before its place */
#define OIPC_CADENCE_GONE    10e6     /* after so long without a picture all is measured anew */
#define OIPC_CADENCE_JUMP    1e6      /* a number that belongs to a time so far off: they are counted anew */
#define OIPC_CADENCE_SLOWEST 50000.0  /* us a picture; slower is no video */

struct oipc_cadence {
    double first[OIPC_CADENCE_FIRST];  /* arrivals until the rate is known */
    double first_n[OIPC_CADENCE_FIRST]; /* their numbers, if they have any */
    unsigned firsts;
    int numbered;
    uint64_t zero;                     /* the number that counts as 0 */

    int valid;
    unsigned times;                    /* how often it was found: a change says that it is another */
    double period, phase;              /* picture n belongs to phase + n * period */
    double last_t, last_n;

    double from;                       /* the second that is being looked at */
    double off[OIPC_CADENCE_FIRST], off_n[OIPC_CADENCE_FIRST]; /* its arrivals, as their distance from the grid */
    unsigned in_second;
    int bad;
    double line_n[OIPC_CADENCE_SECONDS], line_t[OIPC_CADENCE_SECONDS];
    unsigned lines;
};

static inline void oipc_cadence_forget(struct oipc_cadence *c)
{
    const unsigned times = c->times;

    memset(c, 0, sizeof *c);
    c->times = times;
}

static inline double oipc_cadence_at(const struct oipc_cadence *c, double n) { return c->phase + n * c->period; }

/* How well times fit to a period: the length of the mean of their phases as unit vectors; *angle is its direction */
static inline double oipc_cadence_fit(const double *t, unsigned n, double period, double *angle)
{
    double x = 0.0, y = 0.0;

    for (unsigned i = 0; i < n; i++) {
        const double a = fmod(t[i] - t[0], period) * (6.283185307179586 / period);

        x += cos(a);
        y += sin(a);
    }
    *angle = atan2(y, x);
    return sqrt(x * x + y * y) / n;
}

/* The line through points: t = *at0 + n * *per */
static inline void oipc_cadence_line(const double *n, const double *t, unsigned m, double *at0, double *per)
{
    double mn = 0.0, mt = 0.0, nn = 0.0, nt = 0.0;

    for (unsigned i = 0; i < m; i++) {
        mn += n[i] / m;
        mt += t[i] / m;
    }
    for (unsigned i = 0; i < m; i++) {
        nn += (n[i] - mn) * (n[i] - mn);
        nt += (n[i] - mn) * (t[i] - mt);
    }
    if (nn > 0.0) {
        *per = nt / nn;
    }
    *at0 = mt - mn * *per;
}

/* Which of them is early, but not the earliest: a picture that is later than most of a period is taken for the next one, and
 * too early. One in ten is still before it. */
static inline unsigned oipc_cadence_low(const double *x, unsigned n)
{
    unsigned at = 0;

    for (unsigned i = 0; i < n; i++) {
        unsigned before = 0;

        for (unsigned k = 0; k < n; k++) {
            before += x[k] < x[i] || (x[k] == x[i] && k < i);
        }
        if (before == n / 10u) {
            at = i;
        }
    }
    return at;
}

/* The first look. Without numbers a lost picture makes the mean distance longer than the period, so periods from there down
 * are tried; one of half the length would fit as well, so they end well above that. */
static inline int oipc_cadence_begin(struct oipc_cadence *c)
{
    const double *t = c->first, mean = (t[OIPC_CADENCE_FIRST - 1u] - t[0]) / (OIPC_CADENCE_FIRST - 1u);
    double best = 0.0, period = 0.0, angle = 0.0, a;

    if (c->numbered) {
        oipc_cadence_line(c->first_n, t, OIPC_CADENCE_FIRST, &a, &period);
        best = oipc_cadence_fit(t, OIPC_CADENCE_FIRST, period, &angle);
    } else {
        for (double p = mean * 1.02; p > mean * 0.6; p *= 0.9988) {
            const double r = oipc_cadence_fit(t, OIPC_CADENCE_FIRST, p, &a);

            if (r > best) {
                best = r;
                period = p;
            }
        }
        for (double p = period * 1.0015, to = period * 0.9985; p > to; p -= period * 1e-4) {
            const double r = oipc_cadence_fit(t, OIPC_CADENCE_FIRST, p, &a);

            if (r >= best) {
                best = r;
                period = p;
                angle = a;
            }
        }
    }
    if (best < OIPC_CADENCE_CLEAR || period <= 1000.0 || period > OIPC_CADENCE_SLOWEST) {
        return 0;
    }
    /* Good enough to tell which picture is which: now the line through them */
    for (unsigned i = 0; !c->numbered && i < OIPC_CADENCE_FIRST; i++) {
        c->first_n[i] = floor((t[i] - t[0]) / period - angle / 6.283185307179586 + 0.5);
    }
    c->period = period;
    oipc_cadence_line(c->first_n, t, OIPC_CADENCE_FIRST, &c->phase, &c->period);
    /* That is the middle of the arrivals, but the grid is where they begin */
    for (unsigned i = 0; i < OIPC_CADENCE_FIRST; i++) {
        c->off[i] = t[i] - oipc_cadence_at(c, c->first_n[i]);
    }
    c->phase += c->off[oipc_cadence_low(c->off, OIPC_CADENCE_FIRST)];
    return 1;
}

static inline void oipc_cadence_second(struct oipc_cadence *c, double t)
{
    const unsigned at = oipc_cadence_low(c->off, c->in_second), few = c->in_second < 20u;
    const double low = c->off[at], n = c->off_n[at];
    double angle;
    /* Another rate may have some of its pictures on this grid too: with 60 instead of 90 it is every second one */
    const double alike = few ? 1.0 : oipc_cadence_fit(c->off, c->in_second, c->period, &angle);

    c->from = t;
    c->in_second = 0;
    if (few) { /* that says nothing */
        return;
    }
    if (alike < OIPC_CADENCE_CLEAR || fabs(low) > (c->lines < OIPC_CADENCE_YOUNG ? c->period / 4.0 : OIPC_CADENCE_OFF)) {
        if (++c->bad >= OIPC_CADENCE_BAD) {
            oipc_cadence_forget(c);
        }
        return;
    }
    c->bad = 0;
    c->line_n[c->lines % OIPC_CADENCE_SECONDS] = n;
    c->line_t[c->lines % OIPC_CADENCE_SECONDS] = oipc_cadence_at(c, n) + low;
    c->lines++;
    if (c->lines >= 2u) {
        oipc_cadence_line(c->line_n, c->line_t, c->lines < OIPC_CADENCE_SECONDS ? c->lines : OIPC_CADENCE_SECONDS, &c->phase, &c->period);
    }
}

/*
 * A picture came at t. `number`: its own, which goes up by one a picture; 0: it has none. Returns 1 if the grid is known, and
 * the picture's time on it in *grid.
 */
static inline int oipc_cadence_add(struct oipc_cadence *c, double t, uint64_t number, double *grid)
{
    double n;

    if (c->last_t != 0.0 && (t - c->last_t > OIPC_CADENCE_GONE || t < c->last_t || (number && number < c->zero) ||
                             (number != 0u) != (c->numbered != 0) ||
                             (number && c->valid && fabs(t - oipc_cadence_at(c, (double)(number - c->zero))) > OIPC_CADENCE_JUMP))) {
        oipc_cadence_forget(c);
    }
    if (c->last_t == 0.0) {
        c->numbered = number != 0u;
        c->zero = number;
    }
    if (!c->valid) {
        if (c->firsts && t - c->last_t > 1e6) {
            c->firsts = 0u;
            c->zero = number;
        }
        c->last_t = t;
        c->first[c->firsts] = t;
        c->first_n[c->firsts++] = (double)(number - c->zero);
        if (c->firsts < OIPC_CADENCE_FIRST) {
            return 0;
        }
        c->valid = oipc_cadence_begin(c);
        if (!c->valid) { /* half of them are kept for the next try */
            c->firsts /= 2u;
            memmove(c->first, c->first + c->firsts, c->firsts * sizeof c->first[0]);
            memmove(c->first_n, c->first_n + c->firsts, c->firsts * sizeof c->first_n[0]);
            return 0;
        }
        c->times++;
        c->from = t;
    }
    c->last_t = t;
    n = c->numbered ? (double)(number - c->zero) : floor((t - c->phase) / c->period + OIPC_CADENCE_EARLY);
    if (c->in_second < OIPC_CADENCE_FIRST) {
        c->off[c->in_second] = t - oipc_cadence_at(c, n);
        c->off_n[c->in_second++] = n;
    }
    c->last_n = n;
    if (t - c->from >= 1e6) {
        oipc_cadence_second(c, t);
        if (!c->valid) {
            return 0;
        }
    }
    *grid = oipc_cadence_at(c, n);
    return 1;
}

/* The place on the grid of the picture with this number; only for pictures with numbers */
static inline double oipc_cadence_of(const struct oipc_cadence *c, uint64_t number)
{
    return oipc_cadence_at(c, (double)(int64_t)(number - c->zero));
}

#endif /* OIPC_CADENCE_H */
