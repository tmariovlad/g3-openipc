/* Config → child argv wiring for mod settings. SPDX-License-Identifier: AGPL-3.0-or-later */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "oipc_crypto.h"
#include "oipc_session.h"

#define OIPC_TEST_PATH 512

static char g_root[] = "/tmp/oipc_menu_XXXXXX";
static char g_case[OIPC_TEST_PATH];

static void path_cat(char *out, size_t cap, const char *a, const char *b)
{
    int n = snprintf(out, cap, "%s%s", a, b);
    assert(n > 0 && (size_t)n < cap);
}

static int mkdir_p(const char *path)
{
    return mkdir(path, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static int mkdir_tree(const char *path)
{
    char buf[OIPC_TEST_PATH];
    size_t len;

    (void)snprintf(buf, sizeof buf, "%s", path);
    len = strlen(buf);
    for (size_t i = 1; i < len; i++) {
        if (buf[i] != '/') {
            continue;
        }
        buf[i] = '\0';
        if (mkdir_p(buf) != 0) {
            return -1;
        }
        buf[i] = '/';
    }
    return mkdir_p(buf);
}

static void write_key(const char *path)
{
    unsigned char buf[OIPC_CRYPTO_BOX_SECRETKEYBYTES + OIPC_CRYPTO_BOX_PUBLICKEYBYTES];
    FILE *f;
    size_t i;

    for (i = 0; i < sizeof buf; i++) {
        buf[i] = (unsigned char)(0xa5u ^ (unsigned char)i);
    }
    f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(buf, 1, sizeof buf, f) == sizeof buf);
    assert(fclose(f) == 0);
}

static void setup_sysfs(const char *usb_root)
{
    char path[OIPC_TEST_PATH];
    FILE *f;

    snprintf(path, sizeof path, "%s/2-1", usb_root);
    assert(mkdir(path, 0755) == 0 || errno == EEXIST);
    snprintf(path, sizeof path, "%s/2-1/idVendor", usb_root);
    f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs("0bda\n", f) >= 0);
    fclose(f);
    snprintf(path, sizeof path, "%s/2-1/idProduct", usb_root);
    f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs("a81a\n", f) >= 0);
    fclose(f);
    snprintf(path, sizeof path, "%s/2-1/busnum", usb_root);
    f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs("1\n", f) >= 0);
    fclose(f);
    snprintf(path, sizeof path, "%s/2-1/devnum", usb_root);
    f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs("2\n", f) >= 0);
    fclose(f);
}

static int read_child_pid(const char *role)
{
    char path[1024];
    FILE *f;
    int pid = -1;

    snprintf(path, sizeof path, "%s/run/child_%s.pid", g_case, role);
    f = fopen(path, "r");
    if (f == NULL) {
        return -1;
    }
    if (fscanf(f, "%d", &pid) != 1) {
        pid = -1;
    }
    fclose(f);
    return pid;
}

static char *read_all(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;

    if (f == NULL) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    n = ftell(f);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = malloc((size_t)n + 1u);
    assert(buf != NULL);
    if (n > 0) {
        assert(fread(buf, 1, (size_t)n, f) == (size_t)n);
    }
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void case_begin(const char *name)
{
    char cmd[OIPC_TEST_PATH + 64];
    snprintf(g_case, sizeof g_case, "%s/%s", g_root, name);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_case);
    assert(system(cmd) == 0);
    assert(mkdir_p(g_case) == 0);
}

static void env_common(const char *fake_bin, const char *log_path)
{
    char data[OIPC_TEST_PATH];
    char run[OIPC_TEST_PATH];
    char usb[OIPC_TEST_PATH];
    char nodes[OIPC_TEST_PATH];
    char key_path[OIPC_TEST_PATH];

    path_cat(data, sizeof data, g_case, "/data");
    path_cat(run, sizeof run, g_case, "/run");
    path_cat(usb, sizeof usb, g_case, "/sys/bus/usb/devices");
    path_cat(nodes, sizeof nodes, g_case, "/dev/bus/usb");
    assert(mkdir_tree(data) == 0);
    assert(mkdir_tree(run) == 0);
    assert(mkdir_tree(usb) == 0);
    assert(mkdir_tree(nodes) == 0);
    path_cat(key_path, sizeof key_path, data, "/gs.key");
    write_key(key_path);

    setenv("TG_RUN_DIR", run, 1);
    setenv("TG_DATA_DIR", data, 1);
    setenv("OIPC_USB_DEVICES", usb, 1);
    setenv("OIPC_USB_NODES", nodes, 1);
    setenv("OIPC_SESSION_USB_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_ONBOARD_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_RX_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_VIEW_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_LOG", log_path, 1);
    setenv("OIPC_SESSION_POLL_MS", "30", 1);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    unsetenv("OIPC_SESSION_SOURCE");
    unsetenv("OIPC_SESSION_CODEC");
    unsetenv("OIPC_SESSION_WIFI_CHANNEL");
    unsetenv("OIPC_SESSION_WIDTH_MHZ");
    unsetenv("OIPC_SESSION_LINK_ID");
}

static void write_config(const char *body)
{
    char path[OIPC_TEST_PATH];
    FILE *f;

    path_cat(path, sizeof path, g_case, "/openipc.conf");
    f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs(body, f) >= 0);
    assert(fclose(f) == 0);
    setenv("TG_CONFIG_FILE", path, 1);
}

static void wait_pid(const char *role, int ms)
{
    for (int i = 0; i < ms; i += 10) {
        if (read_child_pid(role) > 0) {
            return;
        }
        usleep(10000);
    }
    assert(0 && "timeout waiting for child");
}

static pid_t start_supervisor(void)
{
    pid_t pid = fork();
    char *argv[] = {(char *)"oipc_session", NULL};

    assert(pid >= 0);
    if (pid == 0) {
        if (oipc_session_main(1, argv) != 0) {
            _exit(1);
        }
        _exit(0);
    }
    return pid;
}

static void test_usb_channel_and_link(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char usb_log_path[OIPC_TEST_PATH];
    char rx_log_path[OIPC_TEST_PATH];
    char *usb_log;
    char *rx_log;
    pid_t sup;

    case_begin("usb_cfg");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("channel=149\nwidth_mhz=40\nlink_id=12345\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    sup = start_supervisor();
    wait_pid("usb", 8000);
    wait_pid("rx", 8000);
    path_cat(usb_log_path, sizeof usb_log_path, g_case, "/run/child_usb.log");
    path_cat(rx_log_path, sizeof rx_log_path, g_case, "/run/child_rx.log");
    usb_log = read_all(usb_log_path);
    rx_log = read_all(rx_log_path);
    assert(usb_log != NULL && rx_log != NULL);
    assert(strstr(usb_log, "--wifi-channel 149") != NULL);
    assert(strstr(usb_log, "--width 40") != NULL);
    assert(strstr(rx_log, "-i 12345") != NULL);
    free(usb_log);
    free(rx_log);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_onboard_forces_10mhz(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char onb_log_path[OIPC_TEST_PATH];
    char *onb_log;
    pid_t sup;

    case_begin("onb_width");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=onboard\nwidth_mhz=40\nchannel=36\n");

    sup = start_supervisor();
    wait_pid("onboard", 8000);
    path_cat(onb_log_path, sizeof onb_log_path, g_case, "/run/child_onboard.log");
    onb_log = read_all(onb_log_path);
    assert(onb_log != NULL);
    assert(strstr(onb_log, "--width 10") != NULL);
    free(onb_log);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_invalid_channel_default(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char usb_log_path[OIPC_TEST_PATH];
    char *usb_log;
    pid_t sup;

    case_begin("bad_ch");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("channel=12\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    sup = start_supervisor();
    wait_pid("usb", 8000);
    path_cat(usb_log_path, sizeof usb_log_path, g_case, "/run/child_usb.log");
    usb_log = read_all(usb_log_path);
    assert(usb_log != NULL);
    assert(strstr(usb_log, "--wifi-channel 36") != NULL);
    free(usb_log);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

int main(int argc, char **argv)
{
    alarm(180);
    assert(mkdtemp(g_root) != NULL);
    assert(argc >= 2);
    test_usb_channel_and_link(argv[1]);
    test_onboard_forces_10mhz(argv[1]);
    test_invalid_channel_default(argv[1]);
    {
        char cmd[OIPC_TEST_PATH + 32];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_root);
        (void)system(cmd);
    }
    printf("oipc_session_menu_test: ok\n");
    return 0;
}