/*
 * fake_radio.c -- the Sparrow2 radio behind the USB calls of the goggles build of oipc_onboard.
 *
 * Linked with GNU ld --wrap into a host build of that program (-D__ANDROID__). The stream client, the guardian, the
 * locks and the preflight checks are the real ones; loading, tuning, putting back and the temperature are not. Every
 * step is written to OIPC_FAKE_RADIO_LOG, one per line, with the bytes of each request.
 *
 *   OIPC_FAKE_RADIO_IQ     samples in the stream's own layout (8 bytes a sample for four antennas, 2 for one); a quiet
 *                          signal without it and after its end
 *   OIPC_FAKE_RADIO_FAULT  what goes wrong, see the calls of fault()
 *   OIPC_FAKE_RADIO_FAULTY how many streams have the fault (default: all)
 *   OIPC_FAKE_RADIO_US     microseconds a frame takes (default 200)
 *   OIPC_FAKE_RADIO_PEAK   peak of the quiet signal (default 80: the gain control leaves it alone)
 *   OIPC_FAKE_RADIO_PING   what PING answers
 *   OIPC_FAKE_RADIO_SHIFTS one-antenna streams: the frames' packing shifts in turn, e.g. "8 6" (default 8). The samples
 *                          are those of the file at 8; a smaller shift sends more of the low bits and saturates earlier
 *   OIPC_FAKE_RADIO_LEVEL  one-antenna streams: the peak that a frame's header names (default: the samples' own)
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "iq_cap_safety.h"
#include "radio_guard.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define HOOK_MAGIC  0x494a444fu
#define FRAME_MAGIC 0x31505149u
#define STATS_MAGIC 0x53505149u
#define CMD_PING    1u
#define CMD_WRITE   8u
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
static uint16_t g_seq;

static long env_num(const char *name, long fallback)
{
    const char *v = getenv(name);
    return v && *v ? strtol(v, NULL, 0) : fallback;
}

static int fault(const job_t *j, const char *name)
{
    const char *v = getenv("OIPC_FAKE_RADIO_FAULT");
    return j->faulty && v && strcmp(v, name) == 0;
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

/* ---- one stream ---- */

static unsigned sample_bytes(uint32_t fmt) { return fmt == FMT_IQ8X4 ? 8u : 2u; }
static uint32_t asked_fmt(const req_t *q) { return (q->a[3] & F_IQ88) == F_IQ88 ? FMT_IQ88 : FMT_IQ8X4; }
/* The program of the 20 MHz stream counts more than the Analog mod's. */
static unsigned stats_bytes(uint32_t fmt) { return fmt == FMT_IQ88 ? 96u : 56u; }

static unsigned make_answer(const job_t *j, uint8_t *out)
{
    uint32_t fmt = asked_fmt(&j->q);
    const uint32_t fbytes = j->q.a[2] * sample_bytes(fmt) + (uint32_t)sizeof(struct frame_hdr);
    if (fault(j, "format")) fmt = 6u;
    rsp_t r = { HOOK_MAGIC, CMD_STREAM, j->q.a[2] | fmt << 16, j->q.a[0] * fbytes + stats_bytes(asked_fmt(&j->q)) };
    if (fault(j, "refused")) r.status = r.len = 0;
    if (fault(j, "length")) r.len -= 64u;
    memcpy(out, &r, sizeof(r));
    return (unsigned)sizeof(r);
}

static int8_t saturate(int v) { return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }

static unsigned next_shift(void)
{
    static const char *at;
    const char *all = getenv("OIPC_FAKE_RADIO_SHIFTS");
    if (!all || !*all) return 8u;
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
    for (size_t i = got; i < bytes; i++) iq[i] = (int8_t)((int)(i * 7u % 5u) - 2);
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
            if (h.shift < 8u) iq[i] = saturate(iq[i] * (1 << (8u - h.shift)));
        }
        h.peak = (uint16_t)env_num("OIPC_FAKE_RADIO_LEVEL", top * 256L > 32767 ? 32767 : top * 256L);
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

/* The next transfer the radio sends, 0 when it has nothing to say. */
static unsigned next_transfer(uint8_t *out)
{
    if (g_jobs_n == 0u) return 0;
    job_t *j = &g_jobs[0];
    unsigned len;
    int ended = 0;
    if (j->q.cmd == CMD_WRITE) {
        rsp_t r = { HOOK_MAGIC, CMD_WRITE, j->q.a[0], 0 };
        memcpy(out, &r, sizeof(r));
        len = (unsigned)sizeof(r);
        ended = 1;
    } else if (g_part == PART_ANSWER) {
        len = make_answer(j, out);
        g_part = PART_FRAMES;
        g_frame = 0;
    } else if (g_part == PART_FRAMES) {
        if (fault(j, "stall") && g_frame == 3u) return 0;
        const long us = env_num("OIPC_FAKE_RADIO_US", 200);
        struct timespec t = { us / 1000000, (us % 1000000) * 1000 };
        nanosleep(&t, NULL);
        len = make_frame(j, out);
        g_frames_sent++;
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

/* Synchronous transfers: PING, and the reads that throw away what a failed stream left. */
static int bulk(const struct usbdevfs_bulktransfer *b)
{
    static int pinged;
    if (b->ep == EP_OUT) {
        note_bytes("bulk", b->data, b->len);
        req_t q;
        if (b->len != sizeof(q)) abort();
        memcpy(&q, b->data, sizeof(q));
        if (q.magic != HOOK_MAGIC || q.cmd != CMD_PING) abort();
        pinged = 1;
        return (int)b->len;
    }
    if (pinged) {
        const rsp_t r = { HOOK_MAGIC, CMD_PING, (uint32_t)env_num("OIPC_FAKE_RADIO_PING", 0x4f440001), 0 };
        if (b->len < sizeof(r)) abort();
        memcpy(b->data, &r, sizeof(r));
        pinged = 0;
        return (int)sizeof(r);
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
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
    p->revents = 0;
    return 0;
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

int __wrap_iqcap_radio_park_and_tune(int fd, int ep_in, int ep_out, uint32_t freq_mhz, int gain_db,
                                     const volatile sig_atomic_t *stop, char *errbuf, size_t errlen)
{
    (void)stop;
    (void)errbuf;
    (void)errlen;
    if (fd != g_fd || ep_in != EP_IN || ep_out != EP_OUT) abort();
    note("tune %u MHz %d dB", freq_mhz, gain_db);
    return 0;
}

int __wrap_iqcap_radio_load_unmodified(const char *hook_path, const volatile sig_atomic_t *stop, char *errbuf,
                                       size_t errlen)
{
    (void)stop;
    (void)errbuf;
    (void)errlen;
    note("load %s", hook_path);
    return 0;
}

int __wrap_iqcap_gfsk_quiet(void) { return 0; }
int __wrap_iqcap_radio_put_back(void *ctx, int attempt) { (void)ctx; note("put back %d", attempt); return 0; }
int __wrap_iqcap_radio_is_back(void *ctx) { (void)ctx; return 1; }

int __wrap_oipc_soc_read(const char *dir, int milli[OIPC_SOC_SENSORS])
{
    (void)dir;
    milli[0] = 45000;
    return 1;
}

oipc_heat __wrap_oipc_heat_step(oipc_heat_watch *w, int64_t now_ms)
{
    (void)now_ms;
    w->c = 45;
    return OIPC_HEAT_OK;
}
