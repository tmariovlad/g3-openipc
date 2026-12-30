// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * oipc_onboard_transport_test.c — the order in which decoded bursts leave the onboard transport, at times set here. The
 * transport's source is included, so that its clock can be replaced and its queues filled by hand.
 */
#define _GNU_SOURCE
#include <time.h>

static long g_ms;

static int test_clock(clockid_t id, struct timespec *ts)
{
    (void)id;
    ts->tv_sec = 100 + g_ms / 1000;
    ts->tv_nsec = g_ms % 1000 * 1000000L;
    return 0;
}

#define clock_gettime test_clock
#include "transport_sparrow2_sdr.c"
#undef clock_gettime

static int g_failed;
static int g_out[256];
static size_t g_n_out;

static void check(int ok, const char *what)
{
    if (ok) return;
    printf("ERROR: %s; out:", what);
    for (size_t i = 0; i < g_n_out; i++) printf(" %d", g_out[i]);
    printf("\n");
    g_failed = 1;
}

static void on_frame(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    (void)len; (void)meta; (void)user;
    if (g_n_out < sizeof(g_out) / sizeof(g_out[0])) g_out[g_n_out++] = psdu[0];
}

static sp2_ctx_t *begin(void)
{
    sp2_ctx_t *s = calloc(1, sizeof(*s));
    if (!s) exit(2);
    s->burst_q = calloc(SP2_BURST_SLOTS, sizeof(*s->burst_q));
    s->out_q = calloc(SP2_OUT_SLOTS, sizeof(*s->out_q));
    if (!s->burst_q || !s->out_q) exit(2);
    pthread_mutex_init(&s->status_mu, NULL);
    pthread_mutex_init(&s->b_mu, NULL);
    pthread_cond_init(&s->b_cv, NULL);
    pthread_cond_init(&s->b_space_cv, NULL);
    pthread_mutex_init(&s->o_mu, NULL);
    pthread_cond_init(&s->o_cv, NULL);
    s->forced_ant = -1;
    s->bw_mhz = 10;
    s->onboard_frame_cb = on_frame;
    s->reorder_hold_ns = SP2_REORDER_HOLD_NS;
    g_n_out = 0;
    return s;
}

/* Burst number seq, one frame, is decoded at that time. */
static void done(sp2_ctx_t *s, long ms, int seq)
{
    static sp2_frames_t f;
    g_ms = ms;
    f.count = 1;
    f.used = f.frame[0].len = 1;
    f.data[0] = (uint8_t)seq;
    sp2_seq_complete(s, (uint64_t)seq, sp2_now_ns(), &f, 0);
}

static int in_order(int n)
{
    if (g_n_out != (size_t)n) return 0;
    for (int i = 0; i < n; i++) if (g_out[i] != i) return 0;
    return 1;
}

/* Two slow bursts one after the other, each done well within the hold time, always with later ones waiting behind them. */
static void test_slow_bursts_in_turn(void)
{
    sp2_ctx_t *s = begin();
    for (int i = 1; i < 20; i++) done(s, 5 + i, i);
    done(s, 25, 21);
    done(s, 26, 0);
    check(in_order(20), "after the first slow burst");
    for (int i = 22; i < 40; i++) done(s, 26 + i - 22, i);
    done(s, 44, 41);
    done(s, 45, 20);
    check(in_order(40), "after the second slow burst");
    done(s, 52, 42);
    done(s, 58, 40);
    check(in_order(43) && s->reorder_drop == 0 && s->reorder_to == 0, "a burst was given up although it was not late");
    sp2_free_ctx(s);
}

/* A burst that never comes is waited for as long as before, and no longer. */
static void test_lost_burst(void)
{
    sp2_ctx_t *s = begin();
    done(s, 0, 0);
    done(s, 10, 2);
    done(s, 54, 3);
    check(g_n_out == 1, "a burst was given up before its time");
    done(s, 55, 4);
    check(g_n_out == 4 && g_out[1] == 2 && s->reorder_to == 1, "the bursts behind a lost one do not go out");
    done(s, 56, 1);
    check(g_n_out == 4 && s->reorder_drop == 1, "a late burst went out behind younger ones");
    sp2_free_ctx(s);
}

/* The window is full: the burst waited for is given up, and the next one has only now become the first. */
static void test_full_window(void)
{
    sp2_ctx_t *s = begin();
    done(s, 0, 2);
    done(s, 40, (int)SP2_REORDER_SLOTS);
    done(s, 46, 3);
    done(s, 50, 1);
    check(g_n_out == 3 && g_out[0] == 1 && g_out[2] == 3 && s->reorder_drop == 0, "the burst behind the one given up was given up too");
    sp2_free_ctx(s);
}

/* What the log says after n more frames of a kind that cannot be received: the number of lines */
static int lines_after(sp2_ctx_t *s, int kind, uint64_t n)
{
    FILE *const err = stderr, *const log = tmpfile();
    uint64_t add[SP2_REFUSALS] = {0};
    int lines = 0;
    if (!log) exit(2);
    add[kind] = n;
    stderr = log;
    sp2_report_refused(s, add);
    stderr = err;
    rewind(log);
    for (int c; (c = fgetc(log)) != EOF;) lines += c == '\n';
    fclose(log);
    return lines;
}

/* A neighbour's frames of one kind must not silence the word about the air unit's of another. */
static void test_refused_kinds(void)
{
    sp2_ctx_t *s = begin();
    check(lines_after(s, 0, 7) == 0 && lines_after(s, 0, 1) == 1, "eight refused frames are not named");
    check(lines_after(s, 0, 100) == 0, "the same kind of frame is named again");
    check(lines_after(s, 1, 8) == 1, "a second kind of refused frame is not named");
    sp2_free_ctx(s);
    s = begin();
    s->fcs_ok = 100;
    check(lines_after(s, 0, 99) == 0 && lines_after(s, 0, 1) == 1, "fewer refused frames than good ones are named");
    sp2_free_ctx(s);
}

/* Told to stop with bursts still waiting, a worker leaves them: the radio's owner waits for it to end. */
static void test_stop_leaves_the_queue(void)
{
    sp2_ctx_t *s = begin();
    for (unsigned i = 0; i < 3; i++) {
        s->burst_q[i].n_raw = 1000;
        s->burst_q[i].ant_used2 = 0xFFu;
        s->burst_q[i].seq = i;
    }
    s->b_count = 3;
    s->stop = 1;
    sp2_worker_thread(s);
    check(s->b_count == 3, "bursts were decoded after the stop");
    sp2_free_ctx(s);
}

int main(void)
{
    test_slow_bursts_in_turn();
    test_lost_burst();
    test_full_window();
    test_refused_kinds();
    test_stop_leaves_the_queue();
    if (!g_failed) printf("OK: onboard transport\n");
    return g_failed;
}
