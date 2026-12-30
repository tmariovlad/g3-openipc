/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * oipc_onboard_ring_test.c — the ring that holds the samples of the bursts that wait: none is written over while a decoder
 * still reads it, whatever order they end in, and all of it together stays small.
 */
#include "../service/onboard/transport_sparrow2_sdr.c"

#include <assert.h>

static uint32_t g_rand = 1;

static uint32_t next(uint32_t below)
{
    g_rand = g_rand * 1103515245u + 12345u;
    return (g_rand >> 8) % below;
}

static int8_t g_in[OFDM_MAX_BURST_RAW * 8u];

static void check(const sp2_burst_slot_t *slot, int8_t mark)
{
    assert(slot->i_raw[0] == mark && slot->i_raw[slot->n_raw - 1u] == mark && slot->i_raw[slot->n_raw] == 0);
    assert(slot->q_raw[0] == mark && slot->q_raw[slot->n_raw - 1u] == mark && slot->q_raw[slot->n_raw + 31u] == 0);
    if (slot->raw_iq8x4) assert(slot->raw_iq8x4[0] == mark && slot->raw_iq8x4[slot->n_raw * 8u - 1u] == mark);
    if (slot->i_raw2) assert(slot->i_raw2[slot->n_raw - 1u] == mark && slot->q_raw2[slot->n_raw - 1u] == mark);
}

/* kind 1: one antenna, 2: two, 4: all */
static void run(sp2_ctx_t *s, int kind, size_t longest, unsigned rounds, size_t at_least)
{
    static int8_t mark[SP2_BURST_SLOTS];
    size_t waiting = 0, most = 0;
    for (unsigned r = 0; r < rounds; r++) {
        const size_t n = 640u + next((uint32_t)(longest - 640u));
        const int8_t m = (int8_t)(1 + r % 100);
        const size_t slot = s->b_tail, before = s->b_count;
        const size_t need = n * (kind == 1 ? 2u : kind == 2 ? 4u : 10u) + 6u * 48u;
        /* Never wait here: on the host a full ring would. */
        pthread_mutex_lock(&s->b_mu);
        const int room = sp2_ring_place(s, need) != NULL;
        pthread_mutex_unlock(&s->b_mu);
        if (room) {
            memset(g_in, m, n * (kind == 4 ? 8u : 1u));
            if (kind == 1) sp2_on_burst(g_in, g_in, n, 0, s);
            if (kind == 2) sp2_on_burst2(g_in, g_in, g_in, g_in, n, 0, 1, s);
            if (kind == 4) sp2_on_burst4(g_in, g_in, g_in, n, 0, 1, s);
            assert(s->b_count == before + 1u);
            assert(s->burst_q[slot].ring_end <= SP2_RING_BYTES);
            mark[slot] = m;
            waiting++;
            if (waiting > most) most = waiting;
        }
        for (size_t i = 0; i < SP2_BURST_SLOTS; i++) {
            if (s->burst_q[i].busy) check(&s->burst_q[i], mark[i]);
        }
        /* The decoders end in any order. */
        for (unsigned tries = room ? next(3) : 8u; tries > 0u; tries--) {
            const size_t i = next(SP2_BURST_SLOTS);
            if (!s->burst_q[i].busy) continue;
            s->burst_q[i].busy = 0;
            s->b_count--;
            waiting--;
        }
    }
    printf("kind %d: %zu bursts at most\n", kind, most);
    assert(most >= at_least);
    for (size_t i = 0; i < SP2_BURST_SLOTS; i++) s->burst_q[i].busy = 0;
    s->b_count = 0;
}

int main(void)
{
    static sp2_ctx_t s;
    pthread_mutex_init(&s.b_mu, NULL);
    pthread_cond_init(&s.b_cv, NULL);
    pthread_cond_init(&s.b_space_cv, NULL);
    s.burst_q = calloc(SP2_BURST_SLOTS, sizeof(*s.burst_q));
    s.ring = malloc(SP2_RING_BYTES);
    assert(s.burst_q && s.ring);
    /* Of some 90 MB that the goggles have free, for all programs together */
    assert(SP2_RING_BYTES + SP2_BURST_SLOTS * sizeof(*s.burst_q) < 17u * 1000u * 1000u);
    run(&s, 1, 4000u, 4000u, 30u);
    run(&s, 1, OFDM_MAX_BURST_RAW, 1500u, 30u);
    run(&s, 2, OFDM_MAX_BURST_RAW, 800u, 16u);
    run(&s, 4, OFDM_MAX_BURST_RAW, 400u, 8u);
    run(&s, 4, 12000u, 1500u, 30u);
    free(s.ring);
    free(s.burst_q);
    puts("oipc_onboard_ring_test: ok");
    return 0;
}
