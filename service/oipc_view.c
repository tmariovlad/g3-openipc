/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Loopback UDP RTP player: oipc_rx -> oipc_video -> video_out.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "oipc_view.h"
#include "oipc_stream.h"
#include "oipc_video.h"
#include "panel_out.h"
#include "video_out.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

/* oipc_rx already puts the packets in order; a longer wait only adds delay after a loss. */
#define OIPC_VIEW_REORDER 1u
/* What comes in while the decoder opens or has no free buffer: over a second at 8 Mbit/s. */
#define OIPC_VIEW_SOCKET_BUF (1 << 20)
#define OIPC_VIEW_POLL_MS 250
#define OIPC_VIEW_RX_BUF   4096u
#define OIPC_VIEW_CODEC_AUTO (-1)
#define OIPC_VIEW_CODEC_BAD  (-2)
#define OIPC_VIEW_TELL_US 10000000u
/* Data packets of a repair block (wfb_tx -k): how far behind a packet of a strip can come, as oipc_rx does not hold those back. It tells
 * the number in front of the first strip, so this is for the quarter of a second that a viewer started later may have to do without: the
 * largest that is known from an air unit. Too large only means that the strip after a real loss comes later. */
#define OIPC_VIEW_FEC_K 12u
#define OIPC_VIEW_UNREAD_MOST 16384u /* the socket holds fewer, but somebody may still be sending */

static volatile sig_atomic_t g_stop;
#ifdef OIPC_VIEW_TEST
static volatile sig_atomic_t g_test_poll_error;
static volatile sig_atomic_t g_test_recv_error;
#endif

void oipc_view_stop(void)
{
    g_stop = 1;
}

#ifdef OIPC_VIEW_TEST
void oipc_view_test_force_poll_error(void)
{
    g_test_poll_error = 1;
}

void oipc_view_test_force_recv_error(void)
{
    g_test_recv_error = 1;
}
#endif

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static uint64_t mono_us(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int hide_gui_cfg(void)
{
    const char *v = getenv("OIPC_VIEW_HIDE_GUI");

    if (v != NULL && strcmp(v, "0") == 0) {
        return 0;
    }
    return 1;
}

static int env_on(const char *name)
{
    const char *v = getenv(name);

    return v != NULL && strcmp(v, "1") == 0;
}

/* OIPC_VIEW_FEC_K, which then also holds against what oipc_rx tells. 0: not set */
static int fec_k_cfg(unsigned *k)
{
    const char *v = getenv("OIPC_VIEW_FEC_K");

    if (v == NULL || *v < '0' || *v > '9') {
        return 0;
    }
    *k = (unsigned)atoi(v);
    return 1;
}

/* What oipc_rx tells: "OIPCFEC" and how many data packets a repair block has. -1: it is none of these; 0: with a number that cannot be */
static int told_fec_k(const uint8_t *buf, size_t n)
{
    if (n != 8u || memcmp(buf, "OIPCFEC", 7) != 0) {
        return -1;
    }
    return buf[7] <= OIPC_RTP_STRIP_FEC_K ? buf[7] : 0;
}

static struct oipc_video *open_pipe(int codec, unsigned fec_k)
{
    const char *hold = getenv("OIPC_VIEW_HOLD");
    const char *rate = getenv("OIPC_VIEW_RATE");
    struct oipc_video *pipe = oipc_video_create((enum oipc_rtp_codec)codec, 0, 0, hide_gui_cfg(), OIPC_VIEW_REORDER);

    oipc_video_hold(pipe, hold != NULL && strcmp(hold, "1") == 0);
    oipc_video_fec_k(pipe, fec_k);
    if (rate != NULL && *rate >= '0' && *rate <= '9') {
        oipc_video_rate(pipe, atoi(rate));
    }
    return pipe;
}

static int silence_ms_cfg(void)
{
    const char *v = getenv("OIPC_VIEW_SILENCE_MS");
    char *end = NULL;
    long x;

    if (v == NULL || *v == '\0') {
        return OIPC_VIEW_SILENCE_MS_DEFAULT;
    }
    x = strtol(v, &end, 10);
    if (end == v || *end != '\0' || x < 100 || x > 60000) {
        return OIPC_VIEW_SILENCE_MS_DEFAULT;
    }
    return (int)x;
}

static int open_listen_socket(int port)
{
    int fd;
    struct sockaddr_in addr;
    int buf = OIPC_VIEW_SOCKET_BUF;

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd < 0) {
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int parse_codec(const char *s)
{
    if (strcmp(s, "auto") == 0) {
        return OIPC_VIEW_CODEC_AUTO;
    }
    if (strcmp(s, "h265") == 0 || strcmp(s, "hevc") == 0) {
        return OIPC_RTP_H265;
    }
    if (strcmp(s, "h264") == 0 || strcmp(s, "avc") == 0) {
        return OIPC_RTP_H264;
    }
    return OIPC_VIEW_CODEC_BAD;
}

static const char *codec_name(int codec)
{
    return codec == OIPC_RTP_H264 ? "H.264" : "H.265";
}

struct view_counts {
    unsigned long long packets;
    unsigned long long other;
};

/* How far the stream gets: without a picture, the first of these that stays 0 says where it stops. */
static void tell(const struct view_counts *c, const struct oipc_stream *stream, struct oipc_video *pipe)
{
    uint32_t decoded = 0;
    uint32_t shown = 0;
    uint32_t skipped = 0;
    uint32_t errors = 0;
    int w = 0;
    int h = 0;
    char line[240];

    fpvos_video_stats(oipc_video_decoder(pipe), &decoded, &shown, &skipped, &errors);
    (void)oipc_video_size(pipe, &w, &h);
    fprintf(stderr,
            "oipc_view: packets=%llu other_streams=%llu codec=%s size=%dx%d pictures=%u refused=%u decoded=%u "
            "ready=%u skipped=%u errors=%u\n",
            c->packets, c->other, stream->codec == OIPC_STREAM_UNKNOWN ? "unknown" : codec_name(stream->codec), w, h,
            oipc_video_pictures(pipe), oipc_video_refused(pipe), (unsigned)decoded, (unsigned)shown, (unsigned)skipped,
            (unsigned)errors);
    if (fpvos_video_strip_status(oipc_video_decoder(pipe), line, sizeof line)) {
        fprintf(stderr, "oipc_view: %s\n", line);
    }
    if (fpvos_video_panel_status(oipc_video_decoder(pipe), line, sizeof line)) {
        fprintf(stderr, "oipc_view: %s\n", line);
    }
    {
        const struct oipc_video_strip_counts n = oipc_video_strip_counts(pipe);
        struct oipc_strips form;
        const int open = oipc_video_strips(pipe, &form);

        if (open || n.given + n.waited + n.unusable != 0u) {
            fprintf(stderr, "oipc_view: strips=%d rows=%d given=%u lost=%u late=%u waited=%u unusable=%u\n", open ? form.count : 0,
                    open ? form.rows : 0, n.given, n.lost, n.late, n.waited, n.unusable);
        }
    }
}

/* What still waits in the socket when it ends. Nobody looks at these packets, so this count alone says that they were there. */
static unsigned left_unread(int fd)
{
    unsigned n = 0;
    uint8_t byte;

    while (n < OIPC_VIEW_UNREAD_MOST) {
        if (recv(fd, &byte, sizeof byte, MSG_DONTWAIT) >= 0) {
            n++;
        } else if (errno != EINTR) {
            break;
        }
    }
    return n;
}

static void view_shutdown(struct oipc_video *pipe)
{
    struct fpvos_video_out *dec;

    if (!pipe) {
        return;
    }
    dec = oipc_video_decoder(pipe);
    if (dec) {
        fpvos_video_show_ui(dec, 1);
    }
    oipc_video_destroy(pipe);
}

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s -p <port> -c auto|h265|h264 [-l] [-d]\n"
                    "  -l  the panel follows the camera's rate\n"
                    "  -d  pictures in strips: each strip at once into the picture on the panel\n"
                    "%s panel-guard </dev/null gives the panel its own timing back\n", prog, prog);
}

static int view_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms)
{
#ifdef OIPC_VIEW_TEST
    if (g_test_poll_error) {
        g_test_poll_error = 0;
        errno = EIO;
        return -1;
    }
#endif
    return poll(fds, nfds, timeout_ms);
}

static ssize_t view_recv(int fd, void *buf, size_t len, int flags)
{
#ifdef OIPC_VIEW_TEST
    if (g_test_recv_error) {
        g_test_recv_error = 0;
        errno = EIO;
        return -1;
    }
#endif
    return recv(fd, buf, len, flags);
}

static int run_loop(int port, int codec)
{
    const int silence_ms = silence_ms_cfg();
    const uint64_t silence_us = (uint64_t)silence_ms * 1000u;
    struct oipc_video *pipe = NULL;
    struct oipc_stream stream;
    struct view_counts counts = {0, 0};
    unsigned fec_k = OIPC_VIEW_FEC_K;
    const int fec_k_set = fec_k_cfg(&fec_k);
    uint64_t tell_us = mono_us() + OIPC_VIEW_TELL_US;
    int told_codec = 0;
    int auto_codec = OIPC_STREAM_UNKNOWN;
    int codec_changed = 0;
    int fd;
    uint64_t last_rx_us = 0;
    int had_rx = 0;
    int exit_code = 0;
    unsigned unread;

    fd = open_listen_socket(port);
    if (fd < 0) {
        fprintf(stderr, "oipc_view: bind 127.0.0.1:%d failed: %s\n", port, strerror(errno));
        return 1;
    }

    oipc_stream_init(&stream);
    /* With "auto" the first parameter set opens it. */
    if (codec != OIPC_VIEW_CODEC_AUTO) {
        pipe = open_pipe(codec, fec_k);
    }
    if (!pipe && codec != OIPC_VIEW_CODEC_AUTO) {
        fprintf(stderr, "oipc_view: video pipeline unavailable\n");
        close(fd);
        return 1;
    }

    while (!g_stop) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int timeout_ms = OIPC_VIEW_POLL_MS;
        uint64_t now;

        now = mono_us();
        if (now >= tell_us) {
            if (counts.packets != 0u) {
                tell(&counts, &stream, pipe);
            }
            tell_us = now + OIPC_VIEW_TELL_US;
        }
        if (had_rx && last_rx_us > 0u && now > last_rx_us && now - last_rx_us >= silence_us) {
            oipc_video_rtp_reset(pipe);
            had_rx = 0;
            last_rx_us = 0;
        }

        if (had_rx && last_rx_us > 0u) {
            uint64_t left = last_rx_us + silence_us - now;
            if (left < (uint64_t)timeout_ms * 1000u) {
                timeout_ms = (int)(left / 1000u);
                if (timeout_ms < 1) {
                    timeout_ms = 1;
                }
            }
        }

        {
            /* Here all that came was read. A repair that is still in the socket is not too late, however long the decoder held us up. */
            const uint64_t due = oipc_video_strips_due(pipe, now);

            if (due != 0u && due - now < (uint64_t)timeout_ms * 1000u) {
                timeout_ms = (int)((due - now + 999u) / 1000u);
            }
        }

        {
            int rc = view_poll(&pfd, 1, g_stop ? 0 : timeout_ms);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "oipc_view: poll: %s\n", strerror(errno));
                exit_code = 1;
                break;
            }
        }

        if (g_stop) {
            break;
        }

        if ((pfd.revents & POLLIN) == 0) {
            continue;
        }

        while (!g_stop) {
            uint8_t buf[OIPC_VIEW_RX_BUF];
            ssize_t n;
            enum oipc_stream_verdict what;
            int told;

            n = view_recv(fd, buf, sizeof buf, MSG_DONTWAIT | MSG_TRUNC);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "oipc_view: recv: %s\n", strerror(errno));
                exit_code = 1;
                g_stop = 1;
                break;
            }
            if (n == 0) {
                break;
            }
            if (n > (ssize_t)sizeof buf) {
                continue;
            }
            told = told_fec_k(buf, (size_t)n);
            if (told >= 0) {
                if (told > 0 && !fec_k_set && (unsigned)told != fec_k) {
                    fec_k = (unsigned)told;
                    oipc_video_fec_k(pipe, fec_k);
                    fprintf(stderr, "oipc_view: a repair block has %u packets\n", fec_k);
                }
                continue;
            }
            counts.packets++;
            now = mono_us();
            what = oipc_stream_look(&stream, buf, (size_t)n, now);
            if (what == OIPC_STREAM_OTHER) {
                counts.other++;
                continue;
            }
            if (what == OIPC_STREAM_VIDEO_NEW) {
                if (pipe && codec == OIPC_VIEW_CODEC_AUTO && stream.codec != auto_codec) {
                    codec_changed = 1;
                    break;
                }
                if (codec != OIPC_VIEW_CODEC_AUTO && stream.codec != codec && !told_codec) {
                    fprintf(stderr, "oipc_view: the air unit sends %s, but the setting is %s: no picture\n",
                            codec_name(stream.codec), codec_name(codec));
                    told_codec = 1;
                }
                if (pipe) {
                    /* Its sequence numbers have nothing to do with those before. */
                    oipc_video_rtp_reset(pipe);
                } else {
                    auto_codec = stream.codec;
                    fprintf(stderr, "oipc_view: the air unit sends %s\n", codec_name(auto_codec));
                    pipe = open_pipe(auto_codec, fec_k);
                    if (!pipe) {
                        break;
                    }
                }
            }
            if (!pipe) {
                continue;
            }
            (void)oipc_video_rtp_input(pipe, buf, (size_t)n);
            last_rx_us = now;
            had_rx = 1;
            if (oipc_video_state(pipe) != OIPC_VIDEO_RUNNING) {
                break;
            }
        }
        if (codec_changed) {
            fprintf(stderr, "oipc_view: the codec changed, ending to start again\n");
            break;
        }
        if (!pipe) {
            if (auto_codec == OIPC_STREAM_UNKNOWN) {
                continue;
            }
            fprintf(stderr, "oipc_view: video pipeline unavailable\n");
            exit_code = 1;
            break;
        }
        if (oipc_video_state(pipe) == OIPC_VIDEO_TOO_LARGE) {
            int w = 0;
            int h = 0;

            (void)oipc_video_size(pipe, &w, &h);
            fprintf(stderr, "oipc_view: pictures of %dx%d are too large, 1920x1088 is the most: change it on the air unit\n",
                    w, h);
            exit_code = 1;
            break;
        }
        if (oipc_video_state(pipe) == OIPC_VIDEO_STALLED) {
            fprintf(stderr, "oipc_view: the decoder takes no more pictures, ending to start again\n");
            exit_code = 1;
            break;
        }
        if (oipc_video_state(pipe) == OIPC_VIDEO_SIZE_CHANGED) {
            fprintf(stderr, "oipc_view: the picture size changed, ending to start again\n");
            break;
        }
        if (oipc_video_state(pipe) == OIPC_VIDEO_NO_DECODER) {
            fprintf(stderr, "oipc_view: video decoder unavailable\n");
            exit_code = 1;
            break;
        }
    }

    unread = left_unread(fd);
    close(fd);
    oipc_video_rtp_flush(pipe); /* before the counts are told, so that what comes out of it is in them */
    if (counts.packets != 0u) {
        tell(&counts, &stream, pipe);
    }
    if (counts.packets != 0u || unread != 0u) {
        fprintf(stderr, "oipc_view: unread=%u\n", unread);
    }
    view_shutdown(pipe);
    return exit_code;
}

int oipc_view_main_entry(int argc, char **argv)
{
    int port = 0;
    int codec = OIPC_VIEW_CODEC_AUTO;
    int opt;
    /* By the environment too: for oipc_play, which starts us */
    struct fpvos_video_prefs prefs = {
        .lock = env_on("OIPC_VIEW_PANEL_LOCK"), .direct = env_on("OIPC_VIEW_STRIPS_DIRECT"), .slow_rows = env_on("OIPC_VIEW_SLOW_ROWS"),
    };

    /* How panel_out.c starts us a second time: it mends the panel's timing when the first ends without having done so */
    if (argc == 2 && strcmp(argv[1], "panel-guard") == 0) {
        return panel_out_guard_main(fpvos_video_panel_reset);
    }

    g_stop = 0;
#ifdef OIPC_VIEW_TEST
    g_test_poll_error = 0;
    g_test_recv_error = 0;
#endif
    optind = 0;

    while ((opt = getopt(argc, argv, "p:c:ldh")) != -1) {
        switch (opt) {
        case 'p': {
            char *end = NULL;
            long x = strtol(optarg, &end, 10);

            if (end == optarg || *end != '\0' || x <= 0 || x > 65535) {
                usage(argv[0]);
                return 2;
            }
            port = (int)x;
            break;
        }
        case 'c': {
            const int c = parse_codec(optarg);

            if (c == OIPC_VIEW_CODEC_BAD) {
                usage(argv[0]);
                return 2;
            }
            codec = c;
            break;
        }
        case 'l':
            prefs.lock = 1;
            break;
        case 'd':
            prefs.direct = 1;
            break;
        default:
            usage(argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }

    if (port <= 0 || port > 65535) {
        usage(argv[0]);
        return 2;
    }

    fpvos_video_prefer(&prefs);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    return run_loop(port, codec);
}

#ifndef OIPC_VIEW_TEST
int main(int argc, char **argv)
{
    return oipc_view_main_entry(argc, argv);
}
#endif