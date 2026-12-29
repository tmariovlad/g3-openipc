/*
 * oipc_ldpc_test.c — host test of service/onboard/ofdm_ldpc.c with the frames of test/oipc_ldpc_ref.py.
 *
 *   plans FILE                               the layout of every listed frame
 *   frames FILE                              clean, then with some soft values wrong
 *   fer FILE CODE EBN0_DB N ITER [MAX_BAD [GAIN]]   frame error rate of one code in white noise
 *   garbage SEED N                           lengths and soft values made up
 *   mutants FILE                             only when built with LDPC_SOURCE, a copy of ofdm_ldpc.c whose shift table can
 *                                            be written: each of the shifts wrong by one, then missing, must be noticed
 * Each ends with a digest of all that the decoder returned, to compare the NEON and the portable build.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifdef LDPC_SOURCE
#include LDPC_SOURCE
#endif
#include "ofdm_ldpc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_rng = 0x9E3779B97F4A7C15ull, g_digest = 0xCBF29CE484222325ull;
static unsigned g_failed;

static uint64_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng * 0x2545F4914F6CDD1Dull;
}

static double gauss(void)
{
    const double u = ((double)(rnd() >> 11) + 1.0) / 9007199254740993.0, w = (double)(rnd() >> 11) / 9007199254740992.0;
    return sqrt(-2.0 * log(u)) * cos(6.283185307179586 * w);
}

static void digest(const void *p, size_t n)
{
    for (const uint8_t *b = p; n--; b++) g_digest = (g_digest ^ *b) * 0x100000001B3ull;
}

static int decode(const ofdm_ldpc_plan_t *p, const int8_t *llr, uint8_t *out, unsigned max_iter, ofdm_ldpc_stats_t *st)
{
    const int rc = ofdm_ldpc_decode(p, llr, p->n_avbits, out, p->n_pld / 8u, max_iter, st);
    digest(&rc, sizeof(rc));
    digest(st, sizeof(*st));
    digest(out, p->n_pld / 8u);
    return rc;
}

#define FAIL(...) do { if (g_failed++ < 5u) { printf("FAIL " __VA_ARGS__); putchar('\n'); } } while (0)

typedef struct { uint32_t length, n_cbps, rate, m_stbc, want[10]; } head_t;

static int same_plan(const uint32_t w[10], const ofdm_ldpc_plan_t *p)
{
    const uint32_t got[10] = {p->n_pld, p->n_avbits, p->n_sym, p->n_cw, p->n_shrt, p->n_punc, p->n_rep, p->cw_len, p->rate, p->extra};
    return memcmp(w, got, sizeof(got)) == 0;
}

static ofdm_ldpc_plan_t plan_of(const uint32_t w[10])
{
    return (ofdm_ldpc_plan_t){w[0], w[1], w[2], w[3], w[4], w[5], w[6], (uint16_t)w[7], (uint8_t)w[8], (uint8_t)w[9]};
}

static void *room(size_t n)
{
    void *p = malloc(n ? n : 1u); /* exact sizes, for the address sanitizer */
    if (!p) exit(2);
    return p;
}

/* the sender's bits, and the data it sent */
static int next_frame(FILE *f, head_t *h, uint8_t **data, uint8_t **sent)
{
    if (fread(h, sizeof(*h), 1, f) != 1) return 0;
    const size_t nd = h->want[0] / 8u, ns = (h->want[1] + 7u) / 8u;
    *data = room(nd);
    *sent = room(ns);
    if (fread(*data, 1, nd, f) != nd || fread(*sent, 1, ns, f) != ns) exit(2);
    return 1;
}

static void run_plans(FILE *f)
{
    head_t h;
    unsigned n = 0;
    while (fread(&h, sizeof(h), 1, f) == 1) {
        ofdm_ldpc_plan_t p;
        n++;
        if (ofdm_ldpc_plan(h.length, h.n_cbps, h.rate, h.m_stbc, &p) != 0 || !same_plan(h.want, &p))
            FAIL("plan: %u bytes, %u bits per symbol, rate %u, stbc %u", h.length, h.n_cbps, h.rate, h.m_stbc);
    }
    ofdm_ldpc_plan_t p;
    if (ofdm_ldpc_plan(0, 52, 0, 1, &p) != -1 || ofdm_ldpc_plan(65536, 52, 0, 1, &p) != -1 ||
        ofdm_ldpc_plan(100, 0, 0, 1, &p) != -1 || ofdm_ldpc_plan(100, 4000, 0, 1, &p) != -1 ||
        ofdm_ldpc_plan(100, 52, 4, 1, &p) != -1 || ofdm_ldpc_plan(100, 52, 0, 0, &p) != -1 ||
        ofdm_ldpc_plan(100, 52, 0, 3, &p) != -1 || ofdm_ldpc_plan(100, 52, 0, 1, NULL) != -1)
        FAIL("a frame that cannot exist gets a plan");
    printf("plans: %u\n", n);
}

static void run_frames(FILE *f)
{
    head_t h;
    uint8_t *data, *sent;
    unsigned n = 0, repaired = 0;
    while (next_frame(f, &h, &data, &sent)) {
        ofdm_ldpc_plan_t p;
        ofdm_ldpc_stats_t st;
        const uint32_t bits = h.want[1], bytes = h.want[0] / 8u;
        int8_t *llr = room(bits);
        uint8_t *out = room(bytes);
        n++;
        if (ofdm_ldpc_plan(h.length, h.n_cbps, h.rate, h.m_stbc, &p) != 0 || !same_plan(h.want, &p)) {
            FAIL("plan of the frame of %u bytes, %u bits per symbol, rate %u", h.length, h.n_cbps, h.rate);
        } else {
            for (uint32_t i = 0; i < bits; i++) llr[i] = sent[i / 8u] >> (i % 8u) & 1 ? 7 : -7;
            if (decode(&p, llr, out, 20, &st) != 0 || memcmp(out, data, bytes) != 0)
                FAIL("clean: %u bytes, %u bits per symbol, rate %u, stbc %u", h.length, h.n_cbps, h.rate, h.m_stbc);
            /* A punctured word has erasures, so only a word with all its bits is proven without an iteration */
            if (p.n_punc == 0u && st.iters != 0u) FAIL("clean frame of %u bytes took %u iterations", h.length, st.iters);
            /* two in a hundred wrong and weak, which every rate corrects unless much is punctured */
            for (uint32_t i = 0; i < bits; i++) {
                const int8_t good = (int8_t)(2 + rnd() % 6u);
                llr[i] = rnd() % 50u == 0 ? -2 : good;
                if (!(sent[i / 8u] >> (i % 8u) & 1)) llr[i] = (int8_t)-llr[i];
            }
            const int rc = decode(&p, llr, out, 20, &st);
            if (rc == 0 && memcmp(out, data, bytes) != 0) FAIL("noisy: %u bytes at rate %u wrong but said good", h.length, h.rate);
            repaired += rc == 0;
        }
        free(llr); free(out); free(data); free(sent);
    }
    printf("frames: %u, repaired %u\n", n, repaired);
    if (repaired * 100u < n * 97u) FAIL("only %u of %u noisy frames repaired", repaired, n);
}

static void run_fer(FILE *f, unsigned code, double ebn0, unsigned words, unsigned max_iter, unsigned max_bad, double gain)
{
    head_t h;
    uint8_t *data[1024], *sent[1024];
    unsigned have = 0;
    ofdm_ldpc_plan_t p = {0};
    uint8_t *d, *s;
    while (next_frame(f, &h, &d, &s)) {
        if ((h.want[7] / 648u - 1u) * 4u + h.want[8] == code && have < 1024u) {
            p = plan_of(h.want);
            data[have] = d;
            sent[have++] = s;
        } else { free(d); free(s); }
    }
    if (!have) exit(2);
    static const double rate[4] = {1.0 / 2, 2.0 / 3, 3.0 / 4, 5.0 / 6};
    const double sigma = sqrt(1.0 / (2.0 * rate[p.rate] * pow(10.0, ebn0 / 10.0)));
    int8_t *llr = room(p.n_avbits);
    uint8_t *out = room(p.n_pld / 8u);
    unsigned bad = 0, silent = 0, parity_only = 0;
    uint64_t iters = 0;
    for (unsigned w = 0; w < words; w++) {
        const uint8_t *b = sent[w % have];
        for (uint32_t i = 0; i < p.n_avbits; i++) {
            const double y = ((b[i / 8u] >> (i % 8u) & 1 ? 1.0 : -1.0) + sigma * gauss()) * gain;
            llr[i] = (int8_t)lrint(y > 127.0 ? 127.0 : y < -128.0 ? -128.0 : y); /* the decoder clips at 7 */
        }
        ofdm_ldpc_stats_t st;
        const int rc = decode(&p, llr, out, max_iter, &st), wrong = memcmp(out, data[w % have], p.n_pld / 8u) != 0;
        iters += st.iters;
        bad += rc != 0 || wrong;
        silent += rc == 0 && wrong;
        parity_only += rc != 0 && !wrong;
    }
    for (unsigned i = 0; i < have; i++) { free(data[i]); free(sent[i]); }
    free(llr); free(out);
    printf("fer: n=%u rate=%u ebn0=%.2f iter=%u words=%u bad=%u silent=%u parity_only=%u mean_iter=%.2f fer=%.2e\n", p.cw_len, p.rate,
           ebn0, max_iter, words, bad, silent, parity_only, (double)iters / words, (double)bad / words);
    if (bad > max_bad || silent) FAIL("%u bad words, at most %u allowed; %u wrong without a parity error", bad, max_bad, silent);
}

static void run_garbage(uint64_t seed, unsigned n)
{
    unsigned planned = 0, decoded = 0;
    g_rng ^= seed * 0xD1342543DE82EF95ull;
    for (unsigned k = 0; k < n; k++) {
        ofdm_ldpc_plan_t p;
        ofdm_ldpc_stats_t st;
        const uint32_t len = k % 8u ? (uint32_t)(rnd() % 1600u) : (uint32_t)(rnd() % 70000u), bits = (uint32_t)(rnd() % 700u);
        const unsigned rate = (unsigned)(rnd() % 5u), m_stbc = (unsigned)(rnd() % 3u);
        if (ofdm_ldpc_plan(len, bits, rate, m_stbc, &p) != 0) continue;
        planned++;
        if (p.n_avbits != p.n_sym * bits || p.n_avbits < p.n_pld) FAIL("plan of %u bytes does not add up", len);
        int8_t *llr = room(p.n_avbits);
        uint8_t *out = room(p.n_pld / 8u);
        for (uint32_t i = 0; i < p.n_avbits; i++) llr[i] = (int8_t)(rnd() >> 13); /* the whole int8 range */
        const unsigned max_iter = (unsigned)(rnd() % 6u);
        const int rc = decode(&p, llr, out, max_iter, &st);
        if (rc < 0 || (rc == 0) != (st.cw_ok == p.n_cw)) FAIL("garbage of %u bytes returned %d", len, rc);
        decoded += rc == 0;
        /* too little room on either side, then a plan somebody wrote over */
        if (ofdm_ldpc_decode(&p, llr, p.n_avbits - 1u, out, p.n_pld / 8u, 2, &st) != -1 ||
            ofdm_ldpc_decode(&p, llr, p.n_avbits, out, p.n_pld / 8u - 1u, 2, &st) != -1) FAIL("too small a buffer is accepted");
        uint32_t word[sizeof(p) / 4u];
        memcpy(word, &p, sizeof(p));
        const size_t which = rnd() % (sizeof(p) / 4u);
        word[which] ^= (uint32_t)1u << (rnd() % 32u);
        ofdm_ldpc_plan_t broken;
        memcpy(&broken, word, sizeof(p));
        (void)ofdm_ldpc_decode(&broken, llr, p.n_avbits, out, p.n_pld / 8u, 1, NULL);
        free(llr); free(out);
    }
    const ofdm_ldpc_plan_t none = {0};
    int8_t l = 0;
    uint8_t o = 0;
    if (ofdm_ldpc_decode(&none, &l, 1, &o, 1, 1, NULL) != -1) FAIL("an empty plan is accepted");
    printf("garbage: %u planned, %u decoded\n", planned, decoded);
    if (planned < n / 2u) FAIL("hardly any garbage reached the decoder");
}

#ifdef LDPC_SOURCE
static unsigned survives(const ofdm_ldpc_plan_t *p, uint8_t *const sent, const uint8_t *data)
{
    int8_t llr[1944];
    uint8_t out[1620 / 8];
    memset(s_code, 0, sizeof(s_code));
    code_init();
    for (uint32_t i = 0; i < p->n_avbits; i++) llr[i] = sent[i / 8u] >> (i % 8u) & 1 ? 7 : -7;
    return ofdm_ldpc_decode(p, llr, p->n_avbits, out, sizeof(out), 2, NULL) == 0 && memcmp(out, data, p->n_pld / 8u) == 0;
}

static void run_mutants(FILE *f)
{
    head_t h;
    uint8_t *data, *sent;
    unsigned seen = 0, tried = 0;
    (void)pthread_once(&s_code_once, code_init); /* or the decoder does it again on top of ours */
    while (next_frame(f, &h, &data, &sent)) {
        const unsigned c = (h.want[7] / 648u - 1u) * 4u + h.want[8];
        const ofdm_ldpc_plan_t p = plan_of(h.want);
        if (!(seen & 1u << c)) {
            seen |= 1u << c;
            if (!survives(&p, sent, data)) FAIL("code %u fails unchanged", c);
            for (unsigned i = 0; i < k_rows[c % 4u] * 24u; i++) {
                int8_t *s = &k_shift[c][i / 24u][i % 24u];
                const int8_t was = *s;
                if (was < 0) continue;
                *s = (int8_t)((was + 1) % (int)(h.want[7] / 24u));
                if (survives(&p, sent, data)) FAIL("code %u: row %u column %u may be wrong by one", c, i / 24u, i % 24u);
                *s = -1;
                if (survives(&p, sent, data)) FAIL("code %u: row %u column %u may be missing", c, i / 24u, i % 24u);
                *s = was;
                tried++;
            }
        }
        free(data); free(sent);
    }
    printf("mutants: %u shifts of codes %03x\n", tried, seen);
    if (seen != 0xFFFu || tried != 1037u) FAIL("not every shift was tried");
}
#endif

int main(int argc, char **argv)
{
    const char *what = argc > 2 ? argv[1] : "";
    FILE *f = NULL;
    if (*what && strcmp(what, "garbage") != 0 && !(f = fopen(argv[2], "rb"))) return 2;
    if (!strcmp(what, "plans")) run_plans(f);
    else if (!strcmp(what, "frames")) run_frames(f);
    else if (!strcmp(what, "fer") && argc >= 7)
        run_fer(f, (unsigned)atoi(argv[3]), atof(argv[4]), (unsigned)atoi(argv[5]), (unsigned)atoi(argv[6]),
                argc > 7 ? (unsigned)atoi(argv[7]) : ~0u, argc > 8 ? atof(argv[8]) : 4.0);
#ifdef LDPC_SOURCE
    else if (!strcmp(what, "mutants")) run_mutants(f);
#endif
    else if (!strcmp(what, "garbage") && argc >= 4) run_garbage((uint64_t)atoll(argv[2]), (unsigned)atoi(argv[3]));
    else return 2;
    if (f) fclose(f);
    printf("%s digest %016llx\n", g_failed ? "FAILED" : "PASS", (unsigned long long)g_digest);
    return g_failed != 0;
}
