/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _DEFAULT_SOURCE
#include "oipc_view.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void oipc_video_hal_fake_reset(void);
unsigned oipc_video_hal_fake_submit_count(void);
int oipc_video_hal_fake_submit_get(unsigned i, const uint8_t **data, size_t *len, uint32_t *codec);

static const uint8_t annexb[4] = {0, 0, 0, 1};

static int failures;

struct view_args {
    int argc;
    char **argv;
    int rc;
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

int main(void)
{
    test_udp_key_to_decoder();
    test_udp_large_idr_packet();
    test_silence_reset_requires_key();
    if (failures) {
        fprintf(stderr, "oipc_view_test: %d failure(s)\n", failures);
        return 1;
    }
    puts("oipc_view_test: OK");
    return 0;
}