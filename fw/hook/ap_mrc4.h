// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Four antennas combined into one, on the radio's two Cortex-M7 cores: maximal ratio combining of the capture ring's
 * records, { I0, Q0, I1, Q1, I2, Q2, I3, Q3 } as int8, to [int8 I, int8 Q] a sample at the same 30.72 MS/s.
 *
 * Copied from fw/hook/ap_mrc4.h of https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4). Changed: the power
 * iteration and the combining's arithmetic are as they were. The rest is for bursts instead of a signal that never stops:
 * each burst in a block gets weights of its own, from the lines with that burst in them only, and they change in the gap
 * before it; the output's level is held between bursts; and it is 8 bits at the ring's rate, not 6 bits at 27 MS/s. The
 * parts for other formats and for the Goggles N3 are gone.
 *
 * Why. A Wi-Fi packet's channel is measured once, at its start. With weights and level from lines spread evenly over a
 * block, a block that holds noise, or little of the packet, leaves weights that point anywhere and a level far below the
 * packet's: it is then combined badly and clipped, and in the middle of it both change. And when a block holds packets of
 * two transmitters, the stronger one's weights can cancel the other's.
 *
 * Integer only, no libc. The plain C beside the assembly gives the same bits; the host's tests run that.
 */
#ifndef OIPC_AP_MRC4_H
#define OIPC_AP_MRC4_H

#include <stdint.h>

#define AP_MRC4_REC       8u      /* bytes of a record */
#define AP_MRC4_LINE_RECS 4u      /* records of a cache line: they cost one miss together */
#define AP_MRC4_LINES     96u     /* lines looked at in a frame, evenly spread from its start to its end: 5.4 us apart, so that
                                     * two or more lie in the 16 us between a packet and its answer */
#define AP_MRC4_USED      16u     /* about as many of them, up to twice, make a part's weights; half as many when there are more
                                     * than two parts, for this is what takes the time */
#define AP_MRC4_SEGS      5u      /* parts of a frame with weights of their own */
#define AP_MRC4_EDGE      3u      /* a burst begins or ends where the power of two lines is so many times that of the two before */
#define AP_MRC4_CALM      3u      /* and the weaker two have at most so many times the power of the quietest two seen: noise is,
                                     * by chance, 0.4 to 1.6 of its mean, and a dip in a strong packet's own power is above that */
#define AP_MRC4_NORM      89      /* |w| in Q7: 8 parts of it add up to at most sqrt(8) * 89 = 252, so no sum passes int16 */
#define AP_MRC4_FIRST     2u      /* the antenna alone before the first weights */
#define AP_MRC4_SHIFT_MIN 3u
#define AP_MRC4_HOLD      64u     /* frames, 33 ms */
#define AP_MRC4_KEEP      3u      /* frames in a row that go on with a packet's weights: longer than any packet is */
#define AP_MRC4_SHIFT_MAX 8u      /* 16-bit sums to 8 bits: nothing clips at this one */

typedef struct {
    uint32_t end;             /* the frame's record it ends before: a multiple of 4, or the frame's end */
    uint32_t w[6];            /* as the first six words of ap_mrc4_t */
} ap_mrc4_seg_t;

typedef struct {
    /* First 6 words loaded via ldmia in the combining loop: keep order and alignment */
    uint32_t wr01, wr23;      /* packed int16 [wr1 | wr0], [wr3 | wr2] */
    uint32_t wi01, wi23;      /* packed int16 [wi1 | wi0], [wi3 | wi2] */
    uint32_t nwi01, nwi23;    /* packed int16 [-wi1 | -wi0], [-wi3 | -wi2] */
    int16_t  wr[4], wi[4];    /* Q7 complex weights, conj(v), of constant length AP_MRC4_NORM */
    int32_t  vr[4], vi[4];    /* the same in Q14: the next frame's power iteration starts from it */
    uint32_t have;
    uint32_t ref;             /* strongest antenna: for the display only, the output's phase does not hang on it */
    uint32_t out;             /* antennas left out because they clip, a bit each */
    uint32_t out_pow;         /* mean I^2 (= Q^2) of the combined 16-bit output while a signal is on */
    uint32_t shift;           /* of the 16-bit sums to 8 bits */
    uint32_t begun;           /* a level has been found */
    uint32_t count;           /* frames looked at since the noise was last judged; in them: */
    uint32_t top, quiet;      /* the strongest part's power; the power of the two quietest neighbouring lines */
    uint32_t peak;            /* highest |I| or |Q| of any antenna in the lines with a signal */
    uint32_t next;            /* where in the ring the last frame ended */
    uint32_t tail;            /* power of the weaker one of its last two lines */
    uint32_t kept;            /* frames in a row that began with the weights of the one before */
    uint32_t segs;            /* the last frame's parts, one at least */
    ap_mrc4_seg_t seg[AP_MRC4_SEGS];
} ap_mrc4_t;

static inline void ap_mrc4_pack_weights(ap_mrc4_t *m)
{
    m->wr01  = ((uint32_t)(uint16_t)m->wr[0]) | ((uint32_t)(uint16_t)m->wr[1] << 16);
    m->wr23  = ((uint32_t)(uint16_t)m->wr[2]) | ((uint32_t)(uint16_t)m->wr[3] << 16);
    m->wi01  = ((uint32_t)(uint16_t)m->wi[0]) | ((uint32_t)(uint16_t)m->wi[1] << 16);
    m->wi23  = ((uint32_t)(uint16_t)m->wi[2]) | ((uint32_t)(uint16_t)m->wi[3] << 16);
    m->nwi01 = ((uint32_t)(uint16_t)(-m->wi[0])) | ((uint32_t)(uint16_t)(-m->wi[1]) << 16);
    m->nwi23 = ((uint32_t)(uint16_t)(-m->wi[2])) | ((uint32_t)(uint16_t)(-m->wi[3]) << 16);
}

static inline void ap_mrc4_reset(ap_mrc4_t *m)
{
    for (uint32_t a = 0u; a < 4u; a++) {
        m->wr[a] = (a == AP_MRC4_FIRST) ? AP_MRC4_NORM : 0;
        m->wi[a] = 0;
        m->vr[a] = (a == AP_MRC4_FIRST) ? 16384 : 0;
        m->vi[a] = 0;
    }
    m->have    = 0u;
    m->ref     = AP_MRC4_FIRST;
    m->out     = 0u;
    m->out_pow = 0u;
    m->shift   = AP_MRC4_SHIFT_MIN;
    m->begun   = m->count = m->top = 0u;
    m->quiet   = ~0u;
    m->peak    = 0u;
    m->next    = m->tail = m->kept = 0u;
    m->segs    = 0u;
    ap_mrc4_pack_weights(m);
}

/* z = [Q:i16 | I:i16]: re and im of a * conj(b), added to acc */
#if defined(__ARM_FEATURE_DSP) && __ARM_FEATURE_DSP
/* bytes 0 and 2 of a word as two int16 */
static inline uint32_t ap_mrc4_even(uint32_t w)
{
    uint32_t r;
    __asm__("sxtb16 %0, %1" : "=r"(r) : "r"(w));
    return r;
}
static inline int32_t ap_mrc4_re(uint32_t a, uint32_t b, int32_t acc)
{
    __asm__("smlad %0, %1, %2, %0" : "+r"(acc) : "r"(a), "r"(b));
    return acc;
}
static inline int32_t ap_mrc4_im(uint32_t a, uint32_t b, int32_t acc)
{
    __asm__("smlsdx %0, %2, %1, %0" : "+r"(acc) : "r"(a), "r"(b));
    return acc;
}
#else
static inline uint32_t ap_mrc4_even(uint32_t w)
{
    return ((uint32_t)(int32_t)(int8_t)w & 0xffffu) | (uint32_t)(int32_t)(int8_t)(w >> 16) << 16;
}
static inline int32_t ap_mrc4_re(uint32_t a, uint32_t b, int32_t acc)
{
    return acc + (int32_t)(int16_t)a * (int16_t)b + (int32_t)(int16_t)(a >> 16) * (int16_t)(b >> 16);
}
static inline int32_t ap_mrc4_im(uint32_t a, uint32_t b, int32_t acc)
{
    return acc + (int32_t)(int16_t)(a >> 16) * (int16_t)b - (int32_t)(int16_t)a * (int16_t)(b >> 16);
}
#endif

static inline uint32_t ap_mrc4_isqrt(uint32_t x)
{
    uint32_t r = 0u, b = 1u << 30;
    while (b > x) b >>= 2;
    while (b) {
        if (x >= r + b) { x -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
        b >>= 2;
    }
    return r;
}

typedef struct {
    int32_t  p[4];              /* sum |x_a|^2 */
    int32_t  re[6], im[6];      /* sum x_a conj(x_b), (a, b) = 01 02 03 12 13 23 */
    uint32_t clip[4];           /* records with a part of 118 or more */
    uint32_t peak;              /* highest |part| */
} ap_mrc4_cov_t;

/* A record's antennas as [Q:i16 | I:i16] */
static inline void ap_mrc4_load(const uint32_t *s, uint32_t z[4])
{
    const uint32_t w0 = s[0], w1 = s[1];
    z[0] = ((uint32_t)(int32_t)(int8_t)w0 & 0xffffu)         | ((uint32_t)(int32_t)(int8_t)(w0 >> 8) << 16);
    z[1] = ((uint32_t)(int32_t)(int8_t)(w0 >> 16) & 0xffffu) | ((uint32_t)((int32_t)w0 >> 24) << 16);
    z[2] = ((uint32_t)(int32_t)(int8_t)w1 & 0xffffu)         | ((uint32_t)(int32_t)(int8_t)(w1 >> 8) << 16);
    z[3] = ((uint32_t)(int32_t)(int8_t)(w1 >> 16) & 0xffffu) | ((uint32_t)((int32_t)w1 >> 24) << 16);
}

/* The power of a cache line, all antennas together: at most 32 * 128^2 = 2^19 */
static inline uint32_t ap_mrc4_line_power(const uint32_t *s)
{
    int32_t p = 0;
    for (uint32_t i = 0u; i < 2u * AP_MRC4_LINE_RECS; i++) {
        const uint32_t even = ap_mrc4_even(s[i]), odd = ap_mrc4_even(s[i] >> 8);
        p = ap_mrc4_re(odd, odd, ap_mrc4_re(even, even, p));
    }
    return (uint32_t)p;
}

/* A cache line's part of the covariance. At most 2 * AP_MRC4_USED lines of 4 records: a sum is at most 32 * 4 * 2 * 128^2 = 2^22 */
static inline void ap_mrc4_line_cov(const uint32_t *s, ap_mrc4_cov_t *c)
{
    for (uint32_t r = 0u; r < AP_MRC4_LINE_RECS; r++, s += 2) {
        uint32_t z[4], k = 0u;
        ap_mrc4_load(s, z);
        for (uint32_t a = 0u; a < 4u; a++) {
            const int32_t i = (int16_t)z[a], q = (int16_t)(z[a] >> 16);
            c->p[a] = ap_mrc4_re(z[a], z[a], c->p[a]);
            const uint32_t ai = (uint32_t)(i < 0 ? -i : i), aq = (uint32_t)(q < 0 ? -q : q), top = ai > aq ? ai : aq;
            if (top >= 118u) c->clip[a]++;
            if (top > c->peak) c->peak = top;
            for (uint32_t b = a + 1u; b < 4u; b++, k++) {
                c->re[k] = ap_mrc4_re(z[a], z[b], c->re[k]);
                c->im[k] = ap_mrc4_im(z[a], z[b], c->im[k]);
            }
        }
    }
}

/* The weights and the output's power from a covariance over recs records; c is used up.
 * w is the covariance's strongest eigenvector, by power iteration from the last block's. Noise of one power on all four
 * adds a multiple of 1 to the covariance and leaves it where it is, no antenna is a reference (nor is there one to
 * change), and as v_new = R v_old has v_old^H v_new > 0 the output's phase goes on over the block's boundary. Its length
 * is constant, so the output's level is the channel's own and does not jump with the weights' angles. */
static __attribute__((noinline, unused)) void ap_mrc4_solve(ap_mrc4_t *m, ap_mrc4_cov_t *c, uint32_t recs, uint32_t turns)
{
    /* An antenna is left out only when half of its records clip and another has 1/64 of its power, until less than a
     * quarter do: clipping that is rarer costs less than the antenna, and one that goes in and out costs most. */
    uint32_t best = 0u;
    int32_t clean = 0;
    for (uint32_t a = 0u; a < 4u; a++) {
        const uint32_t lim = (m->out >> a) & 1u ? recs / 4u : recs / 2u;
        if (c->clip[a] >= lim) m->out |= 1u << a;
        else                  m->out &= ~(1u << a);
        if (!((m->out >> a) & 1u) && c->p[a] > clean) clean = c->p[a];
    }
    for (uint32_t a = 0u; a < 4u; a++) {
        if (!((m->out >> a) & 1u) || clean < c->p[a] / 64) continue;
        static const uint8_t pair[4][3] = { { 0, 1, 2 }, { 0, 3, 4 }, { 1, 3, 5 }, { 2, 4, 5 } };
        c->p[a] = 0;
        for (uint32_t k = 0u; k < 3u; k++) c->re[pair[a][k]] = c->im[pair[a][k]] = 0;
    }
    for (uint32_t a = 1u; a < 4u; a++) if (c->p[a] > c->p[best]) best = a;
    if (c->p[best] == 0) return;                                 /* no samples at all */
    m->ref = best;

    const uint32_t bits = 32u - (uint32_t)__builtin_clz((uint32_t)c->p[best]);
    const uint32_t sh = bits > 12u ? bits - 12u : 0u;           /* |R| < 2^12, v Q14, four complex terms: < 2^30 */
    for (uint32_t a = 0u; a < 4u; a++) c->p[a] >>= sh;
    for (uint32_t k = 0u; k < 6u; k++) { c->re[k] >>= sh; c->im[k] >>= sh; }

    int32_t *const vr = m->vr, *const vi = m->vi;
    uint32_t lambda = 0u;
    if (!m->have) {
        for (uint32_t a = 0u; a < 4u; a++) { vr[a] = (a == best) ? 16384 : 0; vi[a] = 0; }
        turns = 8u;
    }
    while (turns--) {
        const int32_t *const p = c->p, *const re = c->re, *const im = c->im;
        int32_t ur[4], ui[4];
        ur[0] = p[0] * vr[0] + re[0] * vr[1] - im[0] * vi[1] + re[1] * vr[2] - im[1] * vi[2] + re[2] * vr[3] - im[2] * vi[3];
        ui[0] = p[0] * vi[0] + re[0] * vi[1] + im[0] * vr[1] + re[1] * vi[2] + im[1] * vr[2] + re[2] * vi[3] + im[2] * vr[3];
        ur[1] = p[1] * vr[1] + re[0] * vr[0] + im[0] * vi[0] + re[3] * vr[2] - im[3] * vi[2] + re[4] * vr[3] - im[4] * vi[3];
        ui[1] = p[1] * vi[1] + re[0] * vi[0] - im[0] * vr[0] + re[3] * vi[2] + im[3] * vr[2] + re[4] * vi[3] + im[4] * vr[3];
        ur[2] = p[2] * vr[2] + re[1] * vr[0] + im[1] * vi[0] + re[3] * vr[1] + im[3] * vi[1] + re[5] * vr[3] - im[5] * vi[3];
        ui[2] = p[2] * vi[2] + re[1] * vi[0] - im[1] * vr[0] + re[3] * vi[1] - im[3] * vr[1] + re[5] * vi[3] + im[5] * vr[3];
        ur[3] = p[3] * vr[3] + re[2] * vr[0] + im[2] * vi[0] + re[4] * vr[1] + im[4] * vi[1] + re[5] * vr[2] + im[5] * vi[2];
        ui[3] = p[3] * vi[3] + re[2] * vi[0] - im[2] * vr[0] + re[4] * vi[1] - im[4] * vr[1] + re[5] * vi[2] - im[5] * vr[2];
        uint32_t top = 0u;
        for (uint32_t a = 0u; a < 4u; a++) {
            const uint32_t x = (uint32_t)(ur[a] < 0 ? -ur[a] : ur[a]), y = (uint32_t)(ui[a] < 0 ? -ui[a] : ui[a]);
            if (x > top) top = x;
            if (y > top) top = y;
        }
        const uint32_t tb = top ? 32u - (uint32_t)__builtin_clz(top) : 0u;
        if (tb < 12u) {                                         /* what v stood on is gone: from the strongest again */
            for (uint32_t a = 0u; a < 4u; a++) { vr[a] = (a == best) ? 16384 : 0; vi[a] = 0; }
            if (turns < 2u) turns = 2u;
            continue;
        }
        const uint32_t us = tb > 14u ? tb - 14u : 0u;
        uint32_t nn = 0u;
        for (uint32_t a = 0u; a < 4u; a++) {
            ur[a] >>= us; ui[a] >>= us;
            nn += (uint32_t)(ur[a] * ur[a] + ui[a] * ui[a]);
        }
        const int32_t len = (int32_t)ap_mrc4_isqrt(nn);
        for (uint32_t a = 0u; a < 4u; a++) {
            vr[a] = ur[a] * 16384 / len;
            vi[a] = ui[a] * 16384 / len;
        }
        /* |R v| / |v|, v being 2^14 long */
        const uint32_t up = us + sh;
        lambda = up >= 14u ? (uint32_t)len << (up - 14u) : (uint32_t)len >> (14u - up);
    }
    /* lambda <= 4 * recs * 2 * 128^2 = 2^17 * recs; 8 lambda / (2 * recs) * 89^2 < 2^32 */
    m->out_pow = (lambda << 3) / (2u * recs) * (uint32_t)(AP_MRC4_NORM * AP_MRC4_NORM) >> 3;
    for (uint32_t a = 0u; a < 4u; a++) {
        m->wr[a] = (int16_t)((vr[a] * AP_MRC4_NORM + 8192) >> 14);
        m->wi[a] = (int16_t)((-vi[a] * AP_MRC4_NORM + 8192) >> 14);
    }
    m->have = 1u;
    ap_mrc4_pack_weights(m);
}

/* The shift of a frame's 16-bit sums to 8 bits. Two things decide:
 * - A burst: up at once when the frame's strongest part passes an rms of 45 steps, where peaks begin to clip, to one with 40 or
 *   less. The frame is not packed yet, so a burst sets its own level, after the longest pause too.
 * - The noise: AP_MRC4_HOLD frames together, a step up if it is above some 8 steps, for then the squelch of our decoder takes it
 *   for bursts; a step down if it is below some 3, where rounding begins to count, and the strongest burst has room for it.
 * pow is the strongest part's power, quiet that of the frame's two quietest neighbouring lines. The least of a few thousand such
 * pairs is 0.4 of their mean: 5 steps here are 8, 2 are 3. */
static inline void ap_mrc4_level(ap_mrc4_t *m, uint32_t pow, uint32_t quiet)
{
    const uint32_t start = !m->begun;
    if (pow > m->top) m->top = pow;
    if (quiet < m->quiet) m->quiet = quiet;
    /* 64 parts in two lines, and the weights' length squared: < 2^28 */
    const uint32_t noise = m->quiet * (AP_MRC4_NORM * AP_MRC4_NORM / 64u);
    while (m->shift < AP_MRC4_SHIFT_MAX && start && (noise >> (2u * m->shift)) > 5u * 5u) m->shift++;
    if ((pow >> (2u * m->shift)) > 45u * 45u)
        while (m->shift < AP_MRC4_SHIFT_MAX && (pow >> (2u * m->shift)) > 40u * 40u) m->shift++;
    m->begun = 1u;
    if (++m->count < AP_MRC4_HOLD) return;
    if ((noise >> (2u * m->shift)) > 5u * 5u) {
        if (m->shift < AP_MRC4_SHIFT_MAX) m->shift++;
    } else if ((noise >> (2u * m->shift)) < 2u * 2u && (m->top >> (2u * m->shift)) <= 20u * 20u && m->shift > AP_MRC4_SHIFT_MIN) {
        m->shift--;
    }
    m->count = m->top = 0u;
    m->quiet = ~0u;
}

/* Where the frame's parts begin, as numbers of lines, from the lines' powers: at the last quiet line before a burst, and
 * where a burst ends if none that stands out begins after it: a weaker one may. quiet is the power of the quietest two lines
 * in this frame and those the noise is being judged by. Returns how many, one at least. */
static inline uint32_t ap_mrc4_edges(const uint32_t p[AP_MRC4_LINES], uint32_t quiet, uint32_t from[AP_MRC4_SEGS])
{
    const uint32_t calm = AP_MRC4_CALM * quiet;
    uint32_t k = 1u, fell = 0u;
    from[0] = 0u;
    for (uint32_t i = 2u; i + 1u < AP_MRC4_LINES; i++) {
        const uint32_t was = p[i - 2u] + p[i - 1u], is = p[i] + p[i + 1u];
        const uint32_t up = is > AP_MRC4_EDGE * was && was <= calm, down = was > AP_MRC4_EDGE * is && is <= calm;
        if (!up && !down) continue;
        if (!(up && fell)) {
            if (k == AP_MRC4_SEGS) break;
            k++;
        }
        from[k - 1u] = !up ? i : p[i - 1u] > 3u * p[i - 2u] ? i - 2u : i - 1u;     /* i - 1 may have the burst's first samples */
        fell = down;
        i++;                                                    /* the same edge seen again from one line on */
    }
    return k;
}

/* Weights and level for the frame of n records at byte rd of the ring (whole lines long), from that frame itself: it is
 * all there already. In a part, a line has a signal if it has more than half the power of the strongest. In a part of
 * nothing but noise the weights follow the noise, which harms nothing: the next burst has its own. */
static __attribute__((noinline, unused)) void ap_mrc4_frame(ap_mrc4_t *m, const uint32_t *ring, uint32_t ring_len,
                                                            uint32_t rd, uint32_t n)
{
    uint32_t from[AP_MRC4_SEGS], at[AP_MRC4_LINES], p[AP_MRC4_LINES], segs = 1u, pow = 0u, peak = 0u, quiet = ~0u, keep = 0u;
    const ap_mrc4_seg_t was = m->seg[m->segs ? m->segs - 1u : 0u];
    const uint32_t first = (rd + 31u) & ~31u;                   /* whole lines from the first one that begins in the frame */
    const uint32_t looked = n >= AP_MRC4_LINES * 2u * AP_MRC4_LINE_RECS;    /* else a stub before a pause: the last weights do */
    if (looked) {
        const uint32_t last = n / AP_MRC4_LINE_RECS - 2u;
        for (uint32_t i = 0u; i < AP_MRC4_LINES; i++) {
            at[i] = i * last / (AP_MRC4_LINES - 1u);
            p[i] = ap_mrc4_line_power(ring + ((first + at[i] * 32u) % ring_len >> 2));
            if (i && p[i - 1u] + p[i] < quiet) quiet = p[i - 1u] + p[i];
        }
        const uint32_t calmest = quiet < m->quiet ? quiet : m->quiet, head = p[0] < p[1] ? p[0] : p[1];
        segs = ap_mrc4_edges(p, calmest, from);
        /* A packet goes on from the last frame into this one: its receiver has measured its channel with the weights it began
         * with, and with echoes a new choice of lines is a step in it. A line alone is to have here what two may at an edge:
         * otherwise weak packets and noise pass for one long packet. */
        keep = rd == m->next && m->tail > AP_MRC4_CALM * calmest && head > AP_MRC4_CALM * calmest && m->kept < AP_MRC4_KEEP;
        m->kept = keep ? m->kept + 1u : 0u;
        m->tail = p[AP_MRC4_LINES - 2u] < p[AP_MRC4_LINES - 1u] ? p[AP_MRC4_LINES - 2u] : p[AP_MRC4_LINES - 1u];
    }
    for (uint32_t k = 0u; k < segs; k++) {
        const uint32_t end = k + 1u < segs ? from[k + 1u] : AP_MRC4_LINES;
        if (looked) {
            ap_mrc4_cov_t c;
            uint32_t top = 0u, good = 0u, used = 0u;
            for (uint32_t j = 0u; j < 4u; j++) { c.p[j] = 0; c.clip[j] = 0u; }
            for (uint32_t j = 0u; j < 6u; j++) c.re[j] = c.im[j] = 0;
            c.peak = 0u;
            for (uint32_t i = from[k]; i < end; i++) if (p[i] > top) top = p[i];
            for (uint32_t i = from[k]; i < end; i++) good += p[i] * 2u > top;
            const uint32_t want = segs > 2u ? AP_MRC4_USED / 2u : AP_MRC4_USED;
            const uint32_t each = good / want ? good / want : 1u;
            uint32_t skip = 0u;
            for (uint32_t i = from[k]; i < end; i++) {
                if (p[i] * 2u <= top || skip++ % each != 0u) continue;
                ap_mrc4_line_cov(ring + ((first + at[i] * 32u) % ring_len >> 2), &c);
                used++;
            }
            if (used) {                                         /* else nothing but zeros */
                ap_mrc4_solve(m, &c, used * AP_MRC4_LINE_RECS, 2u);
                if (m->out_pow > pow) pow = m->out_pow;
                if (c.peak > peak) peak = c.peak;
            }
        }
        ap_mrc4_seg_t *const g = &m->seg[k];
        g->end = end < AP_MRC4_LINES ? at[end] * AP_MRC4_LINE_RECS : n;
        const uint32_t w[6] = { m->wr01, m->wr23, m->wi01, m->wi23, m->nwi01, m->nwi23 };
        for (uint32_t j = 0u; j < 6u; j++) g->w[j] = keep && k == 0u ? was.w[j] : w[j];
    }
    m->segs = segs;
    m->next = (rd + n * AP_MRC4_REC) % ring_len;
    if (!looked) { m->tail = 0u; return; }
    m->peak = peak;
    ap_mrc4_level(m, pow, quiet);
}

#if defined(__ARM_FEATURE_DSP) && __ARM_FEATURE_DSP
/* A record's sums: I in r3, Q in lr, shifted and saturated to 8 bits */
#define AP_MRC4_ONE(SH)                                 \
        "ldrd    r3, r10, [r0], #8\n\t"                 \
        "sxtb16  r11, r3\n\t"                           \
        "sxtb16  r12, r3, ror #8\n\t"                   \
        "smuad   r3, r11, r4\n\t"                       \
        "smuad   lr, r12, r4\n\t"                       \
        "smlad   lr, r11, r6, lr\n\t"                   \
        "sxtb16  r11, r10\n\t"                          \
        "smlad   r3, r12, r8, r3\n\t"                   \
        "sxtb16  r12, r10, ror #8\n\t"                  \
        "smlad   r3, r11, r5, r3\n\t"                   \
        "smlad   lr, r12, r5, lr\n\t"                   \
        "smlad   lr, r11, r7, lr\n\t"                   \
        "smlad   r3, r12, r9, r3\n\t"                   \
        "ssat    lr, #8, lr, asr #" #SH "\n\t"          \
        "ssat    r3, #8, r3, asr #" #SH "\n\t"
/* n records, even and not 0, to n * 2 bytes at dst, 4-byte aligned. A loop for each shift: one that is held in a register
 * takes two instructions a record more. aligned: the loop is slower off an 8-byte boundary */
#define AP_MRC4_LOOP(SH)                                                                        \
__attribute__((noinline, naked, aligned(8)))                                                    \
static void ap_mrc4_iq88_sh##SH(const uint32_t *src __attribute__((unused)),                    \
                                uint8_t *dst __attribute__((unused)),                           \
                                uint32_t n __attribute__((unused)),                             \
                                const uint32_t *w __attribute__((unused)))                      \
{                                                                                               \
    __asm__ volatile(                                                                           \
        "push    {r4-r11, lr}\n\t"                                                              \
        "add     r12, r1, r2, lsl #1\n\t"                                                       \
        "push    {r2, r12}\n\t"                                                                 \
        "ldmia   r3, {r4, r5, r6, r7, r8, r9}\n\t"                                              \
        ".p2align 3\n"                                                                          \
        "ap_mrc4_loop" #SH ":\n"                                                                 \
        "1:\n\t"                                                                                \
        "pld     [r0, #256]\n\t"                                                                \
        AP_MRC4_ONE(SH)                                                                         \
        "bfi     r3, lr, #8, #8\n\t"                                                            \
        "uxth    r2, r3\n\t"                                                                    \
        AP_MRC4_ONE(SH)                                                                         \
        "bfi     r3, lr, #8, #8\n\t"                                                            \
        "orr     r2, r2, r3, lsl #16\n\t"                                                       \
        "ldr     r10, [sp, #4]\n\t"                                                             \
        "str     r2, [r1], #4\n\t"                                                              \
        "cmp     r1, r10\n\t"                                                                   \
        "blo     1b\n\t"                                                                        \
        "add     sp, sp, #8\n\t"                                                                \
        "pop     {r4-r11, pc}\n\t"                                                              \
    );                                                                                          \
}
AP_MRC4_LOOP(3)
AP_MRC4_LOOP(4)
AP_MRC4_LOOP(5)
AP_MRC4_LOOP(6)
AP_MRC4_LOOP(7)
AP_MRC4_LOOP(8)

static inline void ap_mrc4_iq88(const uint32_t *src, uint8_t *dst, uint32_t n, const uint32_t *w, uint32_t sh)
{
    switch (sh) {
    case 3u: ap_mrc4_iq88_sh3(src, dst, n, w); break;
    case 4u: ap_mrc4_iq88_sh4(src, dst, n, w); break;
    case 5u: ap_mrc4_iq88_sh5(src, dst, n, w); break;
    case 6u: ap_mrc4_iq88_sh6(src, dst, n, w); break;
    case 7u: ap_mrc4_iq88_sh7(src, dst, n, w); break;
    default: ap_mrc4_iq88_sh8(src, dst, n, w); break;
    }
}
#else
static inline uint8_t ap_mrc4_sat8(int32_t v) { return (uint8_t)(v < -128 ? -128 : v > 127 ? 127 : v); }
static inline void ap_mrc4_iq88(const uint32_t *src, uint8_t *dst, uint32_t n, const uint32_t *w, uint32_t sh)
{
    for (uint32_t k = 0u; k < n; k++, src += 2) {
        int32_t oi = 0, oq = 0;
        uint32_t z[4];
        ap_mrc4_load(src, z);
        for (uint32_t a = 0u; a < 4u; a++) {
            const int32_t i = (int16_t)z[a], q = (int16_t)(z[a] >> 16);
            const int32_t wr = (int16_t)(w[a / 2u] >> (a % 2u * 16u)), wi = (int16_t)(w[2u + a / 2u] >> (a % 2u * 16u));
            oi += wr * i - wi * q;
            oq += wr * q + wi * i;
        }
        dst[2u * k]      = ap_mrc4_sat8(oi >> sh);
        dst[2u * k + 1u] = ap_mrc4_sat8(oq >> sh);
    }
}
#endif

/* Records first to first + n (both even) of the frame at byte rd of the ring (a multiple of 16), around the ring's end,
 * each with the weights of its part */
static inline void ap_mrc4_iq88_ring(const ap_mrc4_seg_t *g, uint32_t sh, const uint32_t *ring, uint32_t ring_len, uint32_t rd,
                                     uint32_t first, uint32_t n, uint8_t *dst)
{
    const uint32_t end = first + n;
    uint32_t off = (rd + first * AP_MRC4_REC) % ring_len;
    while (first < end) {
        while (g->end <= first) g++;
        uint32_t span = (ring_len - off) / AP_MRC4_REC;
        if (span > g->end - first) span = g->end - first;
        if (span > end - first) span = end - first;
        ap_mrc4_iq88(ring + (off >> 2), dst, span, g->w, sh);
        dst   += span * 2u;
        first += span;
        off   += span * AP_MRC4_REC;
        if (off == ring_len) off = 0u;
    }
}

#endif /* OIPC_AP_MRC4_H */
