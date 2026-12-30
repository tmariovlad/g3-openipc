/*
 * fake_radio.c -- the Sparrow2 radio behind the USB calls of the goggles build of oipc_onboard.
 *
 * Linked with GNU ld --wrap into a host build of that program (-D__ANDROID__). The stream client, the guardian, the
 * locks, the preflight checks, parking and tuning are the real ones; loading, putting back and the temperature are not.
 * Every step but the reads of the radio's memory is written to OIPC_FAKE_RADIO_LOG, one per line, with the bytes of each
 * request. The memory holds what DJI's firmware has there once it searches for an aircraft.
 *
 *   OIPC_FAKE_RADIO_IQ     samples in the stream's own layout (8 bytes a sample for four antennas, 2 for one); a quiet
 *                          signal without it and after its end
 *   OIPC_FAKE_RADIO_FAULT  what goes wrong, see the calls of fault()
 *   OIPC_FAKE_RADIO_FAULTY how many streams have the fault (default: all)
 *   OIPC_FAKE_RADIO_FAULT_FROM how many good frames such a stream has first (default: none)
 *   OIPC_FAKE_RADIO_US     microseconds a frame takes (default 200)
 *   OIPC_FAKE_RADIO_LATE   milliseconds until the first answer of a stream (default 0)
 *   OIPC_FAKE_RADIO_DEAF   the same for the first answer to a request that continues a stream
 *   OIPC_FAKE_RADIO_PEAK   peak of the quiet signal (default 80: the gain control leaves it alone)
 *   OIPC_FAKE_RADIO_PING   what PING answers
 *   OIPC_FAKE_RADIO_FLIP   the byte of the loaded program that arrived wrong (default: none)
 *   OIPC_FAKE_RADIO_SHIFTS one-antenna streams: the frames' packing shifts in turn, e.g. "4 2" (default 4). The samples
 *                          of the file are the top 8 of the radio's 12 bits, which is a shift of 4; a smaller one sends
 *                          more of the low bits and saturates earlier, a larger one loses bits
 *   OIPC_FAKE_RADIO_LEVEL  one-antenna streams: the peak that a frame's header names (default: the samples' own)
 *   OIPC_FAKE_RADIO_SECOND what goes wrong while the second core's program is loaded, see the calls of second_fault()
 *   OIPC_FAKE_RADIO_SECOND_FLIP the byte of that program that arrived wrong (default: none)
 *   OIPC_FAKE_RADIO_IDLE   the word of the second core's idle loop once DJI's firmware is loaded (default: DJI's), and
 *   OIPC_FAKE_RADIO_IDLE_THEN the same after the check of the firmware's words (default: no change)
 *   OIPC_FAKE_RADIO_FOUR   what goes wrong with streams of four antennas: refused, unflagged, or silent: the second core
 *                          stops in the middle of one and never answers again
 *   OIPC_FAKE_RADIO_SOC    the processor's temperature in millidegrees before a start (default 45000), and
 *   OIPC_FAKE_RADIO_SOC_THEN the same afterwards
 *   OIPC_FAKE_RADIO_ARMED  an O4 aircraft is armed while DJI's service stops
 *   OIPC_FAKE_RADIO_GUARDIAN when the guardian is killed: load, or stream
 *   OIPC_FAKE_RADIO_FRAMES the lengths of the frames, checksum included, that the decoder finds where there is one, e.g.
 *                          "300 60": a burst of several without a capture of it. The real one decides when it is found
 *   OIPC_FAKE_RADIO_EVERY  only in every so many packets, by their sequence number; the others vanish (default 1)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "iq_cap_safety.h"
#include "ofdm_types.h"
#include "oipc_radio_hook.h"
#include "radio_guard.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOOK_MAGIC  0x494a444fu
#define FRAME_MAGIC 0x31505149u
#define STATS_MAGIC 0x53505149u
#define CMD_PING    1u
#define CMD_READ    4u
#define CMD_WRITE   8u
#define CMD_TUNE    9u
#define CMD_STREAM  15u
#define FMT_IQ8X4   4u
#define FMT_IQ88    12u
#define F_IQ88      0x00200001u /* one antenna at 30.72 MS/s, 8 bits */
#define EP_IN       0x8a
#define EP_OUT      0x0b
#define MAX_URBS    256u
#define MAX_JOBS    4u
#define FRAME_CAP   32768u

typedef struct { uint32_t magic, cmd, a[4]; } req_t;
typedef struct { uint32_t magic, cmd, status, len; } rsp_t;
struct frame_hdr { uint32_t magic; uint16_t seq; uint8_t fmt, shift; uint16_t n, peak; uint32_t lost; };

enum { PART_ANSWER = 0, PART_FRAMES, PART_STATS };

typedef struct {
    req_t q;
    int faulty;
} job_t;

static int g_fd = -1;
static FILE *g_iq;
static struct usbdevfs_urb *g_in[MAX_URBS], *g_done[MAX_URBS + 1u];
static unsigned g_in_n, g_done_n;
static job_t g_jobs[MAX_JOBS];
static unsigned g_jobs_n, g_part;
static uint32_t g_frame, g_streams;
static uint64_t g_frames_sent;
static long g_stream_frames;        /* sent of the present stream */
static int g_second_runs;           /* the second core runs our program */
static uint16_t g_seq;

static long env_num(const char *name, long fallback)
{
    const char *v = getenv(name);
    return v && *v ? strtol(v, NULL, 0) : fallback;
}

static int fault(const job_t *j, const char *name)
{
    const char *v = getenv("OIPC_FAKE_RADIO_FAULT");
    return j->faulty && v && strcmp(v, name) == 0 && g_stream_frames >= env_num("OIPC_FAKE_RADIO_FAULT_FROM", 0);
}

static void note(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1u, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(line) - 1u) abort();
    line[n++] = '\n';
    const int fd = open(getenv("OIPC_FAKE_RADIO_LOG"), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0 || write(fd, line, (size_t)n) != n) abort();
    close(fd);
}

static void note_bytes(const char *what, const void *data, size_t len)
{
    char hex[513];
    if (len * 2u >= sizeof(hex)) abort();
    for (size_t i = 0; i < len; i++) snprintf(hex + 2u * i, 3, "%02x", ((const uint8_t *)data)[i]);
    note("%s %s", what, hex);
}

/* ---- the guardian ---- */

static pid_t g_receiver, g_guardian;

pid_t __real_fork(void);
pid_t __wrap_fork(void)
{
    g_receiver = getpid();
    const pid_t pid = __real_fork();
    if (pid > 0) g_guardian = pid;
    return pid;
}

static void kill_guardian(const char *when)
{
    const char *v = getenv("OIPC_FAKE_RADIO_GUARDIAN");
    siginfo_t si;
    if (!v || strcmp(v, when) != 0 || !g_guardian) return;
    if (kill(g_guardian, SIGKILL) != 0 || waitid(P_PID, (id_t)g_guardian, &si, WEXITED | WNOWAIT) != 0) abort();
    g_guardian = 0;
    note("guardian killed");
}

/* ---- one stream ---- */

static unsigned sample_bytes(uint32_t fmt) { return fmt == FMT_IQ8X4 ? 8u : 2u; }
static uint32_t asked_fmt(const req_t *q) { return (q->a[3] & F_IQ88) == F_IQ88 ? FMT_IQ88 : FMT_IQ8X4; }
/* The Analog mod's program has 72 bytes of counts since its version 0.7.0 and had 56 before; the 20 MHz stream's has more. */
static unsigned stats_bytes(uint32_t fmt)
{
    return fmt == FMT_IQ88 ? 96u : getenv("OIPC_FAKE_RADIO_OLD_ANALOG") ? 56u : 72u;
}

static int combined(const req_t *q) { return asked_fmt(q) == FMT_IQ88 && (q->a[3] & OIPC_HOOK_F_FOUR); }

static int four_fault(const char *name)
{
    const char *v = getenv("OIPC_FAKE_RADIO_FOUR");
    return v && strcmp(v, name) == 0;
}

/* This mod's program has one kind of stream, from one antenna or from all four with the second core's help, and answers any
 * other request with zeros. */
static int refused(const job_t *j)
{
    const uint32_t may = OIPC_HOOK_F_CACHED | OIPC_HOOK_F_HOLD | OIPC_HOOK_F_NCO_500K | OIPC_HOOK_F_WIDE_RF |
                         OIPC_HOOK_F_KEEP | OIPC_HOOK_F_CONTINUE;
    const uint32_t ant = j->q.a[1];
    if (fault(j, "refused")) return 1;
    if ((uint32_t)env_num("OIPC_FAKE_RADIO_PING", 0) != OIPC_HOOK_PROTO) return 0;
    if (combined(&j->q)) {
        return !g_second_runs || four_fault("refused") || !(j->q.a[3] & OIPC_HOOK_F_CACHED) || ant != OIPC_HOOK_ANT_ALL ||
               (j->q.a[3] & ~(may | OIPC_HOOK_F_FOUR)) != OIPC_HOOK_F_STREAM || j->q.a[2] != OIPC_HOOK_FRAME_SAMPLES;
    }
    return (j->q.a[3] & ~may) != OIPC_HOOK_F_STREAM || ant == 0u || ant > 0x0fu || (ant & (ant - 1u)) != 0u ||
           j->q.a[2] != OIPC_HOOK_FRAME_SAMPLES;
}

static unsigned make_answer(const job_t *j, uint8_t *out)
{
    uint32_t fmt = asked_fmt(&j->q);
    const uint32_t fbytes = j->q.a[2] * sample_bytes(fmt) + (uint32_t)sizeof(struct frame_hdr);
    if (fault(j, "format")) fmt = 6u;
    /* Our program says when it carried on with the stream before; the Analog mod's does not. */
    const uint32_t resumed = fmt == FMT_IQ88 && (j->q.a[3] & 2u) ? 1u << 24 : 0u;
    rsp_t r = { HOOK_MAGIC, CMD_STREAM, j->q.a[2] | fmt << 16 | resumed, j->q.a[0] * fbytes + stats_bytes(asked_fmt(&j->q)) };
    if (combined(&j->q) && !four_fault("unflagged")) r.status |= OIPC_HOOK_STATUS_FOUR;
    if (refused(j)) r.status = r.len = 0;
    if (fault(j, "length")) r.len -= 64u;
    memcpy(out, &r, sizeof(r));
    return (unsigned)sizeof(r);
}

static int8_t saturate(int v) { return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }

static unsigned next_shift(void)
{
    static const char *at;
    const char *all = getenv("OIPC_FAKE_RADIO_SHIFTS");
    if (!all || !*all) return 4u;
    if (!at || !*at) at = all;
    char *end;
    const unsigned s = (unsigned)strtoul(at, &end, 10);
    at = end;
    return s;
}

static unsigned make_frame(const job_t *j, uint8_t *out)
{
    const uint32_t fmt = asked_fmt(&j->q), n = j->q.a[2];
    const size_t bytes = (size_t)n * sample_bytes(fmt);
    if (bytes + sizeof(struct frame_hdr) > FRAME_CAP) abort();
    int8_t *iq = (int8_t *)out + sizeof(struct frame_hdr);
    size_t got = g_iq ? fread(iq, 1, bytes, g_iq) : 0u;
    /* Noise: anything that repeats would be a preamble to the decoder. */
    static uint32_t noise = 1u;
    for (size_t i = got; i < bytes; i++) {
        noise = noise * 1664525u + 1013904223u;
        iq[i] = (int8_t)((int)((noise >> 16) % 5u) - 2);
    }
    if (got == 0u) {
        const int8_t peak = (int8_t)env_num("OIPC_FAKE_RADIO_PEAK", 80);
        for (unsigned a = 0; a < sample_bytes(fmt); a += 2u) iq[10u * sample_bytes(fmt) + a] = peak;
    }
    struct frame_hdr h = { FRAME_MAGIC, g_seq++, (uint8_t)fmt, 0, (uint16_t)n, 0, 0 };
    if (fmt == FMT_IQ88) {
        int top = 0;
        h.shift = (uint8_t)next_shift();
        for (size_t i = 0; i < bytes; i++) {
            if (abs(iq[i]) > top) top = abs(iq[i]);
            iq[i] = h.shift < 4u ? saturate(iq[i] * (1 << (4u - h.shift))) : (int8_t)(iq[i] >> (h.shift - 4u));
        }
        h.peak = (uint16_t)env_num("OIPC_FAKE_RADIO_LEVEL", top > 127 ? 2047 : top * 16L);
    }
    if (fault(j, "magic")) h.magic ^= 1u;
    if (fault(j, "count")) h.n++;
    memcpy(out, &h, sizeof(h));
    if (fault(j, "short")) return (unsigned)(bytes + sizeof(h) - 512u);
    return (unsigned)(bytes + sizeof(h));
}

static unsigned make_stats(const job_t *j, uint8_t *out)
{
    uint32_t st[24] = { STATS_MAGIC, j->q.a[0], j->q.a[0] * j->q.a[2] };
    if (fault(j, "lost")) st[3] = 1000u;
    memcpy(out, st, stats_bytes(asked_fmt(&j->q)));
    return stats_bytes(asked_fmt(&j->q));
}

/* How many ms the answer that is next still takes. */
static long late_ms(void)
{
    if (g_jobs_n == 0u || g_jobs[0].q.cmd != CMD_STREAM || g_part != PART_ANSWER) return 0;
    static unsigned streams, deaf;
    static struct timespec from[2];
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    const int more = (g_jobs[0].q.a[3] & OIPC_HOOK_F_CONTINUE) != 0u;
    if (more ? !deaf : streams != g_streams) from[more] = t;
    if (more) deaf = 1u;
    else streams = g_streams;
    const long all = env_num(more ? "OIPC_FAKE_RADIO_DEAF" : "OIPC_FAKE_RADIO_LATE", 0);
    const long left = all - ((t.tv_sec - from[more].tv_sec) * 1000 + (t.tv_nsec - from[more].tv_nsec) / 1000000);
    return left > 0 ? left : 0;
}

/* The next transfer the radio sends, 0 when it has nothing to say. */
static unsigned next_transfer(uint8_t *out)
{
    if (g_jobs_n == 0u || late_ms() > 0) return 0;
    job_t *j = &g_jobs[0];
    unsigned len;
    int ended = 0;
    if (j->q.cmd == CMD_WRITE) {
        rsp_t r = { HOOK_MAGIC, CMD_WRITE, j->q.a[0], 0 };
        memcpy(out, &r, sizeof(r));
        len = (unsigned)sizeof(r);
        ended = 1;
    } else if (g_part == PART_ANSWER) {
        if (!(j->q.a[3] & OIPC_HOOK_F_CONTINUE)) g_stream_frames = 0;
        len = make_answer(j, out);
        g_part = PART_FRAMES;
        g_frame = 0;
        ended = refused(j);
    } else if (g_part == PART_FRAMES) {
        if (fault(j, "stall") && g_frame == 3u) return 0;
        if (combined(&j->q) && (j->q.a[3] & OIPC_HOOK_F_CONTINUE) && four_fault("silent")) g_second_runs = 0;
        if (combined(&j->q) && !g_second_runs) return 0;
        const long us = env_num("OIPC_FAKE_RADIO_US", 200);
        struct timespec t = { us / 1000000, (us % 1000000) * 1000 };
        nanosleep(&t, NULL);
        len = make_frame(j, out);
        g_frames_sent++;
        g_stream_frames++;
        if (++g_frame == j->q.a[0]) g_part = PART_STATS;
    } else {
        len = make_stats(j, out);
        ended = 1;
    }
    if (ended) {
        memmove(&g_jobs[0], &g_jobs[1], (--g_jobs_n) * sizeof(g_jobs[0]));
        g_part = PART_ANSWER;
    }
    return len;
}

/* ---- the calls ---- */

static int submit(struct usbdevfs_urb *u)
{
    if (u->endpoint == EP_IN) {
        if (g_in_n == MAX_URBS) abort();
        g_in[g_in_n++] = u;
        return 0;
    }
    if (u->endpoint != EP_OUT || (size_t)u->buffer_length < sizeof(req_t) || g_jobs_n == MAX_JOBS) abort();
    note_bytes("out", u->buffer, (size_t)u->buffer_length);
    if (g_frames_sent > 0u) kill_guardian("stream");
    job_t j;
    memcpy(&j.q, u->buffer, sizeof(j.q));
    if (j.q.magic != HOOK_MAGIC || (j.q.cmd != CMD_WRITE && j.q.cmd != CMD_STREAM)) abort();
    /* A stream that does not continue the one before is a new one. */
    if (j.q.cmd == CMD_STREAM && !(j.q.a[3] & 2u)) g_streams++;
    j.faulty = (long)g_streams <= env_num("OIPC_FAKE_RADIO_FAULTY", 1000000);
    g_jobs[g_jobs_n++] = j;
    u->status = 0;
    u->actual_length = u->buffer_length;
    g_done[g_done_n++] = u;
    return 0;
}

static int reap(struct usbdevfs_urb **out)
{
    if (g_done_n == 0u && g_in_n > 0u) {
        const unsigned len = next_transfer(g_in[0]->buffer);
        if (len > 0u) {
            if (len > (unsigned)g_in[0]->buffer_length) abort();
            g_in[0]->status = 0;
            g_in[0]->actual_length = (int)len;
            g_done[g_done_n++] = g_in[0];
            memmove(&g_in[0], &g_in[1], (--g_in_n) * sizeof(g_in[0]));
        }
    }
    if (g_done_n == 0u) {
        errno = EAGAIN;
        return -1;
    }
    *out = g_done[0];
    memmove(&g_done[0], &g_done[1], (--g_done_n) * sizeof(g_done[0]));
    return 0;
}

static int discard(struct usbdevfs_urb *u)
{
    for (unsigned i = 0; i < g_in_n; i++) {
        if (g_in[i] != u) continue;
        memmove(&g_in[i], &g_in[i + 1u], (--g_in_n - i) * sizeof(g_in[0]));
        u->status = -ENOENT;
        u->actual_length = 0;
        g_done[g_done_n++] = u;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

/* The words of the radio's memory that parking and tuning look at. */
static struct { uint32_t addr, v; } g_mem[] = {
    { 0x71286ab0u, 0x00040a00u }, { 0x71248f7cu, 0x00000a00u },
    { 0x71277468u, 0x0aec1900u }, { 0x7127746cu, 0x06121e2du }, { 0x712775a4u, 0x0aec1900u }, { 0x712775a8u, 0x06121e2du },
    { 0x712776e0u, 0x0aec1900u }, { 0x712776e4u, 0x06121e2du }, { 0x7127781cu, 0x0aec1900u }, { 0x71277820u, 0x06121e28u },
    { 0x71277958u, 0x0aec1900u }, { 0x7127795cu, 0x06121e2du },
    { 0x7120ebd4u, 0x01000100u }, { 0x7120ebf0u, 0x01000100u }, { 0x7120ec0cu, 0x01000100u }, { 0x7120ec28u, 0x01000100u },
    { 0x7120ec44u, 0x01000100u }, { 0x7120ec60u, 0x01000100u }, { 0x7120ec7cu, 0x01000100u }, { 0x7120ec98u, 0x01000100u },
};

/* The program, where the loader puts it. */
#define PROGRAM_AT 0x51000u
static uint8_t g_program[0x6000];
static size_t g_program_len;

static uint32_t *word(uint32_t addr)
{
    for (size_t i = 0; i < sizeof(g_mem) / sizeof(g_mem[0]); i++) {
        if (g_mem[i].addr == addr) return &g_mem[i].v;
    }
    return NULL;
}

/* Synchronous transfers: PING, the memory, TUNE, and the reads that throw away what a failed stream left. As on the
 * goggles, an answer's data is a transfer of its own. */
static int bulk(const struct usbdevfs_bulktransfer *b)
{
    static rsp_t r;
    static uint8_t data[1024];
    static int answers;
    if (b->ep == EP_OUT) {
        req_t q;
        if (b->len < sizeof(q)) abort();
        memcpy(&q, b->data, sizeof(q));
        if (q.magic != HOOK_MAGIC || b->len != sizeof(q) + (q.cmd == CMD_WRITE ? q.a[0] * 8u : 0u)) abort();
        if (q.cmd != CMD_READ) note_bytes("bulk", b->data, b->len);
        r = (rsp_t){ HOOK_MAGIC, q.cmd, 0, 0 };
        if (q.cmd == CMD_PING) {
            r.status = (uint32_t)env_num("OIPC_FAKE_RADIO_PING", 0x4f440001);
            r.len = 32u;
            for (uint32_t i = 0; i < 8u; i++) memcpy(data + 4u * i, &(uint32_t){ 0x11111111u * i }, 4);
        } else if (q.cmd == CMD_READ) {
            const uint32_t *w = word(q.a[0]);
            const uint32_t at = q.a[0] - PROGRAM_AT;
            if (w && q.a[1] == 4u) memcpy(data, w, 4);
            else if (at < g_program_len && q.a[1] <= g_program_len - at && q.a[1] <= sizeof(data)) {
                memcpy(data, g_program + at, q.a[1]);
            } else {
                abort();
            }
            r.len = q.a[1];
        } else if (q.cmd == CMD_WRITE) {
            for (uint32_t i = 0; i < q.a[0]; i++) {
                uint32_t kv[2];
                memcpy(kv, (const uint8_t *)b->data + sizeof(q) + i * sizeof(kv), sizeof(kv));
                uint32_t *w = word(kv[0]);
                if (w) *w = kv[1];
                /* The search takes a new list: it listens on that list's channel. */
                if (kv[0] == g_mem[0].addr) g_mem[1].v = kv[1] & 0xffffu;
            }
            r.status = q.a[0];
        } else if (q.cmd != CMD_TUNE) {
            abort();
        }
        answers = r.len ? 2 : 1;
        return (int)b->len;
    }
    if (answers > 0) {
        const int head = answers == 1 ? r.len == 0u : 1;
        const size_t len = head ? sizeof(r) : r.len;
        if (b->len < len) abort();
        memcpy(b->data, head ? (const void *)&r : (const void *)data, len);
        answers--;
        return (int)len;
    }
    g_jobs_n = 0;
    g_part = PART_ANSWER;
    errno = ETIMEDOUT;
    return -1;
}

int __real_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (fd != g_fd || g_fd < 0) return __real_ioctl(fd, req, arg);
    switch (req) {
    case USBDEVFS_SUBMITURB:     return submit((struct usbdevfs_urb *)arg);
    case USBDEVFS_REAPURBNDELAY: return reap((struct usbdevfs_urb **)arg);
    case USBDEVFS_DISCARDURB:    return discard((struct usbdevfs_urb *)arg);
    case USBDEVFS_BULK:          return bulk((const struct usbdevfs_bulktransfer *)arg);
    default:                     abort();
    }
}

int __real_poll(struct pollfd *p, nfds_t n, int ms);
int __wrap_poll(struct pollfd *p, nfds_t n, int ms)
{
    if (n != 1u || p->fd != g_fd || g_fd < 0) return __real_poll(p, n, ms);
    /* reap() just said that there is nothing. */
    const long late = late_ms();
    const int comes = late > 0 && late <= ms;
    if (comes) ms = (int)late;
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
    p->revents = comes ? POLLOUT : 0;
    return comes;
}

int __wrap_iqcap_radio_open_hooked(int *ep_in, int *ep_out, const volatile sig_atomic_t *stop)
{
    (void)stop;
    const char *iq = getenv("OIPC_FAKE_RADIO_IQ");
    if (iq && *iq && !(g_iq = fopen(iq, "rb"))) abort();
    note("open");
    *ep_in = EP_IN;
    *ep_out = EP_OUT;
    g_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    return g_fd;
}

/* ---- the second core's memory, as the boot loader reaches it ---- */

static uint8_t g_second[0x2000];    /* the room for its program and some more */
static uint32_t g_ready;            /* the first word of the page both cores share: the only one that may be written */
static uint32_t g_idle;

static int second_fault(const char *name)
{
    const char *v = getenv("OIPC_FAKE_RADIO_SECOND");
    return v && strcmp(v, name) == 0;
}

static uint8_t *second_at(uint32_t addr, size_t n)
{
    if (addr >= IQCAP_CP_HOOK_LOAD && addr - IQCAP_CP_HOOK_LOAD + n <= sizeof(g_second)) return g_second + (addr - IQCAP_CP_HOOK_LOAD);
    if (addr == IQCAP_CP_CTRL && n == 4u) return (uint8_t *)&g_ready;
    if (addr == IQCAP_CP_IDLE_PATCH_GLOB && n == 4u) return (uint8_t *)&g_idle;
    abort();
}

static int second_read(uint32_t addr, uint32_t *out, void *ctx)
{
    static unsigned reads;
    (void)ctx;
    memcpy(out, second_at(addr, 4), 4);
    if (!second_fault("hiccups") || reads++ % 2u) return 0;
    if (reads % 4u == 1u) return -1;
    *out ^= 0x100u;
    return 0;
}

static int second_set(uint32_t addr, uint32_t v, void *ctx)
{
    (void)ctx;
    uint8_t *at = second_at(addr, 4);
    const int page = addr == IQCAP_CP_CTRL;
    if (!page && second_fault("killed")) {
        note("killed with the idle word 0x%08x", g_idle);
        raise(SIGKILL);
    }
    note("second set 0x%08x 0x%08x", addr, v);
    if (page && second_fault("no page")) return -1;
    if (page && second_fault("page kept")) return 0;
    if (second_fault("idle kept") && v == IQCAP_CP_IDLE_OURS) return 0;
    if (!page && second_fault("idle lost")) v = 0xffffffffu;
    memcpy(at, &v, 4);
    return 0;
}

static int second_put(uint32_t at, const uint8_t *b, size_t n, void *ctx)
{
    (void)ctx;
    note("second put 0x%08x %zu", at, n);
    if (second_fault("no transfer")) return -1;
    memcpy(second_at(at, n), b, n);
    const long flip = env_num("OIPC_FAKE_RADIO_SECOND_FLIP", -1);
    if (flip >= 0) g_second[flip] ^= 0x10u;
    return 0;
}

/* The words that the loader's check of the firmware looks at: DJI's, and the second core's idle loop as it is. */
static int firmware_word(uint32_t addr, uint32_t *out, void *ctx)
{
    (void)ctx;
    for (size_t i = 0; i < IQCAP_GUARD_COUNT; i++) {
        if (g_iqcap_fw_guards[i].addr == addr) *out = g_iqcap_fw_guards[i].expected;
    }
    if (addr == IQCAP_CP_IDLE_PATCH_GLOB) *out = g_idle;
    return 0;
}

int __wrap_iqcap_radio_load_unmodified(const char *hook_path, iqcap_second_t *second, iqcap_may_cb may, void *ctx,
                                       const volatile sig_atomic_t *stop, char *errbuf, size_t errlen)
{
    if (may(ctx, 1, errbuf, errlen) != 0) return IQCAP_UNTOUCHED;
    note("load %s", hook_path);
    if (getenv("OIPC_FAKE_RADIO_ARMED")) {
        char flying[512];
        snprintf(flying, sizeof(flying), "%s/flying", getenv("FALCON_ANALOG_DIR"));
        close(open(flying, O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
    }
    if (may(ctx, 1, errbuf, errlen) != 0) return IQCAP_UNTOUCHED;
    for (int stage = 0; stage < 3; stage++) {
        if (may(ctx, 0, errbuf, errlen) != 0) return -1;
        if (stage == 0) kill_guardian("load");
    }
    FILE *f = fopen(hook_path, "rb");
    if (!f) abort();
    g_program_len = fread(g_program, 1, sizeof(g_program), f);
    fclose(f);
    const long flip = env_num("OIPC_FAKE_RADIO_FLIP", -1);
    if (flip >= 0) g_program[flip] ^= 0x10u;

    /* A reset does not clear memory: a program from an earlier start, and a page that says it runs. */
    memset(g_second, 0xa5, sizeof(g_second));
    memcpy(&g_ready, "CRDY", 4);
    g_second_runs = 0;
    g_idle = (uint32_t)env_num("OIPC_FAKE_RADIO_IDLE", (long)IQCAP_CP_IDLE_ORIG_WORD);
    if (iqcap_verify_fw_words(firmware_word, NULL, errbuf, errlen) != 0) return -1;
    if (!second) return 0;
    g_idle = (uint32_t)env_num("OIPC_FAKE_RADIO_IDLE_THEN", (long)g_idle);

    static uint8_t image[0x10004];
    size_t n = 0;
    if ((f = fopen(second->path, "rb"))) {
        n = fread(image, 1, 0x10000u, f);
        fclose(f);
    }
    const iqcap_second_io_t io = { second_read, second_set, second_put, stop, NULL };
    const int r = iqcap_load_second(&io, f ? image : NULL, n, second);
    if (g_idle == IQCAP_CP_IDLE_OURS) {
        const int clean = n <= sizeof(g_second) && memcmp(g_second, image, n) == 0 && g_ready == 0u;
        note(clean ? "second core runs" : "second core runs GARBAGE");
        g_second_runs = clean;
    }
    return r;
}

int __wrap_iqcap_gfsk_quiet(void) { return 0; }
int __wrap_iqcap_radio_put_back(void *ctx, int attempt)
{
    (void)ctx;
    note("put back %d%s", attempt, getpid() == g_receiver ? " by the receiver" : "");
    return 0;
}
void __wrap_iqcap_radio_resume(void *ctx) { (void)ctx; note("service on"); }
int __wrap_iqcap_radio_is_back(void *ctx) { (void)ctx; return 1; }

int __wrap_oipc_soc_read(const char *dir, int milli[OIPC_SOC_SENSORS])
{
    (void)dir;
    milli[0] = (int)env_num("OIPC_FAKE_RADIO_SOC", 45000);
    return 1;
}

oipc_heat __wrap_oipc_heat_step(oipc_heat_watch *w, int64_t now_ms)
{
    (void)now_ms;
    w->c = (int)env_num("OIPC_FAKE_RADIO_SOC_THEN", 45000) / 1000;
    return w->c >= w->hot_c ? OIPC_HEAT_HOT : OIPC_HEAT_OK;
}

/* ---- the decoder's hand-over ---- */

static ofdm_mpdu_cb g_hand_over; /* the same for all threads that decode */

/* Frames of wfb-ng for channel id 0. The payload starts with the packet's sequence number and the place in the burst. */
static void several(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    static const uint8_t head[22] = { 8, 1, 0, 0, 255, 255, 255, 255, 255, 255, 0x57, 0x42, 0, 0, 0, 0, 0x57, 0x42 };
    if (len < 24u) abort();
    const uint16_t seq = (uint16_t)((psdu[22] | psdu[23] << 8) >> 4);
    if (seq % env_num("OIPC_FAKE_RADIO_EVERY", 1) != 0) return;
    const char *at = getenv("OIPC_FAKE_RADIO_FRAMES");
    for (uint16_t k = 0; *at; k++) {
        static const size_t cap = 8192u;
        char *end;
        const size_t n = strtoul(at, &end, 10);
        if (end == at || n < 32u || n > cap) abort();
        at = end;
        uint8_t *one = calloc(1, n); /* of its exact size, so that the sanitizers see a read past its end */
        if (!one) abort();
        memcpy(one, head, sizeof(head));
        memcpy(one + 22, psdu + 22, 2);
        memcpy(one + 24, &seq, 2);
        memcpy(one + 26, &k, 2);
        g_hand_over(one, n, meta, user);
        free(one);
    }
}

ofdm_rx_t *__real_ofdm_rx_create(const ofdm_cfg_t *cfg);
ofdm_rx_t *__wrap_ofdm_rx_create(const ofdm_cfg_t *cfg)
{
    const char *frames = getenv("OIPC_FAKE_RADIO_FRAMES");
    if (!frames || !cfg->on_mpdu) return __real_ofdm_rx_create(cfg);
    __atomic_store_n(&g_hand_over, cfg->on_mpdu, __ATOMIC_RELEASE);
    ofdm_cfg_t c = *cfg;
    c.on_mpdu = several;
    return __real_ofdm_rx_create(&c);
}
