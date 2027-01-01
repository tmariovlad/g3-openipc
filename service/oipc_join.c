/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Strips of a picture as one H.265 stream: see oipc_join.h.
 *
 * Why the pictures come out as from a decoder for each strip: prediction uses the same one reference, and a motion vector
 * taken over from the picture before is scaled by the ratio of two distances in order counts, which both grow by the number
 * of strips. Needs one reference, the picture before; no B pictures, no weighted prediction, the same SPS in all strips.
 */
#include "oipc_join.h"

#include <stdlib.h>
#include <string.h>

/* One for each strip, and the one that is being decoded */
#define JOIN_BUFFERS (OIPC_STRIPS_MAX + 1)
#define JOIN_MAX_AU (4u << 20)
#define JOIN_MAX_SET 4096u    /* bytes of a parameter set: with full scaling lists, 20 of up to 64 numbers of 17 bits, it can be 2.7 kB */
#define JOIN_MAX_HEADER 256u  /* and of a slice header */
#define JOIN_MAX_RPS 64
#define JOIN_MAX_REFS 16
#define JOIN_MAX_DELTA 32768  /* the farthest picture that a header can name */
/* The slice header that is written has at most this much more than the one that was read: the order count and the references. */
#define JOIN_MORE 64u

enum { NAL_TRAIL_R = 1, NAL_IRAP = 16, NAL_IDR_W = 19, NAL_IDR_N = 20, NAL_IRAP_LAST = 21, NAL_VPS = 32, NAL_SPS = 33, NAL_PPS = 34 };
enum { SLICE_B = 0, SLICE_P = 1, SLICE_I = 2 };

/* ---- bits ---- */

struct reader {
    const uint8_t *p;
    size_t bits;
    size_t at;
    int bad; /* read past the end, or a number that there cannot be */
};

static uint32_t get(struct reader *r, unsigned n)
{
    uint32_t v = 0;

    if (n > r->bits - r->at) {
        r->bad = 1;
        r->at = r->bits;
        return 0;
    }
    while (n-- != 0u) {
        v = v << 1 | ((r->p[r->at / 8u] >> (7u - r->at % 8u)) & 1u);
        r->at++;
    }
    return v;
}

static void skip(struct reader *r, size_t n)
{
    if (n > r->bits - r->at) {
        r->bad = 1;
        n = r->bits - r->at;
    }
    r->at += n;
}

static uint32_t get_ue(struct reader *r)
{
    unsigned zeros = 0;

    while (get(r, 1) == 0u) {
        if (r->bad || ++zeros > 31u) {
            r->bad = 1;
            return 0;
        }
    }
    return (1u << zeros) - 1u + get(r, zeros);
}

/* A number that the standard limits to `most` */
static uint32_t get_ue_max(struct reader *r, uint32_t most)
{
    const uint32_t v = get_ue(r);

    if (v > most) {
        r->bad = 1;
        return 0;
    }
    return v;
}

struct writer {
    uint8_t *p;
    size_t room;
    size_t at; /* bits */
    int full;
};

static void put(struct writer *w, uint32_t v, unsigned n)
{
    if (w->at + n > 8u * w->room) {
        w->full = 1;
        return;
    }
    while (n-- != 0u) {
        if (w->at % 8u == 0u) {
            w->p[w->at / 8u] = 0;
        }
        w->p[w->at / 8u] |= (uint8_t)(((v >> n) & 1u) << (7u - w->at % 8u));
        w->at++;
    }
}

static void put_ue(struct writer *w, uint32_t v)
{
    unsigned n = 0;

    while ((v + 1u) >> n > 1u) {
        n++;
    }
    put(w, 0, n);
    put(w, v + 1u, n + 1u);
}

static void put_copy(struct writer *w, const struct reader *from, size_t a, size_t b)
{
    struct reader r = {from->p, b, a, 0};

    while (r.at < b) {
        const unsigned n = b - r.at < 32u ? (unsigned)(b - r.at) : 32u;

        put(w, get(&r, n), n);
    }
}

/* rbsp_trailing_bits(), or byte_alignment() of a slice header: the same bits */
static void put_end(struct writer *w)
{
    put(w, 1, 1);
    put(w, 0, (unsigned)((8u - w->at % 8u) % 8u));
}

/* Without the emulation prevention bytes, at most `room` bytes. *used: how many of `nal` they are made of. */
static size_t unescape(const uint8_t *nal, size_t len, uint8_t *out, size_t room, size_t *used)
{
    size_t n = 0;
    size_t i = 0;
    unsigned zeros = 0;

    for (; i < len && n < room; i++) {
        if (zeros >= 2u && nal[i] == 3u) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] == 0u ? zeros + 1u : 0u;
        out[n++] = nal[i];
    }
    *used = i;
    return n;
}

/* ---- parameter sets ---- */

struct ref {
    int32_t delta;
    int used;
};

struct rps {
    int n;
    struct ref ref[JOIN_MAX_REFS];
};

struct sps {
    int ok;
    uint32_t id;
    uint32_t width, height; /* coded, before the conformance window */
    uint32_t shown_width, shown_height;
    unsigned level;         /* as the decoder gets it; 0: as it came */
    uint32_t chroma;
    unsigned planes;
    unsigned poc_bits;
    unsigned address_bits;
    unsigned sao;
    unsigned tmvp;
    int sets;
    struct rps set[JOIN_MAX_RPS];
    /* as the one decoder gets it */
    size_t len;
    uint8_t nal[2u * JOIN_MAX_SET];
};

struct pps {
    int ok;
    uint32_t id;
    uint32_t sps;
    unsigned dependent, output, extra, cabac, chroma_qp, weighted, wpp, across, dbf_override, dbf_off, lists, slice_ext;
    uint32_t refs;
    size_t len;
    uint8_t nal[2u * JOIN_MAX_SET];
};

static unsigned log2_up(uint32_t n)
{
    unsigned bits = 0;

    while (bits < 32u && n > 1u && (n - 1u) >> bits != 0u) {
        bits++;
    }
    return bits;
}

/* 7.3.3 */
static void skip_profile(struct reader *r, unsigned sub_layers)
{
    unsigned profile[8];
    unsigned level[8];

    skip(r, 96);
    for (unsigned i = 0; i < sub_layers; i++) {
        profile[i] = get(r, 1);
        level[i] = get(r, 1);
    }
    if (sub_layers != 0u) {
        skip(r, 2u * (8u - sub_layers));
    }
    for (unsigned i = 0; i < sub_layers; i++) {
        skip(r, 88u * profile[i] + 8u * level[i]);
    }
}

/* 7.3.4 */
static void skip_scaling(struct reader *r)
{
    for (unsigned size = 0; size < 4u; size++) {
        for (unsigned m = 0; m < 6u && !r->bad; m += size == 3u ? 3u : 1u) {
            const unsigned n = size == 0u ? 16u : 64u;

            if (get(r, 1) == 0u) {
                (void)get_ue(r);
                continue;
            }
            for (unsigned i = size > 1u ? 0u : 1u; i <= n; i++) {
                (void)get_ue(r);
            }
        }
    }
}

/* Keeps what comes before the picture first, and the nearest first on both sides: the order that 7.4.8 derives. */
static void rps_add(struct reader *r, struct rps *s, int64_t delta, int used)
{
    int i = s->n;

    if (delta == 0) {
        return;
    }
    if (s->n == JOIN_MAX_REFS || delta < -JOIN_MAX_DELTA || delta > JOIN_MAX_DELTA) {
        r->bad = 1;
        return;
    }
    for (; i > 0; i--) {
        const int32_t d = s->ref[i - 1].delta;

        if (delta < 0 ? (d < 0 && d >= delta) : (d < 0 || d <= delta)) {
            break;
        }
        s->ref[i] = s->ref[i - 1];
    }
    s->ref[i].delta = (int32_t)delta;
    s->ref[i].used = used;
    s->n++;
}

/* 7.3.7. `before`: the sets before this one; `index` is their number. In a slice header any of them can be built on. */
static void read_rps(struct reader *r, const struct rps *before, int index, int in_slice, struct rps *s)
{
    s->n = 0;
    if (index != 0 && get(r, 1) != 0u) {
        const int from = index - 1 - (in_slice ? (int)get_ue_max(r, (uint32_t)index - 1u) : 0);
        const int down = (int)get(r, 1);
        const int64_t d = (int64_t)get_ue_max(r, JOIN_MAX_DELTA - 1) + 1;

        for (int i = 0; i <= before[from].n && !r->bad; i++) {
            const int used = (int)get(r, 1);

            if (used != 0 || get(r, 1) != 0u) {
                rps_add(r, s, (i < before[from].n ? before[from].ref[i].delta : 0) + (down ? -d : d), used);
            }
        }
        return;
    }
    {
        const uint32_t negative = get_ue_max(r, JOIN_MAX_REFS);
        const uint32_t positive = get_ue_max(r, JOIN_MAX_REFS);
        int64_t d = 0;

        for (uint32_t i = 0; i < negative + positive && !r->bad; i++) {
            const int64_t step = (int64_t)get_ue_max(r, JOIN_MAX_DELTA - 1) + 1;

            if (i == negative) {
                d = 0;
            }
            d += i < negative ? -step : step;
            rps_add(r, s, d, (int)get(r, 1));
        }
    }
}

/* Where the stop bit is, behind which there is nothing but zeros; 0 if there is none. */
static size_t stop_bit(const uint8_t *p, size_t len)
{
    size_t at = 8u * len;

    while (at > 0u && (p[(at - 1u) / 8u] >> (7u - (at - 1u) % 8u) & 1u) == 0u) {
        at--;
    }
    return at > 0u ? at - 1u : 0u;
}

/* Ends the set in `w` with what `r` has from `from` on, and writes it with emulation prevention. 0: no room, or nothing there */
static size_t finish_set(struct writer *w, const struct reader *r, size_t from, uint8_t *nal, size_t room)
{
    const size_t stop = stop_bit(r->p, r->bits / 8u);
    size_t n = 0;
    unsigned zeros = 0;

    if (stop < from) {
        return 0;
    }
    put_copy(w, r, from, stop);
    put_end(w);
    for (size_t i = 0; i < w->at / 8u; i++) {
        if (n + 2u > room) {
            return 0;
        }
        if (zeros >= 2u && w->p[i] <= 3u) {
            nal[n++] = 3;
            zeros = 0;
        }
        nal[n++] = w->p[i];
        zeros = w->p[i] == 0u ? zeros + 1u : 0u;
    }
    return w->full ? 0u : n;
}

/* Room for every strip's reference. None waits for another to be shown: the strips are numbered as they come. */
static void put_buffers(struct writer *w, struct reader *r, unsigned layers)
{
    for (unsigned i = 0; i < layers; i++) {
        const uint32_t buffers = get_ue_max(r, 15);

        (void)get_ue(r);
        (void)get_ue(r);
        put_ue(w, buffers > JOIN_BUFFERS - 1 ? buffers : JOIN_BUFFERS - 1);
        put_ue(w, 0);
        put_ue(w, 0);
    }
}

/* general_level_idc is the last byte of the general part, behind profile, tier and flags (7.3.3). */
#define PTL_LEVEL_AT 11u

/*
 * The lowest level (A.4, tables A.8 and A.9; 30 times its number) for so many pictures of this size a second, but not less than
 * `own`. Every level has room for six pictures of the largest size it allows, which is more than JOIN_BUFFERS.
 */
static unsigned level_for(uint32_t width, uint32_t height, unsigned per_second, unsigned own)
{
    static const struct {
        unsigned idc;
        uint32_t picture;
        uint64_t second;
    } most[] = {
        {30, 36864, 552960},         {60, 122880, 3686400},         {63, 245760, 7372800},        {90, 552960, 16588800},
        {93, 983040, 33177600},      {120, 2228224, 66846720},      {123, 2228224, 133693440},    {150, 8912896, 267386880},
        {153, 8912896, 534773760},   {156, 8912896, 1069547520},    {180, 35651584, 1069547520},  {183, 35651584, 2139095040},
        {186, 35651584, 4278190080},
    };
    const uint64_t samples = (uint64_t)width * height;
    size_t i = 0;

    while (i + 1u < sizeof most / sizeof most[0] &&
           (samples > most[i].picture || samples * per_second > most[i].second || (uint64_t)width * width > 8u * (uint64_t)most[i].picture ||
            (uint64_t)height * height > 8u * (uint64_t)most[i].picture)) {
        i++;
    }
    return most[i].idc > own ? most[i].idc : own;
}

/* 7.3.2.1 with the same level and buffers as the SPS. 0: it cannot be read */
static size_t write_vps(const uint8_t *nal, size_t len, unsigned level, uint8_t *to, size_t room)
{
    uint8_t b[JOIN_MAX_SET];
    uint8_t out[JOIN_MAX_SET + JOIN_MORE];
    struct writer w = {out, sizeof out, 0, 0};
    size_t used;
    struct reader r = {b, 8u * unescape(nal, len, b, sizeof b, &used), 16, 0};
    unsigned sub_layers;
    unsigned layers;

    if (used != len || r.bits < 8u * (6u + PTL_LEVEL_AT + 1u)) {
        return 0;
    }
    skip(&r, 12);
    sub_layers = get(&r, 3);
    skip(&r, 17);
    if (sub_layers > 6u) {
        return 0;
    }
    skip_profile(&r, sub_layers);
    b[6u + PTL_LEVEL_AT] = (uint8_t)level;
    layers = get(&r, 1) != 0u ? sub_layers + 1u : 1u;
    put_copy(&w, &r, 0, r.at);
    put_buffers(&w, &r, layers);
    return r.bad ? 0u : finish_set(&w, &r, r.at, to, room);
}

/* 7.3.2.2, as far as a slice header depends on it */
static void read_sps(struct sps *s, const uint8_t *nal, size_t len, unsigned per_second)
{
    uint8_t b[JOIN_MAX_SET];
    uint8_t out[JOIN_MAX_SET + JOIN_MORE];
    struct writer w = {out, sizeof out, 0, 0};
    size_t used;
    struct reader r = {b, 8u * unescape(nal, len, b, sizeof b, &used), 16, 0};
    unsigned sub_layers;
    uint32_t width, height, ctb;
    size_t buffers_at;

    s->ok = 0;
    if (used != len || len < 3u) {
        return;
    }
    skip(&r, 4);
    sub_layers = get(&r, 3);
    skip(&r, 1);
    if (sub_layers > 6u) {
        return;
    }
    skip_profile(&r, sub_layers);
    s->id = get_ue_max(&r, 15);
    s->chroma = get_ue_max(&r, 3);
    s->planes = s->chroma == 3u ? get(&r, 1) : 0u;
    width = get_ue_max(&r, 8192);
    height = get_ue_max(&r, 8192);
    s->shown_width = width;
    s->shown_height = height;
    if (get(&r, 1) != 0u) { /* counted in chroma samples; what makes no sense only spoils the numbers to compare */
        const uint32_t x = s->chroma == 1u || s->chroma == 2u ? 2u : 1u;
        const uint32_t y = s->chroma == 1u ? 2u : 1u;

        s->shown_width -= x * get_ue(&r);
        s->shown_width -= x * get_ue(&r);
        s->shown_height -= y * get_ue(&r);
        s->shown_height -= y * get_ue(&r);
    }
    (void)get_ue(&r);
    (void)get_ue(&r);
    s->poc_bits = get_ue_max(&r, 12) + 4u;
    {
        const unsigned layers = get(&r, 1) != 0u ? sub_layers + 1u : 1u;

        s->level = 0;
        if (per_second != 0u && !r.bad) {
            s->level = level_for(width, height, per_second, b[3u + PTL_LEVEL_AT]);
            b[3u + PTL_LEVEL_AT] = (uint8_t)s->level;
        }
        put_copy(&w, &r, 0, r.at);
        put_buffers(&w, &r, layers);
        buffers_at = r.at;
    }
    ctb = get_ue_max(&r, 3) + 3u;
    ctb += get_ue_max(&r, 3);
    for (int i = 0; i < 4; i++) {
        (void)get_ue(&r);
    }
    if (get(&r, 1) != 0u && get(&r, 1) != 0u) {
        skip_scaling(&r);
    }
    skip(&r, 1);
    s->sao = get(&r, 1);
    if (get(&r, 1) != 0u) {
        skip(&r, 8);
        (void)get_ue(&r);
        (void)get_ue(&r);
        skip(&r, 1);
    }
    s->sets = (int)get_ue_max(&r, JOIN_MAX_RPS);
    for (int i = 0; i < s->sets && !r.bad; i++) {
        read_rps(&r, s->set, i, 0, &s->set[i]);
    }
    if (get(&r, 1) != 0u) {
        return; /* long-term references */
    }
    s->tmvp = get(&r, 1);
    if (r.bad || width == 0u || height == 0u || ctb > 6u) {
        return;
    }
    s->width = width;
    s->height = height;
    s->address_bits = log2_up(((width + (1u << ctb) - 1u) >> ctb) * ((height + (1u << ctb) - 1u) >> ctb));
    s->len = finish_set(&w, &r, buffers_at, s->nal, sizeof s->nal);
    s->ok = s->len != 0u;
}

/* 7.3.2.3, the same. The one decoder gets every strip's under the strip's number. */
static void read_pps(struct pps *p, const uint8_t *nal, size_t len, int strip)
{
    uint8_t b[JOIN_MAX_SET];
    uint8_t out[JOIN_MAX_SET + JOIN_MORE];
    struct writer w = {out, sizeof out, 0, 0};
    size_t used;
    struct reader r = {b, 8u * unescape(nal, len, b, sizeof b, &used), 16, 0};
    size_t after_id;

    p->ok = 0;
    if (used != len || len < 3u) {
        return;
    }
    p->id = get_ue_max(&r, 63);
    after_id = r.at;
    p->sps = get_ue_max(&r, 15);
    p->dependent = get(&r, 1);
    p->output = get(&r, 1);
    p->extra = get(&r, 3);
    skip(&r, 1);
    p->cabac = get(&r, 1);
    p->refs = get_ue_max(&r, 14) + 1u;
    (void)get_ue(&r);
    (void)get_ue(&r);
    skip(&r, 2);
    if (get(&r, 1) != 0u) {
        (void)get_ue(&r);
    }
    (void)get_ue(&r);
    (void)get_ue(&r);
    p->chroma_qp = get(&r, 1);
    p->weighted = get(&r, 1);
    skip(&r, 2);
    if (get(&r, 1) != 0u) {
        return; /* tiles */
    }
    p->wpp = get(&r, 1);
    p->across = get(&r, 1);
    p->dbf_override = 0;
    p->dbf_off = 0;
    if (get(&r, 1) != 0u) {
        p->dbf_override = get(&r, 1);
        p->dbf_off = get(&r, 1);
        if (p->dbf_off == 0u) {
            (void)get_ue(&r);
            (void)get_ue(&r);
        }
    }
    if (get(&r, 1) != 0u) {
        skip_scaling(&r);
    }
    p->lists = get(&r, 1);
    (void)get_ue(&r);
    p->slice_ext = get(&r, 1);
    if (get(&r, 1) != 0u || r.bad) {
        return; /* an extension may add to the slice header */
    }
    put_copy(&w, &r, 0, 16);
    put_ue(&w, (uint32_t)strip);
    p->len = finish_set(&w, &r, after_id, p->nal, sizeof p->nal);
    p->ok = p->len != 0u;
}

/* ---- slices ---- */

struct slice {
    struct reader r;
    unsigned type;
    unsigned first;
    int irap;
    int idr;
    uint32_t kind;
    unsigned tmvp;
    size_t a, b;      /* from behind the PPS number to the order count */
    size_t d, end;    /* from behind the references to the alignment */
    const uint8_t *data;
    size_t data_len;
};

/* 7.3.6.1. Returns NULL, or what is wrong. `b` has JOIN_MAX_HEADER bytes. */
static const char *read_slice(struct slice *s, const uint8_t *nal, size_t len, const struct sps *sps, const struct pps *pps,
                              uint8_t *b)
{
    struct reader *r = &s->r;
    size_t used;
    struct rps refs = {0, {{0, 0}}};
    unsigned sao = 0;
    unsigned no_filter;

    *r = (struct reader){b, 8u * unescape(nal, len, b, JOIN_MAX_HEADER, &used), 16, 0};
    s->type = nal[0] >> 1 & 63u;
    s->irap = s->type >= NAL_IRAP;
    s->idr = s->type == NAL_IDR_W || s->type == NAL_IDR_N;
    if (s->type > NAL_IRAP_LAST || (s->type > 9u && s->type < NAL_IRAP) || (nal[0] & 1u) != 0u || nal[1] >> 3 != 0u) {
        return "a kind of slice that is not known";
    }
    s->first = get(r, 1);
    if (s->irap) {
        skip(r, 1);
    }
    {
        const uint32_t id = get_ue(r);

        if (r->bad || !sps->ok || !pps->ok || id != pps->id || pps->sps != sps->id) {
            return "no parameter sets that can be used";
        }
    }
    s->a = r->at;
    if (!s->first) {
        if (pps->dependent && get(r, 1) != 0u) {
            return "dependent slices";
        }
        skip(r, sps->address_bits);
    }
    skip(r, pps->extra);
    s->kind = get_ue(r);
    skip(r, pps->output);
    skip(r, 2u * sps->planes);
    s->b = r->at;
    s->tmvp = 0;
    if (!s->idr) {
        skip(r, sps->poc_bits);
        if (get(r, 1) == 0u) {
            read_rps(r, sps->set, sps->sets, 1, &refs);
        } else if (sps->sets == 0) {
            r->bad = 1;
        } else {
            const uint32_t i = get(r, log2_up((uint32_t)sps->sets));

            if (i >= (uint32_t)sps->sets) {
                r->bad = 1;
            } else {
                refs = sps->set[i];
            }
        }
        if (sps->tmvp) {
            s->tmvp = get(r, 1);
        }
    }
    s->d = r->at;
    if (sps->sao) {
        sao = get(r, 1);
        if (sps->chroma != 0u && !sps->planes) {
            sao |= get(r, 1);
        }
    }
    if (r->bad || s->kind > SLICE_I) {
        return "a broken slice header";
    }
    if (s->kind == SLICE_B) {
        return "B slices";
    }
    if (s->irap && s->kind != SLICE_I) {
        return "a broken slice header";
    }
    if (s->kind == SLICE_P) {
        const uint32_t active = get(r, 1) != 0u ? get_ue(r) + 1u : pps->refs;
        int named = 0;

        for (int i = 0; i < refs.n; i++) {
            named += refs.ref[i].used;
            if (named == 1 && refs.ref[i].used && refs.ref[i].delta != -1) {
                break;
            }
        }
        /* An encoder may list a second picture as usable: with one active entry only the first can be named. */
        if (active != 1u || refs.n == 0 || refs.ref[0].delta != -1 || !refs.ref[0].used) {
            return "another reference than the picture before";
        }
        if (pps->lists && named > 1) {
            return "reordered references";
        }
        if (pps->weighted) {
            return "weighted prediction";
        }
        skip(r, pps->cabac);
        (void)get_ue(r);
    }
    (void)get_ue(r);
    if (pps->chroma_qp) {
        (void)get_ue(r);
        (void)get_ue(r);
    }
    no_filter = pps->dbf_off;
    if (pps->dbf_override && get(r, 1) != 0u) {
        no_filter = get(r, 1);
        if (!no_filter) {
            (void)get_ue(r);
            (void)get_ue(r);
        }
    }
    if (pps->across && (sao || !no_filter)) {
        skip(r, 1);
    }
    if (pps->wpp && get_ue(r) != 0u) {
        return "entry points";
    }
    if (pps->slice_ext) {
        return "an extension of the slice header";
    }
    s->end = r->at;
    if (get(r, 1) != 1u || get(r, (unsigned)((8u - r->at % 8u) % 8u)) != 0u || r->bad) {
        return "a slice header that does not end where it should";
    }
    /* The header's last byte has the alignment bit, so it is not 0: emulation prevention begins anew behind it, and the coded
     * data is the same bytes behind any header. */
    (void)unescape(nal, len, b, r->at / 8u, &used);
    s->data = nal + used;
    s->data_len = len - used;
    return s->data_len != 0u ? NULL : "a slice without data";
}

/* ---- the one stream ---- */

/* What the decoder has; all of it is taken back if it refuses a picture. */
struct held {
    int begun;
    int64_t base;             /* of the order counts: strips * picture + strip - base */
    int64_t before;           /* the order count of the picture given last */
    int64_t newest;           /* and the highest of all */
    uint64_t oldest;          /* pictures before this one have no order count any more */
    int have[OIPC_STRIPS_MAX];
    int64_t poc[OIPC_STRIPS_MAX];
    uint64_t picture[OIPC_STRIPS_MAX];
};

struct strip {
    int has_sets; /* parameter sets came, whatever they were */
    size_t vps_len;
    uint8_t vps[JOIN_MAX_SET];
    struct sps sps;
    struct pps pps;
    size_t told_len; /* the PPS that the decoder has for it */
    uint8_t told[2u * JOIN_MAX_SET];
};

struct oipc_join {
    int n;
    int hold;
    unsigned rate; /* the camera's; 0: the level stays as it came */
    struct held now;
    struct held undo;
    int can_undo;
    int undo_first;
    int undo_strip; /* whose PPS went with it; -1: nobody's */
    size_t sps_len;
    uint8_t sps[2u * JOIN_MAX_SET];
    uint32_t width, height; /* what it says */
    uint32_t shown_width, shown_height;
    struct strip strip[OIPC_STRIPS_MAX];
    const char *why;
    uint8_t *out;
    size_t out_len;
    size_t out_room;
};

static int append(struct oipc_join *j, const uint8_t *p, size_t n)
{
    if (n > j->out_room - j->out_len) {
        const size_t room = 2u * j->out_room + n + 4096u;
        uint8_t *more = realloc(j->out, room);

        if (more == NULL) {
            return -1;
        }
        j->out = more;
        j->out_room = room;
    }
    memcpy(j->out + j->out_len, p, n);
    j->out_len += n;
    return 0;
}

static int append_nal(struct oipc_join *j, const uint8_t *nal, size_t len)
{
    static const uint8_t start[4] = {0, 0, 0, 1};

    return append(j, start, sizeof start) != 0 || append(j, nal, len) != 0 ? -1 : 0;
}

/* The next NAL unit from *at on, without its start code and the zeros behind it. 0: no more */
static int next_nal(const uint8_t *au, size_t len, size_t *at, const uint8_t **nal, size_t *nal_len)
{
    size_t i = *at;
    size_t end;

    while (i + 3u <= len && (au[i] != 0u || au[i + 1u] != 0u || au[i + 2u] != 1u)) {
        i++;
    }
    if (i + 3u > len) {
        return 0;
    }
    i += 3u;
    for (end = i; end + 3u <= len && (au[end] != 0u || au[end + 1u] != 0u || au[end + 2u] != 1u); end++) {
    }
    if (end + 3u > len) {
        end = len;
    }
    *at = end;
    while (end > i && au[end - 1u] == 0u) {
        end--;
    }
    *nal = au + i;
    *nal_len = end - i;
    return 1;
}

static enum oipc_join_result bad(struct oipc_join *j, const char *why)
{
    j->why = why;
    return OIPC_JOIN_BAD;
}

/* 7.3.7 for the picture with order count `poc`: what it is predicted from, and what the others need later */
static void put_refs(struct writer *w, const struct held *h, int n, int strip, int intra, int64_t poc)
{
    struct reader none = {NULL, 0, 0, 0};
    struct rps s = {0, {{0, 0}}};
    uint32_t side[2] = {0, 0};

    for (int k = 0; k < n; k++) {
        if (h->have[k] && !(k == strip && intra)) {
            rps_add(&none, &s, h->poc[k] - poc, k == strip);
        }
    }
    for (int i = 0; i < s.n; i++) {
        side[s.ref[i].delta > 0]++;
    }
    put_ue(w, side[0]);
    put_ue(w, side[1]);
    for (int i = 0; i < s.n; i++) {
        const int32_t from = i == 0 || (uint32_t)i == side[0] ? 0 : s.ref[i - 1].delta;
        const int32_t step = s.ref[i].delta - from;

        put_ue(w, (uint32_t)(step < 0 ? -step : step) - 1u);
        put(w, (uint32_t)s.ref[i].used, 1);
    }
}

static int append_slice(struct oipc_join *j, const struct slice *s, const struct sps *sps, int strip, int first, int intra,
                        int64_t poc)
{
    uint8_t raw[JOIN_MAX_HEADER + JOIN_MORE];
    uint8_t nal[2u * sizeof raw];
    struct writer w = {raw, sizeof raw, 0, 0};
    size_t n = 0;
    unsigned zeros = 0;

    put(&w, (uint32_t)(first ? NAL_IDR_W : NAL_TRAIL_R) << 9 | 1u, 16);
    put(&w, s->first, 1);
    if (first) {
        put(&w, 0, 1);
    }
    put_ue(&w, (uint32_t)strip);
    put_copy(&w, &s->r, s->a, s->b);
    if (!first) {
        put(&w, (uint32_t)poc & ((1u << sps->poc_bits) - 1u), sps->poc_bits);
        put(&w, 0, 1);
        if (sps->sets != 0) {
            put(&w, 0, 1);
        }
        put_refs(&w, &j->now, j->n, strip, intra, poc);
        if (sps->tmvp) {
            /* 7.4.7.1: 0 says that no later picture takes motion from before this one. The other strips do. */
            put(&w, intra ? 1u : s->tmvp, 1);
        }
    }
    put_copy(&w, &s->r, s->d, s->end);
    put_end(&w);
    if (w.full) {
        return -1;
    }
    for (size_t i = 0; i < w.at / 8u; i++) {
        if (zeros >= 2u && raw[i] <= 3u) {
            nal[n++] = 3;
            zeros = 0;
        }
        nal[n++] = raw[i];
        zeros = raw[i] == 0u ? zeros + 1u : 0u;
    }
    return append_nal(j, nal, n) != 0 || append(j, s->data, s->data_len) != 0 ? -1 : 0;
}

/*
 * The order count for this picture. The decoder is told only its low bits and takes the nearest to the picture before
 * (8.3.1), so after a long gap the count goes on close behind the newest one; the distance between a strip's own pictures is
 * then shorter than it was, which only matters to a strip that is damaged by the gap anyway. Returns 0 if it is too old.
 */
static int order_count(struct held *h, int n, int strip, uint64_t picture, unsigned poc_bits, int64_t *poc)
{
    const int64_t half = (int64_t)1 << (poc_bits - 1u);
    int64_t c = (int64_t)(picture * (uint64_t)n) + strip - h->base;

    if (picture < h->oldest || c <= 0 || h->newest - c >= half - n) {
        return 0;
    }
    if (c - h->before > half) {
        const int64_t too_much = (c - h->newest - 1) / n * n;

        h->base += too_much;
        h->oldest = picture;
        c -= too_much;
    }
    *poc = c;
    return 1;
}

/* One that cannot be read goes on as it came: no picture is decoded with what it says. */
static int append_vps(struct oipc_join *j, const struct strip *t)
{
    uint8_t nal[2u * JOIN_MAX_SET];
    const size_t len = t->sps.level != 0u ? write_vps(t->vps, t->vps_len, t->sps.level, nal, sizeof nal) : 0u;

    return len != 0u ? append_nal(j, nal, len) : append_nal(j, t->vps, t->vps_len);
}

enum oipc_join_result oipc_join_feed(struct oipc_join *j, int strip, uint64_t picture, const uint8_t *au, size_t len,
                                     const uint8_t **out, size_t *out_len)
{
    struct strip *t;
    struct slice s;
    struct held h;
    uint8_t header[JOIN_MAX_HEADER];
    const uint8_t *nal;
    size_t nal_len;
    size_t at = 0;
    int slices = 0;
    int intra = 1;
    int irap = 0;
    int first;
    int tells_pps;
    int64_t poc = 0;

    if (j == NULL) {
        return OIPC_JOIN_BAD;
    }
    j->why = "";
    j->can_undo = 0;
    if (au == NULL || len > JOIN_MAX_AU || strip < 0 || strip >= j->n || picture > (uint64_t)1 << 60) {
        return bad(j, "no strip");
    }
    t = &j->strip[strip];

    while (next_nal(au, len, &at, &nal, &nal_len)) {
        const unsigned type = nal_len < 3u ? 63u : nal[0] >> 1 & 63u;

        if (type == NAL_VPS && nal_len <= sizeof t->vps) {
            memcpy(t->vps, nal, nal_len);
            t->vps_len = nal_len;
        } else if (type == NAL_SPS) {
            read_sps(&t->sps, nal, nal_len, (unsigned)j->n * j->rate);
            t->has_sets = 1;
        } else if (type == NAL_PPS) {
            read_pps(&t->pps, nal, nal_len, strip);
        } else if (type < NAL_VPS && !t->has_sets) {
            return OIPC_JOIN_WAIT; /* joined in the middle: they come with its keyframe */
        } else if (type < NAL_VPS) {
            const char *why = read_slice(&s, nal, nal_len, &t->sps, &t->pps, header);

            if (why != NULL) {
                return bad(j, why);
            }
            if (s.first != (slices == 0)) {
                return bad(j, "not one whole picture");
            }
            irap = slices == 0 ? s.irap : irap;
            if (s.irap != irap) {
                return bad(j, "not one whole picture");
            }
            intra = intra && s.kind == SLICE_I;
            slices++;
        }
    }
    if (slices == 0) {
        return bad(j, "no picture");
    }

    first = !j->now.begun;
    if (!first && (t->sps.len != j->sps_len || memcmp(t->sps.nal, j->sps, j->sps_len) != 0)) {
        if (strip != 0 || !irap) {
            return bad(j, t->sps.ok && (t->sps.shown_width != j->shown_width || t->sps.shown_height != j->shown_height)
                              ? "its size is not that of strip 0: all strips need the same size"
                              : "another SPS than in strip 0");
        }
        first = 1; /* the air unit changed its settings */
    }
    if (first) {
        if (strip != 0 || !irap) {
            return OIPC_JOIN_WAIT;
        }
        if (t->vps_len == 0u) {
            return bad(j, "no parameter sets that can be used");
        }
        memset(&h, 0, sizeof h);
        h.begun = 1;
        h.base = (int64_t)(picture * (uint64_t)j->n);
        h.oldest = picture;
        for (int k = 0; k < j->n; k++) {
            j->strip[k].told_len = 0;
        }
    } else {
        h = j->now;
        if (h.have[strip] && picture <= h.picture[strip]) {
            return OIPC_JOIN_LATE;
        }
        if (!intra && (!h.have[strip] || (j->hold && picture != h.picture[strip] + 1u))) {
            return OIPC_JOIN_WAIT;
        }
        if (!order_count(&h, j->n, strip, picture, t->sps.poc_bits, &poc)) {
            return OIPC_JOIN_LATE;
        }
        for (int k = 0; k < j->n; k++) {
            if (h.have[k] && poc - h.poc[k] >= JOIN_MAX_DELTA) {
                h.have[k] = 0; /* too long ago to be named: that strip waits for its keyframe */
            }
        }
        if (!intra && !h.have[strip]) {
            return OIPC_JOIN_WAIT;
        }
    }

    j->undo = j->now;
    j->now = h;
    j->out_len = 0;
    tells_pps = t->told_len != t->pps.len || memcmp(t->told, t->pps.nal, t->pps.len) != 0;
    if ((first && (append_vps(j, t) != 0 || append_nal(j, t->sps.nal, t->sps.len) != 0)) ||
        (tells_pps && append_nal(j, t->pps.nal, t->pps.len) != 0)) {
        j->now = j->undo;
        return bad(j, "no memory");
    }
    at = 0;
    while (next_nal(au, len, &at, &nal, &nal_len)) {
        if (nal_len < 3u || (nal[0] >> 1 & 63u) >= NAL_VPS) { /* as above: the first bit says nothing */
            continue;
        }
        if (read_slice(&s, nal, nal_len, &t->sps, &t->pps, header) != NULL ||
            append_slice(j, &s, &t->sps, strip, first, intra, poc) != 0) {
            j->now = j->undo;
            return bad(j, "no memory");
        }
    }

    if (first) {
        memcpy(j->sps, t->sps.nal, t->sps.len);
        j->sps_len = t->sps.len;
        j->width = t->sps.width;
        j->height = t->sps.height;
        j->shown_width = t->sps.shown_width;
        j->shown_height = t->sps.shown_height;
    }
    if (tells_pps) {
        memcpy(t->told, t->pps.nal, t->pps.len);
        t->told_len = t->pps.len;
    }
    j->now.have[strip] = 1;
    j->now.poc[strip] = poc;
    j->now.picture[strip] = picture;
    j->now.before = poc;
    j->now.newest = poc > j->now.newest ? poc : j->now.newest;
    j->can_undo = 1;
    j->undo_first = first;
    j->undo_strip = tells_pps ? strip : -1;
    *out = j->out;
    *out_len = j->out_len;
    return OIPC_JOIN_GIVE;
}

void oipc_join_not_taken(struct oipc_join *j)
{
    if (j == NULL || !j->can_undo) {
        return;
    }
    j->can_undo = 0;
    if (j->undo_first) {
        oipc_join_reset(j);
        return;
    }
    j->now = j->undo;
    if (j->undo_strip >= 0) {
        j->strip[j->undo_strip].told_len = 0;
    }
}

void oipc_join_reset(struct oipc_join *j)
{
    if (j != NULL) {
        memset(&j->now, 0, sizeof j->now);
        j->can_undo = 0;
    }
}

int oipc_join_coded_size(const struct oipc_join *j, int *width, int *height)
{
    if (j == NULL || j->width == 0u) {
        return 0;
    }
    *width = (int)j->width;
    *height = (int)j->height;
    return 1;
}

const char *oipc_join_why(const struct oipc_join *j) { return j != NULL && j->why != NULL ? j->why : ""; }

struct oipc_join *oipc_join_create(int strips, int hold)
{
    struct oipc_join *j;

    if (strips < 1 || strips > OIPC_STRIPS_MAX) {
        return NULL;
    }
    j = calloc(1, sizeof *j);
    if (j != NULL) {
        j->n = strips;
        j->hold = hold;
        j->rate = OIPC_JOIN_RATE;
    }
    return j;
}

void oipc_join_rate(struct oipc_join *j, int pictures_per_second)
{
    if (j != NULL) {
        j->rate = pictures_per_second > 0 && pictures_per_second <= 10000 ? (unsigned)pictures_per_second : 0u;
    }
}

void oipc_join_destroy(struct oipc_join *j)
{
    if (j != NULL) {
        free(j->out);
        free(j);
    }
}
