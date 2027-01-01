/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * oipc_play: shows a film from a file through oipc_view, to try the picture without any radio.
 *
 * It starts the oipc_view beside it, sends the film to its port on loopback as an air unit would (RTP, RFC 6184 and
 * RFC 7798), and stops it afterwards. The film is a bare H.264 or H.265 stream (Annex B) without B-frames: pictures are
 * sent, and shown, in the order of the file.
 *
 * With -s the film's pictures are the strips of larger ones (docs/strips.md): strip 0, 1, ... of the first, then of the next.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "fpvos_sps.h"
#include "oipc_strip_ext.h"
#include "oipc_stream.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PLAY_PORT 5600
#define PLAY_PAYLOAD 1400u /* bytes after the RTP header */
#define PLAY_RTP_HDR 12u
#define PLAY_HDR_MAX (PLAY_RTP_HDR + OIPC_STRIP_EXT_SIZE)
#define PLAY_MAX_FILE (256L << 20)
#define PLAY_REFUSED_MS 3000 /* oipc_view needs a moment until it listens */
#define PLAY_LAST_MS 200     /* until oipc_view has read the last picture: it reads nothing more once it is told to end */
#define PLAY_NS 1000000000LL

struct nal {
    size_t at;
    size_t len;
    int ends_picture;
};

struct film {
    uint8_t *data;
    size_t len;
    struct nal *nal;
    size_t nals;
    int codec;
};

struct stream {
    int fd;
    uint16_t seq;
    uint32_t stamp;
    size_t hdr;  /* bytes before the payload */
    size_t room; /* and of the payload: a packet with the extension is not longer than one without */
    struct oipc_strip_ext strip; /* of the next packet; count 0: whole pictures */
    unsigned long long packets;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int64_t mono_ns(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * PLAY_NS + ts.tv_nsec;
}

static void sleep_until(int64_t ns)
{
    const struct timespec ts = {(time_t)(ns / PLAY_NS), (long)(ns % PLAY_NS)};

    while (!g_stop && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

/* ---- the film ---- */

static int read_file(const char *path, struct film *f)
{
    struct stat st;
    FILE *in = fopen(path, "rb");

    if (in == NULL || fstat(fileno(in), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > PLAY_MAX_FILE) {
        fprintf(stderr, "oipc_play: cannot read %s: %s\n", path, in == NULL ? strerror(errno) : "no file, or over 256 MB");
        if (in != NULL) {
            fclose(in);
        }
        return -1;
    }
    f->data = malloc((size_t)st.st_size + 1u);
    f->len = f->data == NULL ? 0u : fread(f->data, 1, (size_t)st.st_size, in);
    fclose(in);
    if (f->data == NULL || f->len != (size_t)st.st_size) {
        fprintf(stderr, "oipc_play: cannot read %s\n", path);
        return -1;
    }
    return 0;
}

/* The start of the next NAL unit from `at` on, behind its start code; f->len if there is none. */
static size_t next_nal(const struct film *f, size_t at)
{
    for (; at + 3u < f->len; at++) {
        if (f->data[at] == 0u && f->data[at + 1u] == 0u && f->data[at + 2u] == 1u) {
            return at + 3u;
        }
    }
    return f->len;
}

/* Is it part of a picture (1), and if so the first part of it (2)? 0: something that comes before a picture; -1: after it. */
static int nal_place(int codec, const uint8_t *nal)
{
    if (codec == OIPC_RTP_H265) {
        const int type = (nal[0] >> 1) & 0x3f;

        if (type < 32) {
            return (nal[2] & 0x80u) != 0u ? 2 : 1;
        }
        /* end of sequence, end of stream, filler, SEI for the picture before */
        return type == 36 || type == 37 || type == 38 || type == 40 ? -1 : 0;
    }
    {
        const int type = nal[0] & 0x1f;

        if (type >= 1 && type <= 5) {
            return (nal[1] & 0x80u) != 0u ? 2 : 1;
        }
        return type == 10 || type == 11 || type == 12 ? -1 : 0;
    }
}

/* Finds the NAL units and where each picture ends. The film begins at its first parameter set: what is before cannot be decoded. */
static int parse_film(struct film *f)
{
    size_t room = 0;
    int have_picture = 0; /* the units since the last end have a picture in them */

    f->codec = OIPC_STREAM_UNKNOWN;
    for (size_t at = next_nal(f, 0); at < f->len;) {
        const size_t next = next_nal(f, at);
        size_t end = next < f->len ? next - 3u : f->len;
        int place;

        while (end > at && f->data[end - 1u] == 0u) {
            end--; /* a NAL unit never ends with one: these belong to the next start code, or fill up */
        }
        if (f->codec == OIPC_STREAM_UNKNOWN) {
            f->codec = oipc_stream_nal_codec(f->data + at, end - at);
        }
        if (f->codec == OIPC_STREAM_UNKNOWN || end - at < 3u) {
            at = next;
            continue;
        }
        place = nal_place(f->codec, f->data + at);
        if (have_picture && (place == 2 || place == 0)) {
            f->nal[f->nals - 1u].ends_picture = 1;
            have_picture = 0;
        }
        have_picture |= place > 0;
        if (f->nals == room) {
            struct nal *more;

            room = room == 0u ? 1024u : 2u * room;
            more = realloc(f->nal, room * sizeof *more);
            if (more == NULL) {
                return -1;
            }
            f->nal = more;
        }
        f->nal[f->nals++] = (struct nal){at, end - at, 0};
        at = next;
    }
    if (have_picture) {
        f->nal[f->nals - 1u].ends_picture = 1;
    }
    while (f->nals != 0u && !f->nal[f->nals - 1u].ends_picture) {
        f->nals--; /* belongs to a picture that is no longer in the file */
    }
    return f->nals != 0u ? 0 : -1;
}

/* ---- RTP ---- */

static size_t nal_packets(size_t len, size_t hdr, size_t room)
{
    return len <= room ? 1u : (len - hdr + room - hdr - 2u) / (room - hdr - 1u);
}

/* `last`: of its picture. 0: taken; 1: nobody listens; -1: another error */
static int put(struct stream *s, uint8_t *pkt, size_t len, int last)
{
    int err = 0;
    socklen_t err_len = sizeof err;
    const int marker = last && s->strip.strip + 1 >= s->strip.count;

    pkt[0] = s->strip.count != 0 ? 0x90 : 0x80;
    pkt[1] = (uint8_t)((marker ? 0x80u : 0u) | 96u);
    pkt[2] = (uint8_t)(s->seq >> 8);
    pkt[3] = (uint8_t)s->seq;
    pkt[4] = (uint8_t)(s->stamp >> 24);
    pkt[5] = (uint8_t)(s->stamp >> 16);
    pkt[6] = (uint8_t)(s->stamp >> 8);
    pkt[7] = (uint8_t)s->stamp;
    memcpy(pkt + 8, "play", 4); /* SSRC */
    if (s->strip.count != 0) {
        s->strip.last = last;
        oipc_strip_ext_write(pkt + PLAY_RTP_HDR, &s->strip);
        s->strip.packet++;
    }
    s->seq++;
    if (send(s->fd, pkt, s->hdr + len, 0) < 0) {
        err = errno;
    } else {
        /* on loopback the refusal is there at once */
        (void)getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &err_len);
    }
    if (err == 0) {
        s->packets++;
        return 0;
    }
    if (err == ECONNREFUSED) {
        return 1;
    }
    fprintf(stderr, "oipc_play: send: %s\n", strerror(err));
    return -1;
}

/* One NAL unit; its packets are `gap` ns apart, the first at `*due`. */
static int put_nal(struct stream *s, const struct film *f, const struct nal *n, int64_t *due, int64_t gap)
{
    const uint8_t *nal = f->data + n->at;
    const size_t hdr = f->codec == OIPC_RTP_H265 ? 2u : 1u;
    const size_t part = s->room - hdr - 1u;
    uint8_t pkt[PLAY_HDR_MAX + PLAY_PAYLOAD];
    uint8_t *pay = pkt + s->hdr;

    if (n->len <= s->room) {
        memcpy(pay, nal, n->len);
        sleep_until(*due);
        *due += gap;
        return put(s, pkt, n->len, n->ends_picture);
    }
    for (size_t at = hdr; at < n->len && !g_stop; at += part) {
        const size_t len = n->len - at < part ? n->len - at : part;
        const int last = at + len == n->len;
        const uint8_t flags = (uint8_t)((at == hdr ? 0x80u : 0u) | (last ? 0x40u : 0u));
        int rc;

        if (f->codec == OIPC_RTP_H265) {
            pay[0] = (uint8_t)((nal[0] & 0x81u) | (49u << 1));
            pay[1] = nal[1];
            pay[2] = (uint8_t)(flags | ((nal[0] >> 1) & 0x3fu));
        } else {
            pay[0] = (uint8_t)((nal[0] & 0xe0u) | 28u);
            pay[1] = (uint8_t)(flags | (nal[0] & 0x1fu));
        }
        memcpy(pay + hdr + 1u, nal + at, len);
        sleep_until(*due);
        *due += gap;
        rc = put(s, pkt, hdr + 1u + len, last && n->ends_picture);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/* The picture that begins with unit `i`, its packets spread over half of its time. Returns as put(); `*next`: the unit after it. */
static int put_picture(struct stream *s, const struct film *f, size_t i, int64_t due, int64_t period, size_t *next)
{
    const size_t hdr = f->codec == OIPC_RTP_H265 ? 2u : 1u;
    size_t packets = 0;
    size_t end = i;

    do {
        packets += nal_packets(f->nal[end].len, hdr, s->room);
    } while (!f->nal[end++].ends_picture);
    *next = end;
    for (; i < end && !g_stop; i++) {
        const int rc = put_nal(s, f, &f->nal[i], &due, period / 2 / (int64_t)packets);

        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/* ---- oipc_view ---- */

static const char *env_or(const char *name, const char *fallback)
{
    const char *v = getenv(name);

    return v != NULL && *v != '\0' ? v : fallback;
}

/* Names every other program that has a video decoder open. DJI's own video and ours at the same time were never tried. */
static int decoder_users(void)
{
    const char *nodes = env_or("OIPC_PLAY_DECODERS", "/dev/vdec");
    DIR *proc = opendir("/proc");
    struct dirent *p;
    int users = 0;

    while (proc != NULL && (p = readdir(proc)) != NULL) {
        const long pid = strtol(p->d_name, NULL, 10);
        char path[64];
        char name[64] = "?";
        struct dirent *d;
        DIR *fds;
        int uses = 0;

        if (pid <= 0 || pid == (long)getpid()) {
            continue;
        }
        (void)snprintf(path, sizeof path, "/proc/%ld/fd", pid);
        fds = opendir(path);
        while (fds != NULL && !uses && (d = readdir(fds)) != NULL) {
            char to[PATH_MAX];
            const ssize_t n = readlinkat(dirfd(fds), d->d_name, to, sizeof to - 1u);

            if (n > 0) {
                to[n] = '\0';
                uses = strncmp(to, nodes, strlen(nodes)) == 0;
            }
        }
        if (fds != NULL) {
            closedir(fds);
        }
        if (uses) {
            FILE *f;

            (void)snprintf(path, sizeof path, "/proc/%ld/comm", pid);
            f = fopen(path, "r");
            if (f != NULL) {
                if (fgets(name, sizeof name, f) != NULL) {
                    name[strcspn(name, "\n")] = '\0';
                }
                fclose(f);
            }
            fprintf(stderr, "oipc_play: %s (pid %ld) has the video decoder open\n", name, pid);
            users++;
        }
    }
    if (proc != NULL) {
        closedir(proc);
    }
    return users;
}

static int port_is_free(const struct sockaddr_in *to)
{
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const int ok = fd >= 0 && bind(fd, (const struct sockaddr *)to, sizeof *to) == 0;

    if (fd >= 0) {
        close(fd);
    }
    return ok;
}

static pid_t start_view(int port)
{
    char self[PATH_MAX];
    char beside[PATH_MAX + 16];
    char port_s[16];
    const char *bin;
    const pid_t parent = getpid();
    const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
    pid_t pid;

    self[n > 0 ? n : 0] = '\0';
    if (strrchr(self, '/') != NULL) {
        *strrchr(self, '/') = '\0';
    }
    (void)snprintf(beside, sizeof beside, "%s/oipc_view", self);
    (void)snprintf(port_s, sizeof port_s, "%d", port);
    bin = env_or("OIPC_PLAY_VIEW", beside);
    pid = fork();
    if (pid == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) {
            _exit(1);
        }
        /* Nothing is repaired here, so a strip has nothing to wait for. */
        (void)setenv("OIPC_VIEW_FEC_K", "0", 0);
        execl(bin, "oipc_view", "-p", port_s, "-c", "auto", (char *)NULL);
        fprintf(stderr, "oipc_play: cannot start %s: %s\n", bin, strerror(errno));
        _exit(127);
    }
    return pid;
}

/* Lets it give the screen back by itself; that takes up to a second. */
static void stop_view(pid_t pid)
{
    (void)kill(pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
        if (waitpid(pid, NULL, WNOHANG) != 0) {
            return;
        }
        (void)usleep(50000);
    }
    fprintf(stderr, "oipc_play: oipc_view does not end, killing it\n");
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, NULL, 0);
}

/* ---- */

static int usage(void)
{
    fprintf(stderr,
            "Usage: oipc_play [-r pictures per second] [-l times] [-p port] [-s rows] [-n] [-f] FILM\n"
            "  FILM  a bare H.264 or H.265 stream without B-frames, at most 1920x1088\n"
            "  -r    default 60, at most 400\n"
            "  -l    how many times, default 3; 0: until it is stopped\n"
            "  -p    default %d\n"
            "  -s    the film's pictures are strips of larger ones: the row at which each begins, as 0,224,448,672\n"
            "  -n    only send: oipc_view runs already\n"
            "  -f    start even if another program has the video decoder open\n",
            PLAY_PORT);
    return 2;
}

static int number(const char *s, double min, double max, double *out)
{
    char *end = NULL;

    *out = strtod(s, &end);
    return end != s && *end == '\0' && *out >= min && *out <= max;
}

/* One decoder takes them all, so every strip must have the first one's size. */
static int same_sizes(const struct film *f, int strips, int width, int height)
{
    size_t small = 0;

    for (size_t i = 0; i < f->nals; i++) {
        const struct nal *n = &f->nal[i];
        int w = width;
        int h = height;

        /* with its start code, which is in front of it in the file */
        if ((f->data[n->at] >> 1 & 0x3f) == 33 && fpvos_hevc_size(f->data + n->at - 3, n->len + 3u, &w, &h) != 0 && (w != width || h != height)) {
            fprintf(stderr, "oipc_play: strip %d is %dx%d, strip 0 %dx%d: all strips need the same size\n", (int)(small % (size_t)strips), w, h,
                    width, height);
            return 0;
        }
        small += n->ends_picture != 0;
    }
    return 1;
}

/* The strips that `-s` names, as the film's own size completes them. 0: they make up a picture; -2: not, and it was said why */
static int read_strips(const char *tops, const struct film *f, struct oipc_strip_ext *e, int *width, int *height)
{
    struct oipc_strips s;

    memset(&s, 0, sizeof s);
    for (const char *p = tops;; p++) {
        char *end = NULL;
        const long row = strtol(p, &end, 10);

        if (end == p || row < 0 || row > 4096 || s.count == OIPC_STRIPS_MAX || (*end != ',' && *end != '\0')) {
            return -1;
        }
        s.top[s.count++] = (int)row;
        p = end;
        if (*p == '\0') {
            break;
        }
    }
    if (s.count < 2 || f->codec != OIPC_RTP_H265 || fpvos_hevc_size(f->data, f->len, &s.width, &s.height) != 1) {
        return -1;
    }
    s.rows = s.top[s.count - 1] + s.height;
    if (s.rows > OIPC_STRIPS_ROWS) {
        fprintf(stderr, "oipc_play: with -s %s the strips make up %d rows: %d are the most\n", tops, s.rows, OIPC_STRIPS_ROWS);
        return -2;
    }
    if (!oipc_strips_valid(&s)) {
        return -1;
    }
    memset(e, 0, sizeof *e);
    e->count = s.count;
    e->rows = s.rows;
    memcpy(e->top, s.top, sizeof e->top);
    *width = s.width;
    *height = s.height;
    return 0;
}

/* oipc_view cannot see how many pictures a second come, and needs it for the level of the stream that it makes of the strips. */
static void tell_rate(double pictures)
{
    char s[16];

    (void)snprintf(s, sizeof s, "%d", (int)pictures + (pictures > (int)pictures));
    (void)setenv("OIPC_VIEW_RATE", s, 0);
}

/* Leaves off the strips of a last picture that is not whole. */
static void whole_pictures(struct film *f, int strips)
{
    size_t small = 0;
    size_t left;

    for (size_t i = 0; i < f->nals; i++) {
        small += f->nal[i].ends_picture != 0;
    }
    for (left = small % (size_t)strips; left != 0u && f->nals != 0u;) {
        f->nals--;
        left -= f->nals == 0u || f->nal[f->nals - 1u].ends_picture;
    }
}

/* 0: played to its end or stopped by a signal */
static int play(struct stream *s, const struct film *f, double rate, long times, pid_t view)
{
    const int64_t period = (int64_t)((double)PLAY_NS / rate);
    const int64_t began = mono_ns();
    int64_t due = began;
    int64_t refused_since = 0;
    const unsigned strips = s->strip.count != 0 ? (unsigned)s->strip.count : 1u;
    unsigned long long pictures = 0;
    unsigned long long number = 0; /* goes on at a whole picture when the film begins again */
    size_t i = 0;
    int rc = 0;

    for (long round = 0; !g_stop && rc == 0 && (times == 0 || round < times);) {
        int status = 0;
        int sent;

        if (view > 0 && waitpid(view, &status, WNOHANG) == view) {
            fprintf(stderr, "oipc_play: oipc_view ended (%s %d) after %llu pictures\n",
                    WIFSIGNALED(status) ? "signal" : "code", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status), pictures);
            return -1;
        }
        s->stamp = (uint32_t)(uint64_t)((double)(number - number % strips) * 90000.0 / rate + 0.5);
        s->strip.strip = (int)(number % strips);
        s->strip.picture = (uint16_t)(number / strips);
        s->strip.packet = 0;
        sent = put_picture(s, f, i, due, period, &i);
        if (sent < 0) {
            rc = 1;
        } else if (sent > 0) {
            /* From the beginning again: whoever listens next needs the parameter sets. */
            const int64_t now = mono_ns();

            refused_since = refused_since == 0 ? now : refused_since;
            if (now - refused_since > PLAY_REFUSED_MS * (PLAY_NS / 1000)) {
                fprintf(stderr, "oipc_play: nothing takes the stream\n");
                rc = 1;
            }
            i = 0;
            number += strips - number % strips;
            due = now + PLAY_NS / 20;
            sleep_until(due);
        } else if (!g_stop) {
            refused_since = 0;
            pictures++;
            number++;
            due += period;
            if (i == f->nals) {
                i = 0;
                round++;
            }
        }
    }
    sleep_until(due);
    printf("oipc_play: sent pictures=%llu packets=%llu codec=%s in %.1f s\n", pictures, s->packets,
           f->codec == OIPC_RTP_H264 ? "H.264" : "H.265", (double)(mono_ns() - began) / (double)PLAY_NS);
    (void)fflush(stdout);
    return rc;
}

int main(int argc, char **argv)
{
    struct sigaction act;
    struct sockaddr_in to;
    struct film film;
    struct stream s;
    double port = PLAY_PORT;
    double rate = 60.0;
    double times = 3.0;
    int only_send = 0;
    int force = 0;
    const char *tops = NULL;
    pid_t view = 0;
    int opt;
    int rc;

    while ((opt = getopt(argc, argv, "p:r:l:s:nfh")) != -1) {
        int ok = 1;

        switch (opt) {
        case 'p': ok = number(optarg, 1, 65535, &port); break;
        case 'r': ok = number(optarg, 1, 400, &rate); break;
        case 'l': ok = number(optarg, 0, 1e6, &times); break;
        case 's': tops = optarg; break;
        case 'n': only_send = 1; break;
        case 'f': force = 1; break;
        default: ok = 0; break;
        }
        if (!ok) {
            return usage();
        }
    }
    if (optind + 1 != argc) {
        return usage();
    }

    memset(&film, 0, sizeof film);
    if (read_file(argv[optind], &film) != 0) {
        return 2;
    }
    if (parse_film(&film) != 0) {
        fprintf(stderr, "oipc_play: no H.264 or H.265 stream in %s (a bare one is needed, not .mp4 or .mkv)\n", argv[optind]);
        return 2;
    }

    memset(&s, 0, sizeof s);
    s.hdr = PLAY_RTP_HDR;
    s.room = PLAY_PAYLOAD;
    if (tops != NULL) {
        int width = 0;
        int height = 0;
        const int bad = read_strips(tops, &film, &s.strip, &width, &height);

        if (bad != 0) {
            if (bad == -1) {
                fprintf(stderr, "oipc_play: the strips of %s do not make up a picture with -s %s\n", argv[optind], tops);
            }
            return 2;
        }
        if (!same_sizes(&film, s.strip.count, width, height)) {
            return 2;
        }
        tell_rate(rate / s.strip.count);
        whole_pictures(&film, s.strip.count);
        if (film.nals == 0u) {
            fprintf(stderr, "oipc_play: %s has no whole picture with -s %s\n", argv[optind], tops);
            return 2;
        }
        s.hdr = PLAY_HDR_MAX;
        s.room = PLAY_PAYLOAD - OIPC_STRIP_EXT_SIZE;
    }

    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!only_send) {
        if (!port_is_free(&to)) {
            fprintf(stderr, "oipc_play: port %d is in use: switch OpenIPC off first\n", (int)port);
            return 1;
        }
        if (decoder_users() != 0 && !force) {
            fprintf(stderr, "oipc_play: not started. No aircraft linked, no recording open in the Album? Then -f starts it anyway\n");
            return 1;
        }
    }

    memset(&act, 0, sizeof act);
    act.sa_handler = on_signal;
    (void)sigaction(SIGINT, &act, NULL);
    (void)sigaction(SIGTERM, &act, NULL);
    (void)sigaction(SIGHUP, &act, NULL);
    (void)signal(SIGPIPE, SIG_IGN); /* the shell went away: go on to the end and stop oipc_view */

    s.fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s.fd < 0 || connect(s.fd, (struct sockaddr *)&to, sizeof to) != 0) {
        fprintf(stderr, "oipc_play: socket: %s\n", strerror(errno));
        return 1;
    }
    if (!only_send) {
        view = start_view((int)port);
        if (view < 0) {
            fprintf(stderr, "oipc_play: fork: %s\n", strerror(errno));
            return 1;
        }
    }

    rc = play(&s, &film, rate, (long)times, view);
    if (view > 0 && rc >= 0) {
        sleep_until(mono_ns() + PLAY_LAST_MS * (PLAY_NS / 1000));
        stop_view(view);
    }
    close(s.fd);
    free(film.nal);
    free(film.data);
    return rc == 0 ? 0 : 1;
}
