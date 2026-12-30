/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _DEFAULT_SOURCE
#include "oipc_view.h"
#include "video_out.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

void oipc_video_hal_fake_reset(void);
unsigned oipc_video_hal_fake_submit_count(void);
int oipc_video_hal_fake_submit_get(unsigned i, const uint8_t **data, size_t *len, uint32_t *codec);
void oipc_video_hal_fake_set_submit_delay_us(unsigned delay_us);

static const uint8_t annexb[4] = {0, 0, 0, 1};

static int failures;

struct view_args {
    int argc;
    char **argv;
    volatile int rc;
};

static void expect(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static size_t make_rtp(uint8_t *out, uint16_t seq, uint32_t ts, int marker, const uint8_t *pay, size_t pay_len)
{
    out[0] = 0x80;
    out[1] = (uint8_t)((marker ? 0x80 : 0) | 96);
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)(seq);
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)(ts);
    memset(out + 8, 0x22, 4);
    if (pay_len) {
        memcpy(out + 12, pay, pay_len);
    }
    return 12u + pay_len;
}

static size_t build_h265_key_ap(uint8_t *ap)
{
    static const uint8_t vps[] = {0x40, 0x01, 0x0c, 0x01};
    static const uint8_t sps[] = {0x42, 0x01, 0x01, 0x01};
    static const uint8_t pps[] = {0x44, 0x01, 0xc0, 0x00};
    static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x09};
    const uint8_t *nals[] = {vps, sps, pps, idr};
    const size_t nlens[] = {sizeof vps, sizeof sps, sizeof pps, sizeof idr};
    size_t off = 2;

    ap[0] = 0x60;
    ap[1] = 0x01;
    for (size_t k = 0; k < 4; k++) {
        ap[off++] = (uint8_t)(nlens[k] >> 8);
        ap[off++] = (uint8_t)nlens[k];
        memcpy(ap + off, nals[k], nlens[k]);
        off += nlens[k];
    }
    return off;
}

static int udp_send_rtp(int port, const uint8_t *rtp, size_t len)
{
    int fd;
    struct sockaddr_in dst;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)port);
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (sendto(fd, rtp, len, 0, (struct sockaddr *)&dst, sizeof dst) != (ssize_t)len) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

struct run_root_paths {
    char root[128];
    char display[160];
    char hide[200];
    char ack[200];
};

struct flood_args {
    int port;
    volatile sig_atomic_t stop;
    uint64_t until_us;
};

static uint64_t mono_us(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int make_run_root(struct run_root_paths *paths)
{
    char tmpl[] = "/tmp/oipc_view_test.XXXXXX";
    int fd;

    if (!mkdtemp(tmpl)) {
        return -1;
    }
    (void)snprintf(paths->root, sizeof paths->root, "%s", tmpl);
    (void)snprintf(paths->display, sizeof paths->display, "%s/display", paths->root);
    (void)snprintf(paths->hide, sizeof paths->hide, "%s/gui_hide", paths->display);
    (void)snprintf(paths->ack, sizeof paths->ack, "%s/gui_hidden", paths->display);
    if (mkdir(paths->display, 0700) != 0) {
        (void)rmdir(paths->root);
        return -1;
    }
    fd = open(paths->ack, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) {
        (void)rmdir(paths->display);
        (void)rmdir(paths->root);
        return -1;
    }
    close(fd);
    return 0;
}

static void remove_run_root(const struct run_root_paths *paths)
{
    unlink(paths->hide);
    unlink(paths->ack);
    (void)rmdir(paths->display);
    (void)rmdir(paths->root);
}

static void *flood_rtp(void *arg)
{
    struct flood_args *fa = arg;
    uint8_t ap[128];
    uint8_t rtp[256];
    size_t ap_len;
    uint16_t seq = 1;
    uint32_t ts = 100;
    int fd;
    struct sockaddr_in dst;

    ap_len = build_h265_key_ap(ap);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return NULL;
    }
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)fa->port);
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    while (!fa->stop && mono_us() < fa->until_us) {
        size_t rtp_len = make_rtp(rtp, seq, ts, 1, ap, ap_len);
        ssize_t sent = sendto(fd, rtp, rtp_len, 0, (struct sockaddr *)&dst, sizeof dst);

        if (sent < 0) {
            break;
        }
        seq++;
        ts += 3000u;
    }
    close(fd);
    return NULL;
}

static void *view_thread(void *arg)
{
    struct view_args *va = arg;

    va->rc = oipc_view_main_entry(va->argc, va->argv);
    return NULL;
}

static void wait_view_ready(void)
{
    for (int i = 0; i < 200; i++) {
        usleep(5000);
    }
}

static size_t build_h264_key_stap(uint8_t *stap)
{
    static const uint8_t sps[] = {0x67, 0x42, 0x00, 0x1f};
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t idr[] = {0x65, 0x88, 0xaa, 0xbb};
    size_t off = 1;

    stap[0] = 0x78;
    stap[off++] = 0;
    stap[off++] = (uint8_t)sizeof sps;
    memcpy(stap + off, sps, sizeof sps);
    off += sizeof sps;
    stap[off++] = 0;
    stap[off++] = (uint8_t)sizeof pps;
    memcpy(stap + off, pps, sizeof pps);
    off += sizeof pps;
    stap[off++] = 0;
    stap[off++] = (uint8_t)sizeof idr;
    memcpy(stap + off, idr, sizeof idr);
    off += sizeof idr;
    return off;
}

static void test_udp_h264_key_codec(void)
{
    const int port = 37653;
    char port_s[16];
    uint8_t stap[64];
    uint8_t rtp[128];
    size_t stap_len;
    size_t rtp_len;
    pthread_t th;
    struct view_args va;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h264";
    char *argv[] = {a0, a1, port_s, a3, a4, NULL};
    const uint8_t *got = NULL;
    size_t got_len = 0;
    uint32_t codec = 99u;

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);

    stap_len = build_h264_key_stap(stap);
    rtp_len = make_rtp(rtp, 1, 100, 1, stap, stap_len);
    (void)snprintf(port_s, sizeof port_s, "%d", port);

    va.argc = 5;
    va.argv = argv;
    va.rc = -1;
    expect(pthread_create(&th, NULL, view_thread, &va) == 0, "pthread view h264");

    wait_view_ready();
    expect(udp_send_rtp(port, rtp, rtp_len) == 0, "udp h264 key rtp");
    usleep(300000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "h264 decoder submit");
    expect(oipc_video_hal_fake_submit_get(0, &got, &got_len, &codec) == 0, "h264 submit codec readback");
    expect(codec == (uint32_t)FPVOS_CODEC_H264, "h264 codec id");

    oipc_view_stop();
    expect(pthread_join(th, NULL) == 0, "join view h264");
    expect(va.rc == 0, "view exit h264");
}

/* -c auto: nothing says which codec comes. Sound with sequence numbers of its own is between the video's packets. */
static void test_auto_codec(const int port, int h264)
{
    static const uint8_t h264_sps[] = {0x67, 0x42, 0xc0, 0x32, 0xda, 0x01, 0x40, 0x16, 0xe4};
    static const uint8_t h264_pps[] = {0x68, 0xce, 0x38, 0x80};
    static const uint8_t h264_idr[] = {0x65, 0x88, 0xaa, 0xbb};
    static const uint8_t h265_vps[] = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60};
    static const uint8_t h265_sps[] = {0x42, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
                                       0x00, 0x78, 0xa0, 0x02, 0x80, 0x80, 0x2d, 0x16, 0x59, 0x59, 0xa4, 0x93, 0x2b, 0xc0, 0x5a,
                                       0x02, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x78, 0x10};
    static const uint8_t h265_pps[] = {0x44, 0x01, 0xc0, 0x00};
    static const uint8_t h265_idr[] = {0x26, 0x01, 0xaf, 0x09};
    static const uint8_t sound[] = {0xfc, 0x01, 0x02, 0x03};
    const uint8_t *nals4[] = {h264_sps, h264_pps, h264_idr};
    const size_t lens4[] = {sizeof h264_sps, sizeof h264_pps, sizeof h264_idr};
    const uint8_t *nals5[] = {h265_vps, h265_sps, h265_pps, h265_idr};
    const size_t lens5[] = {sizeof h265_vps, sizeof h265_sps, sizeof h265_pps, sizeof h265_idr};
    const unsigned per = h264 ? 3u : 4u;
    char port_s[16];
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char *argv[] = {a0, a1, port_s, NULL};
    struct view_args va = {3, argv, -1};
    pthread_t th;
    const uint8_t *got = NULL;
    size_t got_len = 0;
    uint32_t codec = 99u;

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);
    (void)snprintf(port_s, sizeof port_s, "%d", port);
    expect(pthread_create(&th, NULL, view_thread, &va) == 0, "pthread view auto");
    wait_view_ready();
    for (unsigned i = 0; i < 3u * per; i++) {
        uint8_t rtp[128];
        size_t len = make_rtp(rtp, (uint16_t)(900u + 7u * i), 5u * i, 1, sound, sizeof sound);

        rtp[1] = 98;
        rtp[8] = 0x77;
        expect(udp_send_rtp(port, rtp, len) == 0, "sound rtp");
        len = make_rtp(rtp, (uint16_t)(1u + i), 100u + 3000u * (i / per), i % per == per - 1u,
                       h264 ? nals4[i % per] : nals5[i % per], h264 ? lens4[i % per] : lens5[i % per]);
        expect(udp_send_rtp(port, rtp, len) == 0, "auto rtp");
    }
    usleep(300000);
    expect(oipc_video_hal_fake_submit_count() == 3u, "every picture beside the sound");
    expect(oipc_video_hal_fake_submit_get(0, &got, &got_len, &codec) == 0, "auto codec readback");
    expect(codec == (uint32_t)(h264 ? FPVOS_CODEC_H264 : FPVOS_CODEC_HEVC), "the codec that was sent");
    oipc_view_stop();
    expect(pthread_join(th, NULL) == 0, "join view auto");
    expect(va.rc == 0, "view exit auto");
}

static void test_udp_key_to_decoder(void)
{
    const int port = 37654;
    char port_s[16];
    uint8_t ap[128];
    uint8_t rtp[256];
    size_t ap_len;
    size_t rtp_len;
    pthread_t th;
    struct view_args va;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h265";
    char *argv[] = {a0, a1, port_s, a3, a4, NULL};

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);

    ap_len = build_h265_key_ap(ap);
    rtp_len = make_rtp(rtp, 1, 100, 1, ap, ap_len);
    (void)snprintf(port_s, sizeof port_s, "%d", port);

    va.argc = 5;
    va.argv = argv;
    va.rc = -1;
    expect(pthread_create(&th, NULL, view_thread, &va) == 0, "pthread view");

    wait_view_ready();
    expect(udp_send_rtp(port, rtp, rtp_len) == 0, "udp key rtp");
    usleep(300000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "udp path decoder submit");

    oipc_view_stop();
    expect(pthread_join(th, NULL) == 0, "join view");
    expect(va.rc == 0, "view exit code");
}

static size_t build_h265_key_annexb_au(uint8_t *out, const uint8_t *idr_body, size_t idr_len)
{
    static const uint8_t vps[] = {0x40, 0x01, 0x0c, 0x01};
    static const uint8_t sps[] = {0x42, 0x01, 0x01, 0x01};
    static const uint8_t pps[] = {0x44, 0x01, 0xc0, 0x00};
    const uint8_t *nals[] = {vps, sps, pps, idr_body};
    const size_t nlens[] = {sizeof vps, sizeof sps, sizeof pps, idr_len};
    size_t off = 0;

    for (size_t k = 0; k < 4; k++) {
        memcpy(out + off, annexb, sizeof annexb);
        off += sizeof annexb;
        memcpy(out + off, nals[k], nlens[k]);
        off += nlens[k];
    }
    return off;
}

static size_t build_h265_key_ap_large(uint8_t *ap, const uint8_t *idr_body, size_t idr_len)
{
    static const uint8_t vps[] = {0x40, 0x01, 0x0c, 0x01};
    static const uint8_t sps[] = {0x42, 0x01, 0x01, 0x01};
    static const uint8_t pps[] = {0x44, 0x01, 0xc0, 0x00};
    const uint8_t *nals[] = {vps, sps, pps, idr_body};
    const size_t nlens[] = {sizeof vps, sizeof sps, sizeof pps, idr_len};
    size_t off = 2;

    ap[0] = 0x60;
    ap[1] = 0x01;
    for (size_t k = 0; k < 4; k++) {
        ap[off++] = (uint8_t)(nlens[k] >> 8);
        ap[off++] = (uint8_t)nlens[k];
        memcpy(ap + off, nals[k], nlens[k]);
        off += nlens[k];
    }
    return off;
}

static void test_udp_large_idr_packet(void)
{
    const int port = 37656;
    const size_t idr_len = 2966u;
    char port_s[16];
    uint8_t idr[3000];
    uint8_t ap[4100];
    uint8_t rtp[4100];
    uint8_t exp[3200];
    size_t ap_len;
    size_t rtp_len;
    size_t exp_len;
    pthread_t th;
    struct view_args va;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h265";
    char *argv[] = {a0, a1, port_s, a3, a4, NULL};
    const uint8_t *got = NULL;
    size_t got_len = 0;

    idr[0] = 0x26;
    memset(idr + 1, 0xa5, idr_len - 1u);

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);

    ap_len = build_h265_key_ap_large(ap, idr, idr_len);
    rtp_len = make_rtp(rtp, 1, 100, 1, ap, ap_len);
    expect(rtp_len > 2048u && rtp_len <= 4096u, "rtp size between 2048 and 4096");
    exp_len = build_h265_key_annexb_au(exp, idr, idr_len);
    (void)snprintf(port_s, sizeof port_s, "%d", port);

    va.argc = 5;
    va.argv = argv;
    va.rc = -1;
    expect(pthread_create(&th, NULL, view_thread, &va) == 0, "pthread view large");

    wait_view_ready();
    expect(udp_send_rtp(port, rtp, rtp_len) == 0, "udp large key rtp");
    usleep(300000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "large pkt one decoder submit");
    expect(oipc_video_hal_fake_submit_get(0, &got, &got_len, NULL) == 0, "large submit readback");
    expect(got_len == exp_len, "large submit length");
    expect(got && memcmp(got, exp, exp_len) == 0, "large submit annex-b bytes");

    oipc_view_stop();
    expect(pthread_join(th, NULL) == 0, "join view large");
    expect(va.rc == 0, "view exit large");
}

static void test_silence_reset_requires_key(void)
{
    const int port = 37655;
    char port_s[16];
    uint8_t ap[128];
    uint8_t rtp_key[256];
    uint8_t rtp_p[128];
    static const uint8_t p_nal[] = {0x02, 0x01, 0x55, 0x66};
    size_t ap_len;
    pthread_t th;
    struct view_args va;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h265";
    char *argv[] = {a0, a1, port_s, a3, a4, NULL};

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "150", 1);

    ap_len = build_h265_key_ap(ap);
    (void)make_rtp(rtp_key, 1, 100, 1, ap, ap_len);
    (void)make_rtp(rtp_p, 2, 200, 1, p_nal, sizeof p_nal);
    (void)snprintf(port_s, sizeof port_s, "%d", port);

    va.argc = 5;
    va.argv = argv;
    va.rc = -1;
    expect(pthread_create(&th, NULL, view_thread, &va) == 0, "pthread view silence");

    wait_view_ready();
    expect(udp_send_rtp(port, rtp_key, 12u + ap_len) == 0, "first key");
    usleep(200000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "one submit after first key");

    usleep(250000);
    expect(udp_send_rtp(port, rtp_p, 12u + sizeof p_nal) == 0, "p frame after silence");
    usleep(150000);
    expect(oipc_video_hal_fake_submit_count() == 1u, "no submit without key after silence");

    (void)make_rtp(rtp_key, 3, 300, 1, ap, ap_len);
    expect(udp_send_rtp(port, rtp_key, 12u + ap_len) == 0, "second key");
    usleep(250000);
    expect(oipc_video_hal_fake_submit_count() == 2u, "second key submits after reset");

    oipc_view_stop();
    expect(pthread_join(th, NULL) == 0, "join view silence");
    expect(va.rc == 0, "view exit silence");
}

static void test_sigterm_busy_rx_releases_lease(void)
{
    const int port = 37657;
    char port_s[16];
    uint64_t t0;
    uint64_t stop_latency_us;
    pthread_t th;
    pthread_t sender;
    struct view_args va;
    struct run_root_paths run_root;
    struct flood_args flood;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h265";
    char *argv[] = {a0, a1, port_s, a3, a4, NULL};

    oipc_video_hal_fake_reset();
    oipc_video_hal_fake_set_submit_delay_us(75000u);
    setenv("OIPC_VIEW_HIDE_GUI", "1", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);
    if (make_run_root(&run_root) != 0) {
        expect(0, "tmp TG_RUN_ROOT");
        oipc_video_hal_fake_set_submit_delay_us(0u);
        return;
    }
    setenv("TG_RUN_ROOT", run_root.root, 1);

    (void)snprintf(port_s, sizeof port_s, "%d", port);

    va.argc = 5;
    va.argv = argv;
    va.rc = -1;
    if (pthread_create(&th, NULL, view_thread, &va) != 0) {
        expect(0, "pthread view term");
        unsetenv("TG_RUN_ROOT");
        remove_run_root(&run_root);
        oipc_video_hal_fake_set_submit_delay_us(0u);
        return;
    }

    wait_view_ready();
    expect(access(run_root.hide, F_OK) != 0, "the goggles' interface stays until there is a picture");

    flood.port = port;
    flood.stop = 0;
    flood.until_us = mono_us() + 2500000u;
    if (pthread_create(&sender, NULL, flood_rtp, &flood) != 0) {
        expect(0, "pthread flood sender");
        oipc_view_stop();
        (void)pthread_join(th, NULL);
        unsetenv("TG_RUN_ROOT");
        remove_run_root(&run_root);
        oipc_video_hal_fake_set_submit_delay_us(0u);
        return;
    }
    usleep(150000);
    expect(access(run_root.hide, F_OK) == 0, "gui_hide lease exists");
    {
        char line[64] = "";
        FILE *f = fopen(run_root.hide, "r");

        /* alpha 0 would also keep the buttons from the menus of the goggles */
        expect(f != NULL && fgets(line, sizeof line, f) != NULL && strstr(line, "alpha=255") != NULL,
               "menus are drawn over the video");
        if (f != NULL) {
            fclose(f);
        }
    }

    t0 = mono_us();
    expect(kill(getpid(), SIGTERM) == 0, "sigterm self");
    expect(pthread_join(th, NULL) == 0, "join view term");
    stop_latency_us = mono_us() - t0;
    flood.stop = 1;
    expect(pthread_join(sender, NULL) == 0, "join flood sender");
    oipc_video_hal_fake_set_submit_delay_us(0u);

    expect(va.rc == 0, "view exit sigterm");
    expect(stop_latency_us < 1000000u, "sigterm exits while rx busy");
    expect(access(run_root.hide, F_OK) != 0, "gui_hide lease removed");

    unsetenv("TG_RUN_ROOT");
    remove_run_root(&run_root);
}

static void test_runtime_error_exit_code(void)
{
    const int port_poll = 37658;
    const int port_recv = 37659;
    char port_poll_s[16];
    char port_recv_s[16];
    uint8_t ap[128];
    uint8_t rtp[256];
    size_t ap_len;
    size_t rtp_len;
    pthread_t th;
    struct view_args va;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h265";
    char *argv_poll[] = {a0, a1, port_poll_s, a3, a4, NULL};
    char *argv_recv[] = {a0, a1, port_recv_s, a3, a4, NULL};

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);
    (void)snprintf(port_poll_s, sizeof port_poll_s, "%d", port_poll);
    va.argc = 5;
    va.argv = argv_poll;
    va.rc = -1;
    if (pthread_create(&th, NULL, view_thread, &va) != 0) {
        expect(0, "pthread view poll err");
        return;
    }
    wait_view_ready();
    oipc_view_test_force_poll_error();
    expect(pthread_join(th, NULL) == 0, "join view poll err");
    expect(va.rc == 1, "poll error returns non-zero");

    ap_len = build_h265_key_ap(ap);
    rtp_len = make_rtp(rtp, 1, 100, 1, ap, ap_len);
    (void)snprintf(port_recv_s, sizeof port_recv_s, "%d", port_recv);
    va.argc = 5;
    va.argv = argv_recv;
    va.rc = -1;
    if (pthread_create(&th, NULL, view_thread, &va) != 0) {
        expect(0, "pthread view recv err");
        return;
    }
    wait_view_ready();
    oipc_view_test_force_recv_error();
    expect(udp_send_rtp(port_recv, rtp, rtp_len) == 0, "trigger recv path");
    expect(pthread_join(th, NULL) == 0, "join view recv err");
    expect(va.rc == 1, "recv error returns non-zero");
}

static void test_size_change_ends_view(void)
{
    static const char *const sps_hex[] = {
        "420101016000000300900000030000030078a00280802d165959a4932bc05a020000030002000003007810",
        "42010101600000030090000003000003007ba003c08010e596566924caf0168080000003008000001e04"};
    const int port = 37660;
    char port_s[16];
    pthread_t th;
    struct view_args va;
    char a0[] = "oipc_view";
    char a1[] = "-p";
    char a3[] = "-c";
    char a4[] = "h265";
    char *argv[] = {a0, a1, port_s, a3, a4, NULL};

    oipc_video_hal_fake_reset();
    setenv("OIPC_VIEW_HIDE_GUI", "0", 1);
    setenv("OIPC_VIEW_SILENCE_MS", "5000", 1);
    (void)snprintf(port_s, sizeof port_s, "%d", port);
    va.argc = 5;
    va.argv = argv;
    va.rc = -1;
    expect(pthread_create(&th, NULL, view_thread, &va) == 0, "pthread view size");
    wait_view_ready();
    for (unsigned i = 0; i < 2; i++) {
        static const uint8_t vps[] = {0x40, 0x01, 0x0c, 0x01};
        static const uint8_t pps[] = {0x44, 0x01, 0xc0, 0x00};
        static const uint8_t idr[] = {0x26, 0x01, 0xaf, 0x09};
        uint8_t sps[64];
        size_t n = 0;
        unsigned b;

        for (const char *p = sps_hex[i]; sscanf(p, "%2x", &b) == 1; p += 2) {
            sps[n++] = (uint8_t)b;
        }
        const uint8_t *nals[] = {vps, sps, pps, idr};
        const size_t lens[] = {sizeof vps, n, sizeof pps, sizeof idr};
        for (unsigned k = 0; k < 4; k++) {
            uint8_t rtp[128];
            const size_t len = make_rtp(rtp, (uint16_t)(1u + 4u * i + k), 100u + 3000u * i, k == 3, nals[k], lens[k]);

            expect(udp_send_rtp(port, rtp, len) == 0, "size rtp");
        }
        usleep(200000);
    }
    /* without a stop: the session starts it again for the new size */
    for (int i = 0; i < 200 && va.rc == -1; i++) {
        usleep(10000);
    }
    expect(va.rc == 0, "a size change ends the program, and is not an error");
    oipc_view_stop();
    expect(pthread_join(th, NULL) == 0, "join view size");
    expect(oipc_video_hal_fake_submit_count() == 1u, "only the first size reached the decoder");
}

int main(void)
{
    alarm(180);
    test_udp_h264_key_codec();
    test_auto_codec(37661, 0);
    test_auto_codec(37662, 1);
    test_udp_key_to_decoder();
    test_udp_large_idr_packet();
    test_silence_reset_requires_key();
    test_sigterm_busy_rx_releases_lease();
    test_runtime_error_exit_code();
    test_size_change_ends_view();
    if (failures) {
        fprintf(stderr, "oipc_view_test: %d failure(s)\n", failures);
        return 1;
    }
    puts("oipc_view_test: OK");
    return 0;
}