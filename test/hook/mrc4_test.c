// SPDX-License-Identifier: AGPL-3.0-or-later
/* The combining of four antennas (ap_mrc4.h) on bursts with noise between them: weights, level, and the arithmetic against
 * the plain sum. Built for the radio core's instruction set it tests the assembly. No floating point, a fixed seed. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ap_mrc4.h"

#define RECS 92160u             /* the ring: 3 ms */
#define N    15864u             /* a frame */

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

static int8_t ring[RECS][4][2] __attribute__((aligned(32)));
static uint8_t out[2u * N] __attribute__((aligned(32)));
static uint32_t rnd_x = 1u;
static uint32_t rnd(void) { rnd_x ^= rnd_x << 13; rnd_x ^= rnd_x >> 17; rnd_x ^= rnd_x << 5; return rnd_x; }
/* about normal, rms a / 2 */
static int32_t gauss(int32_t a) { int32_t s = 0; for (int i = 0; i < 12; i++) s += (int32_t)(rnd() >> 16 & 1023u); return (s - 6138) * a / 2048; }
static int8_t sat(int32_t v) { return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }

typedef struct { int32_t r[4], i[4]; } chan_t;              /* Q8 */
static chan_t channel(void)
{
    chan_t g;
    for (int a = 0; a < 4; a++) { g.r[a] = gauss(256); g.i[a] = gauss(256); }
    return g;
}

/* records from..to: noise of rms noise / 2 a part, and with g a signal of rms amp / 2 a part before the channel */
static void fill(uint32_t from, uint32_t to, int32_t noise, const chan_t *g, int32_t amp)
{
    for (uint32_t k = from; k < to; k++) {
        const int32_t si = g ? gauss(amp * 16) : 0, sq = g ? gauss(amp * 16) : 0;
        for (int a = 0; a < 4; a++) {
            const int32_t i = g ? (g->r[a] * si - g->i[a] * sq) / 4096 : 0, q = g ? (g->r[a] * sq + g->i[a] * si) / 4096 : 0;
            ring[k % RECS][a][0] = sat(i + gauss(noise));
            ring[k % RECS][a][1] = sat(q + gauss(noise));
        }
    }
}

/* what a signal sent through g is multiplied with at record k of the frame */
static uint32_t through(const ap_mrc4_t *m, uint32_t k, const chan_t *g, int64_t *r, int64_t *i)
{
    const ap_mrc4_seg_t *s = m->seg;
    int64_t w = 0;
    while (s->end <= k) s++;
    *r = *i = 0;
    for (int a = 0; a < 4; a++) {
        const int32_t wr = (int16_t)(s->w[a / 2] >> (a % 2 * 16)), wi = (int16_t)(s->w[2 + a / 2] >> (a % 2 * 16));
        *r += (int64_t)wr * g->r[a] - (int64_t)wi * g->i[a];
        *i += (int64_t)wr * g->i[a] + (int64_t)wi * g->r[a];
        w += wr * wr + wi * wi;
    }
    return (uint32_t)w;
}

/* what the weights get of the most the channel offers, in 1/1000 */
static uint32_t gain(const ap_mrc4_t *m, uint32_t k, const chan_t *g)
{
    int64_t r, i, h = 0;
    const uint32_t w = through(m, k, g, &r, &i);
    for (int a = 0; a < 4; a++) h += (int64_t)g->r[a] * g->r[a] + (int64_t)g->i[a] * g->i[a];
    return (uint32_t)(1000 * (r * r + i * i) / ((int64_t)w * h));
}

/* the step in it from record a to record b, squared, in 1/1000 of its square: 10 is 20 dB down */
static uint32_t jump(const ap_mrc4_t *m, uint32_t a, uint32_t b, const chan_t *g)
{
    int64_t r, i, r2, i2;
    (void)through(m, a, g, &r, &i);
    (void)through(m, b, g, &r2, &i2);
    return (uint32_t)(1000 * ((r2 - r) * (r2 - r) + (i2 - i) * (i2 - i)) / (r * r + i * i + 1));
}

static void frame(ap_mrc4_t *m, uint32_t at, uint32_t n)
{
    ap_mrc4_frame(m, (const uint32_t *)(const void *)ring, sizeof(ring), at * AP_MRC4_REC, n);
}
static void combine(const ap_mrc4_t *m, uint32_t at, uint32_t n, uint8_t *to)
{
    ap_mrc4_iq88_ring(m->seg, m->shift, (const uint32_t *)(const void *)ring, sizeof(ring), at * AP_MRC4_REC, 0u, n, to);
}

/* A burst in an eighth of a frame, at its start, in the middle or at its end, after a frame of noise */
static void weights(void)
{
    uint32_t low = 0u, sum = 0u, least = 1000u;
    enum { TRIALS = 96 };
    for (uint32_t t = 0; t < TRIALS; t++) {
        ap_mrc4_t m;
        const chan_t g = channel();
        const uint32_t len = N / 8u, at = N + (N - len) / 2u * (t % 3u);
        ap_mrc4_reset(&m);
        fill(0u, 2u * N, 6, NULL, 0);
        fill(at, at + len, 6, &g, 14);
        frame(&m, 0u, N);
        frame(&m, N, N);
        const uint32_t x = gain(&m, at - N + len / 2u, &g);
        sum += x; low += x < 800u;
        if (x < least) least = x;
    }
    printf("mrc4_test: a burst in 1/8 of a frame: mean gain %u/1000 of the best, %u of %u under 800, least %u\n",
           (unsigned)(sum / TRIALS), (unsigned)low, (unsigned)TRIALS, (unsigned)least);
    CHECK(sum / TRIALS >= 950u, "%u", (unsigned)(sum / TRIALS));
    CHECK(low <= TRIALS / 20u, "%u", (unsigned)low);
}

/* A strong station's packet and, 16 us later, a weak one's: each with its own weights, from before it begins to its end */
static void two(void)
{
    enum { TRIALS = 64 };
    uint32_t sum[2] = { 0u, 0u }, low = 0u, early = 0u;
    for (uint32_t t = 0; t < TRIALS; t++) {
        const chan_t g[2] = { channel(), channel() };
        const uint32_t gap = 492u, len = 5000u, at = 1000u + rnd() % 4000u, second = t & 1u;   /* the weak one's place */
        ap_mrc4_t m;
        ap_mrc4_reset(&m);
        fill(0u, N, 4, NULL, 0);
        fill(at, at + len, 4, &g[0], second ? 60 : 20);
        fill(at + len + gap, at + 2u * len + gap, 4, &g[1], second ? 20 : 60);
        frame(&m, 0u, N);
        for (uint32_t b = 0; b < 2u; b++) {
            const uint32_t from = at + b * (len + gap), x = gain(&m, from, &g[b]);
            sum[b != second] += x;
            low += x < 800u;
            early += jump(&m, from, from + len - 65u, &g[b]) > 10u;      /* the last 2 us: a step there is in the last symbol's end only */
        }
    }
    printf("mrc4_test: two stations 16 us apart: gain %u/1000 for the weak one, %u for the strong one, %u of %u under 800, "
           "%u with a step inside\n", (unsigned)(sum[0] / TRIALS), (unsigned)(sum[1] / TRIALS), (unsigned)low, 2u * TRIALS, (unsigned)early);
    CHECK(sum[0] / TRIALS >= 940u && sum[1] / TRIALS >= 940u, "%u %u", (unsigned)sum[0], (unsigned)sum[1]);
    CHECK(low <= TRIALS / 10u, "%u", (unsigned)low);
    CHECK(early <= TRIALS / 20u, "%u packets", (unsigned)early);
}

/* A signal that goes on over the ends of frames, for longer than its first weights are kept too: the next frame's weights give
 * it the same phase and size, also when two antennas are equally strong and now this, now that one is ahead */
static void joined(void)
{
    enum { TRIALS = 64 };
    uint32_t steps = 0u;
    ap_mrc4_t m;
    ap_mrc4_reset(&m);
    for (uint32_t t = 0; t < TRIALS; t++) {
        chan_t g = channel();
        g.r[3] = g.i[1]; g.i[3] = g.r[1];
        fill(0u, N, 4, NULL, 0);
        frame(&m, 0u, N);
        fill(0u, RECS, 4, &g, 40);
        frame(&m, N, N);
        for (uint32_t k = 0; k < 6u; k++) {
            const ap_mrc4_t was = m;
            int64_t r, i, r2, i2;
            frame(&m, (k + 2u) * N % RECS, N);
            (void)through(&was, N - 1u, &g, &r, &i);
            (void)through(&m, 0u, &g, &r2, &i2);
            steps += 1000 * ((r2 - r) * (r2 - r) + (i2 - i) * (i2 - i)) / (r * r + i * i + 1) > 10;
        }
    }
    CHECK(steps == 0u, "%u of %u ends of a frame", (unsigned)steps, 6u * TRIALS);
}

/* A packet keeps the weights it began with over the end of a frame, for its channel was measured with them. What is sent by
 * another station, or after a pause, does not get them, nor does a signal that never ends keep them for good */
static void kept(void)
{
    enum { TRIALS = 16 };
    uint32_t same = 0u, next = 0u, low = 0u, stale = 0u, jumped = 0u, ended = 0u;
    for (uint32_t t = 0; t < TRIALS; t++) {
        const chan_t g[2] = { channel(), channel() };
        ap_mrc4_t m;
        ap_mrc4_reset(&m);
        fill(0u, 4u * N, 4, NULL, 0);
        fill(5000u, 2u * N + 5000u, 4, &g[0], 60);
        fill(3u * N - 4000u - t * 20u, 3u * N - 240u, 4, &g[0], 60);
        fill(3u * N + 250u, 3u * N + 6000u, 4, &g[1], 60);
        frame(&m, 0u, N);
        ap_mrc4_seg_t was = m.seg[m.segs - 1u];
        frame(&m, N, N);
        same += m.segs == 1u && !memcmp(m.seg[0].w, was.w, sizeof(was.w));
        frame(&m, 2u * N, N);
        same += !memcmp(m.seg[0].w, was.w, sizeof(was.w));
        next += gain(&m, N - 2000u, &g[0]) >= 940u;
        frame(&m, 3u * N, N);
        low += gain(&m, 250u, &g[1]) < 800u;

        /* no pause seen between two stations; samples missing between two packets */
        fill(0u, N, 4, &g[0], 60);
        frame(&m, 0u, N);
        fill(0u, RECS, 4, &g[1], 60);
        for (uint32_t k = 1; k <= 4u; k++) frame(&m, k * N, N);
        stale += gain(&m, N - 1u, &g[1]) < 940u;
        fill(0u, N, 4, &g[0], 60);
        fill(4u * N, 5u * N, 4, NULL, 0);
        for (uint32_t k = 0; k < 2u; k++) {
            ap_mrc4_reset(&m);
            frame(&m, 4u * N, N);
            frame(&m, 0u, N);
            if (k) frame(&m, N, 200u);      /* what is left before a pause */
            frame(&m, k ? N + 200u : 2u * N, N);
            jumped += gain(&m, 0u, &g[1]) < 940u;
        }
        /* a packet that ends with the frame */
        fill(N, 2u * N, 4, NULL, 0);
        ap_mrc4_reset(&m);
        frame(&m, 4u * N, N);
        frame(&m, 0u, N);
        was = m.seg[m.segs - 1u];
        frame(&m, N, N);
        ended += !memcmp(m.seg[0].w, was.w, sizeof(was.w));
    }
    CHECK(same == 2u * TRIALS, "%u of %u frames go on with a packet's weights", (unsigned)same, 2u * TRIALS);
    CHECK(next == TRIALS && low == 0u, "own weights for %u, %u bad ones after a pause", (unsigned)next, (unsigned)low);
    CHECK(stale == 0u, "%u of %u keep old weights for good", (unsigned)stale, (unsigned)TRIALS);
    CHECK(jumped == 0u, "%u of %u keep them over missing samples", (unsigned)jumped, 2u * TRIALS);
    CHECK(ended == 0u, "%u of %u keep them when the packet is over", (unsigned)ended, (unsigned)TRIALS);
}

/* A packet's own power goes up and down by more than AP_MRC4_EDGE from one pair of lines to another. That is no edge: it keeps
 * its weights, also when it fills the whole frame. The noise before it was there to see */
static void unbroken(void)
{
    enum { TRIALS = 200 };
    uint32_t cut = 0u;
    ap_mrc4_t m;
    ap_mrc4_reset(&m);
    for (uint32_t t = 0; t < TRIALS; t++) {
        const chan_t g = channel();
        fill(0u, 2u * N, 4, NULL, 0);
        fill(3000u, 2u * N, 4, &g, 60);
        frame(&m, 0u, N);
        for (uint32_t i = 0; i + 1u < m.segs; i++) cut += m.seg[i].end > 3000u;
        frame(&m, N, N);
        cut += m.segs - 1u;
    }
    printf("mrc4_test: packets over 1.8 frames: %u cuts inside %u of them\n", (unsigned)cut, (unsigned)TRIALS);
    CHECK(cut <= TRIALS / 100u, "%u", (unsigned)cut);
}

/* Never more parts than there is room for; they end where the frame does, each after the one before */
static void many(void)
{
    ap_mrc4_t m;
    ap_mrc4_reset(&m);
    fill(0u, N, 4, NULL, 0);
    for (uint32_t k = 0; k < 10u; k++) { const chan_t g = channel(); fill(k * 1500u + 300u, k * 1500u + 1000u, 4, &g, 60); }
    frame(&m, 0u, N);
    CHECK(m.segs == AP_MRC4_SEGS && m.seg[m.segs - 1u].end == N, "%u parts, end %u", (unsigned)m.segs, (unsigned)m.seg[m.segs - 1u].end);
    for (uint32_t i = 0, was = 0; i < m.segs; was = m.seg[i++].end)
        CHECK(m.seg[i].end > was && (m.seg[i].end - was) % 2u == 0u, "part %u: %u to %u", (unsigned)i, (unsigned)was, (unsigned)m.seg[i].end);
}

static uint32_t clipped(uint32_t n)
{
    uint32_t c = 0u;
    for (uint32_t i = 0; i < 2u * n; i++) c += (int8_t)out[i] == 127 || (int8_t)out[i] == -128;
    return c;
}

/* The noise in what frame at sends, as the square of its rms in steps */
static uint32_t noise_steps(const ap_mrc4_t *m, uint32_t at)
{
    uint32_t sum = 0u;
    combine(m, at, N, out);
    for (uint32_t i = 0; i < 2u * N; i++) sum += (uint32_t)((int8_t)out[i] * (int8_t)out[i]);
    return sum / (2u * N);
}

/* Bursts with noise between them: noise does not move the level where a burst finds it, and none is clipped */
static void level(void)
{
    ap_mrc4_t m;
    const chan_t g = { { 256, -120, 60, 200 }, { 0, 200, -180, 40 } };
    ap_mrc4_reset(&m);
    fill(0u, 2u * N, 4, NULL, 0);
    fill(N + 4000u, 2u * N, 4, &g, 40);
    frame(&m, 0u, N);
    CHECK(noise_steps(&m, 0u) >= 9u && noise_steps(&m, 0u) < 64u, "noise of %u at the start", (unsigned)noise_steps(&m, 0u));
    frame(&m, N, N);
    const uint32_t sh = m.shift;
    combine(&m, N, N, out);
    CHECK(clipped(N) < N / 500u, "%u of a burst's parts clipped", (unsigned)clipped(N));
    CHECK(sh > AP_MRC4_SHIFT_MIN && sh < AP_MRC4_SHIFT_MAX, "shift %u", (unsigned)sh);
    for (uint32_t k = 0; k < 4u * AP_MRC4_HOLD; k++) {
        frame(&m, k % 40u == 39u ? N : 0u, N);
        CHECK(m.shift == sh, "frame %u: shift %u, %u before", (unsigned)k, (unsigned)m.shift, (unsigned)sh);
    }

    /* two seconds of silence, then a burst that begins inside a frame: not clipped, and the level is the same all through it */
    for (uint32_t k = 0; k < 4000u; k++) frame(&m, 0u, N);
    CHECK(noise_steps(&m, 0u) >= 9u && noise_steps(&m, 0u) < 64u, "noise of %u after silence", (unsigned)noise_steps(&m, 0u));
    frame(&m, N, N);
    combine(&m, N, N, out);
    const uint32_t after = m.shift;
    CHECK(clipped(N) < N / 500u, "%u of the first burst's parts clipped", (unsigned)clipped(N));
    for (uint32_t k = 0; k < 8u; k++) { frame(&m, N, N); CHECK(m.shift == after, "shift %u, then %u", (unsigned)after, (unsigned)m.shift); }

    /* less gain: the level follows, a step in AP_MRC4_HOLD frames; more gain, and no burst to say so: too */
    m.shift = AP_MRC4_SHIFT_MAX; m.count = m.top = 0u; m.quiet = ~0u;
    uint32_t frames = 0u;
    while (m.shift == AP_MRC4_SHIFT_MAX && frames < 1000u) { frame(&m, 0u, N); frames++; }
    CHECK(frames == AP_MRC4_HOLD, "down after %u frames", (unsigned)frames);
    for (uint32_t k = 0; k < 8u * AP_MRC4_HOLD; k++) frame(&m, 0u, N);
    fill(0u, N, 16, NULL, 0);
    for (uint32_t k = 0; k < 8u * AP_MRC4_HOLD; k++) frame(&m, 0u, N);
    CHECK(noise_steps(&m, 0u) >= 9u && noise_steps(&m, 0u) < 100u, "noise of %u with more gain", (unsigned)noise_steps(&m, 0u));
    uint32_t top = 0u;
    for (uint32_t k = N; k < 2u * N; k++) for (int a = 0; a < 8; a++) {
        const int32_t v = ring[k][a / 2][a % 2];
        if ((uint32_t)(v < 0 ? -v : v) > top) top = (uint32_t)(v < 0 ? -v : v);
    }
    frame(&m, N, N);
    CHECK(m.peak <= top && m.peak > top / 2u, "peak %u of %u", (unsigned)m.peak, (unsigned)top);
}

/* An antenna that clips all the time is left out, unless there is nothing else */
static void clipping(void)
{
    ap_mrc4_t m;
    const chan_t g = { { 256, 256, 256, 256 }, { 0, 0, 0, 0 } };
    ap_mrc4_reset(&m);
    fill(0u, N, 4, &g, 40);
    for (uint32_t k = 0; k < N; k++) { ring[k][1][0] = rnd() & 1u ? 127 : -128; ring[k][1][1] = rnd() & 1u ? 127 : -128; }
    frame(&m, 0u, N);
    CHECK(m.out == 2u && m.wr[1] == 0 && m.wi[1] == 0, "out %x, weight %d %d", (unsigned)m.out, m.wr[1], m.wi[1]);
    for (uint32_t k = 0; k < N; k++) for (int a = 0; a < 4; a++) { ring[k][a][0] = ring[k][1][0]; ring[k][a][1] = ring[k][1][1]; }
    frame(&m, 0u, N);
    combine(&m, 0u, N, out);
    uint32_t zero = 0u;
    for (uint32_t i = 0; i < 2u * N; i++) zero += out[i] == 0u;
    CHECK(m.out == 15u && zero == 0u, "out %x, %u zeros", (unsigned)m.out, (unsigned)zero);
}

/* Every shift, around the ring's end, in two halves as the two cores do it, against the plain sum */
static void sums(void)
{
    for (uint32_t k = 0; k < RECS; k++) for (int a = 0; a < 8; a++) ring[k][a / 2][a % 2] = (int8_t)(k % 3u ? rnd() >> 24 : (rnd() & 1u ? 127u : 128u));
    for (uint32_t sh = AP_MRC4_SHIFT_MIN; sh <= AP_MRC4_SHIFT_MAX; sh++) {
        ap_mrc4_t m;
        ap_mrc4_reset(&m);
        const chan_t w = channel();
        for (int a = 0; a < 4; a++) { m.wr[a] = (int16_t)(w.r[a] / 5); m.wi[a] = (int16_t)(w.i[a] / 5); }
        ap_mrc4_pack_weights(&m);
        /* three parts: these weights, the ones for the antenna alone, these again */
        const uint32_t at = RECS - 100u * sh, first = 40u, e1 = 36u + 4u * sh, e2 = 1200u, *const raw = (const uint32_t *)(const void *)ring;
        ap_mrc4_seg_t seg[3] = { { e1, { m.wr01, m.wr23, m.wi01, m.wi23, m.nwi01, m.nwi23 } }, { e2, { 0u, AP_MRC4_NORM, 0u, 0u, 0u, 0u } }, { 2000u, { 0u } } };
        memcpy(seg[2].w, seg[0].w, sizeof(seg[0].w));
        memset(out, 0x55, sizeof(out));
        ap_mrc4_iq88_ring(seg, sh, raw, sizeof(ring), at * AP_MRC4_REC, 0u, first, out);
        ap_mrc4_iq88_ring(seg, sh, raw, sizeof(ring), at * AP_MRC4_REC, first, 2000u - first, out + 2u * first);
        uint32_t wrong = 0u;
        for (uint32_t k = 0; k < 2000u; k++) {
            int32_t i = 0, q = 0;
            for (int a = 0; a < 4; a++) {
                const int32_t wr = k >= e1 && k < e2 ? (a == 2) * AP_MRC4_NORM : m.wr[a], wi = k >= e1 && k < e2 ? 0 : m.wi[a];
                const int32_t x = ring[(at + k) % RECS][a][0], y = ring[(at + k) % RECS][a][1];
                i += wr * x - wi * y;
                q += wr * y + wi * x;
            }
            wrong += (int8_t)out[2u * k] != sat(i >> sh) || (int8_t)out[2u * k + 1u] != sat(q >> sh);
        }
        CHECK(wrong == 0u, "shift %u: %u samples", (unsigned)sh, (unsigned)wrong);
        CHECK(out[4000] == 0x55u && out[4001] == 0x55u, "wrote past the end");
    }
}

static void edges(void)
{
    ap_mrc4_t m, was;
    const chan_t g = channel();
    ap_mrc4_reset(&m);
    memset(ring, 0, sizeof(ring));
    frame(&m, 0u, N);
    CHECK(m.have == 0u && m.wr[AP_MRC4_FIRST] == AP_MRC4_NORM, "zeros gave weights");
    fill(0u, RECS, 6, &g, 40);
    frame(&m, RECS - N / 2u, N);        /* around the ring's end */
    CHECK(gain(&m, 100u, &g) >= 980u, "%u", (unsigned)gain(&m, 100u, &g));
    /* a burst whose first samples are the end of a quiet line: the part begins before that line, at the frame's start too */
    uint32_t p[AP_MRC4_LINES], from[AP_MRC4_SEGS];
    for (uint32_t i = 0; i < AP_MRC4_LINES; i++) p[i] = i < 1u || i > 40u ? 100u : 2000u;
    p[1] = 350u;
    CHECK(ap_mrc4_edges(p, 200u, from) == 3u && from[1] == 0u && from[2] == 41u, "%u, %u", (unsigned)from[1], (unsigned)from[2]);
    was = m;
    frame(&m, 0u, 200u);                /* a stub before a pause: nothing changes */
    CHECK(m.segs == 1u && m.seg[0].end == 200u && !memcmp(m.seg[0].w, &was.wr01, 24) && !memcmp(m.vr, was.vr, 32) && m.shift == was.shift && m.peak == was.peak, "a stub changed the weights");
    frame(&m, 6u, 768u);                /* the shortest that counts, off a cache line */
    CHECK(gain(&m, 100u, &g) >= 980u, "%u", (unsigned)gain(&m, 100u, &g));
}

int main(void)
{
    weights();
    two();
    joined();
    kept();
    unbroken();
    many();
    level();
    clipping();
    sums();
    edges();
    if (bad) { printf("mrc4_test: %d failed\n", bad); return 1; }
    printf("mrc4_test: ok\n");
    return 0;
}
