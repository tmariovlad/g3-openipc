/* Host tests for service/oipc_session.c. SPDX-License-Identifier: AGPL-3.0-or-later */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "oipc_crypto.h"
#include "oipc_session.h"

#define OIPC_TEST_PATH 512

static char g_root[] = "/tmp/oipc_sess_XXXXXX";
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
    size_t i;
    FILE *f;

    for (i = 0; i < sizeof buf; i++) {
        buf[i] = (unsigned char)(0xa5u ^ (unsigned char)i);
    }
    f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(buf, 1, sizeof buf, f) == sizeof buf);
    assert(fclose(f) == 0);
}

static void sysfs_write(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");

    assert(f != NULL);
    assert(fputs(text, f) >= 0);
    assert(fclose(f) == 0);
}

static void setup_sysfs(const char *usb_root, int with_adapter)
{
    char path[OIPC_TEST_PATH];

    snprintf(path, sizeof path, "%s/2-1", usb_root);
    assert(mkdir(path, 0755) == 0 || errno == EEXIST);
    if (!with_adapter) {
        return;
    }
    snprintf(path, sizeof path, "%s/2-1/idVendor", usb_root);
    sysfs_write(path, "0bda\n");
    snprintf(path, sizeof path, "%s/2-1/idProduct", usb_root);
    sysfs_write(path, "a81a\n");
    snprintf(path, sizeof path, "%s/2-1/busnum", usb_root);
    sysfs_write(path, "1\n");
    snprintf(path, sizeof path, "%s/2-1/devnum", usb_root);
    sysfs_write(path, "2\n");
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
    char bus_node[OIPC_TEST_PATH];

    path_cat(data, sizeof data, g_case, "/data");
    path_cat(run, sizeof run, g_case, "/run");
    path_cat(usb, sizeof usb, g_case, "/sys/bus/usb/devices");
    path_cat(nodes, sizeof nodes, g_case, "/dev/bus/usb");
    assert(mkdir_tree(data) == 0);
    assert(mkdir_tree(run) == 0);
    assert(mkdir_tree(usb) == 0);
    assert(mkdir_tree(nodes) == 0);
    path_cat(bus_node, sizeof bus_node, nodes, "/001");
    assert(mkdir_tree(bus_node) == 0);

    path_cat(key_path, sizeof key_path, data, "/gs.key");
    write_key(key_path);

    setenv("TG_RUN_DIR", run, 1);
    setenv("TG_DATA_DIR", data, 1);
    setenv("OIPC_USB_DEVICES", usb, 1);
    setenv("OIPC_USB_NODES", nodes, 1);
    setenv("OIPC_SESSION_USB_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_RX_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_LOG", log_path, 1);
    setenv("OIPC_SESSION_POLL_MS", "30", 1);
    setenv("OIPC_SESSION_COUNT_EVERY", "5", 1);
    setenv("OIPC_SESSION_BACKOFF_BASE_MS", "80", 1);
    unsetenv("OIPC_SESSION_FAKE_MODE");
    unsetenv("OIPC_SESSION_FAKE_EXIT");
}

static void wait_for_file(const char *path, int ms)
{
    for (int i = 0; i < ms; i += 10) {
        if (access(path, F_OK) == 0) {
            return;
        }
        usleep(10000);
    }
    fprintf(stderr, "timeout waiting for %s\n", path);
    abort();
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

static void assert_no_key_bytes(const char *log_text)
{
    unsigned char key[16];
    size_t i;

    for (i = 0; i < sizeof key; i++) {
        key[i] = (unsigned char)(0xa5u ^ (unsigned char)i);
    }
    assert(log_text != NULL);
    assert(memmem(log_text, strlen(log_text), key, sizeof key) == NULL);
}

static pid_t start_supervisor(void)
{
    pid_t pid = fork();
    char *argv[] = {(char *)"oipc_session", NULL};

    assert(pid >= 0);
    if (pid == 0) {
#ifdef __linux__
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        _exit(oipc_session_main(1, argv));
    }
    return pid;
}

static void test_starts_children(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char marker[OIPC_TEST_PATH];
    pid_t sup;

    case_begin("starts");
    path_cat(log_path, sizeof log_path, g_case, "/run/test.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    path_cat(marker, sizeof marker, g_case, "/run/child_usb.log");
    wait_for_file(marker, 2000);
    path_cat(marker, sizeof marker, g_case, "/run/child_rx.log");
    wait_for_file(marker, 2000);

    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);

    path_cat(marker, sizeof marker, g_case, "/run/child_usb.log");
    char *usb_log = read_all(marker);
    path_cat(marker, sizeof marker, g_case, "/run/child_rx.log");
    char *rx_log = read_all(marker);
    char *sup_log = read_all(log_path);
    assert(usb_log != NULL && rx_log != NULL && sup_log != NULL);
    assert(strstr(usb_log, "--device") != NULL);
    assert(strstr(usb_log, "/001/002") != NULL);
    assert(strstr(usb_log, "--channel-id") != NULL);
    assert(strstr(rx_log, "-K") != NULL);
    assert(strstr(rx_log, "gs.key") != NULL);
    assert(strstr(rx_log, "-a 5602") != NULL);
    assert(strstr(sup_log, "counters") != NULL);
    assert_no_key_bytes(sup_log);
    free(usb_log);
    free(rx_log);
    free(sup_log);
}

static void test_unplug_stops(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char rm_path[OIPC_TEST_PATH];
    char marker[OIPC_TEST_PATH];
    pid_t sup;

    case_begin("unplug");
    path_cat(log_path, sizeof log_path, g_case, "/run/unplug.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    path_cat(marker, sizeof marker, g_case, "/run/child_usb.log");
    wait_for_file(marker, 2000);

    path_cat(rm_path, sizeof rm_path, usb_root, "/2-1");
    {
        char cmd[OIPC_TEST_PATH + 64];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", rm_path);
        assert(system(cmd) == 0);
    }

    for (int i = 0; i < 200; i++) {
        char *sup_log = read_all(log_path);
        if (sup_log != NULL && strstr(sup_log, "adapter unplugged") != NULL) {
            free(sup_log);
            goto unplug_ok;
        }
        free(sup_log);
        usleep(30000);
    }
    assert(0 && "expected unplug log");
unplug_ok:
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    char *sup_log = read_all(log_path);
    assert(sup_log != NULL);
    assert(strstr(sup_log, "adapter unplugged") != NULL);
    assert_no_key_bytes(sup_log);
    free(sup_log);
}

static void test_crash_backoff(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    pid_t sup;
    int saw_restart = 0;

    case_begin("crash");
    path_cat(log_path, sizeof log_path, g_case, "/run/crash.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "exit", 1);
    setenv("OIPC_SESSION_FAKE_EXIT", "1", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    for (int i = 0; i < 200; i++) {
        char *sup_log = read_all(log_path);
        const char *p;

        if (sup_log != NULL) {
            for (p = sup_log; (p = strstr(p, "backoff_restart=")) != NULL; p++) {
                if (strtoul(p + strlen("backoff_restart="), NULL, 10) > 0ul) {
                    saw_restart = 1;
                    break;
                }
            }
        }
        free(sup_log);
        if (saw_restart) {
            break;
        }
        usleep(30000);
    }
    assert(saw_restart);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_missing_key(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char key_path[OIPC_TEST_PATH];
    char marker[OIPC_TEST_PATH];
    pid_t sup;
    int saw_wait = 0;

    case_begin("nokey");
    path_cat(log_path, sizeof log_path, g_case, "/run/nokey.log");
    env_common(fake_bin, log_path);
    path_cat(key_path, sizeof key_path, g_case, "/data/gs.key");
    assert(unlink(key_path) == 0);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    for (int i = 0; i < 150; i++) {
        char *sup_log = read_all(log_path);
        if (sup_log != NULL && strstr(sup_log, "waiting for gs.key") != NULL) {
            saw_wait = 1;
        }
        free(sup_log);
        if (saw_wait) {
            break;
        }
        usleep(30000);
    }
    assert(saw_wait);
    path_cat(marker, sizeof marker, g_case, "/run/child_rx.log");
    assert(access(marker, F_OK) != 0);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

int main(int argc, char **argv)
{
    assert(mkdtemp(g_root) != NULL);
    assert(argc >= 2);
    test_starts_children(argv[1]);
    test_unplug_stops(argv[1]);
    test_crash_backoff(argv[1]);
    test_missing_key(argv[1]);
    printf("oipc_session_test: ok\n");
    return 0;
}