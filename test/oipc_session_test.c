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
#include <time.h>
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

static void sysfs_set_devnum(const char *usb_root, int devnum)
{
    char path[OIPC_TEST_PATH];

    snprintf(path, sizeof path, "%s/2-1/devnum", usb_root);
    char buf[16];
    snprintf(buf, sizeof buf, "%d\n", devnum);
    sysfs_write(path, buf);
}

static int read_child_pid(const char *role)
{
    char path[1024];
    FILE *f;
    int pid = -1;
    int n;

    n = snprintf(path, sizeof path, "%s/run/child_%s.pid", g_case, role);
    assert(n > 0 && (size_t)n < sizeof path);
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

static int pid_dead(int pid)
{
    if (pid <= 0) {
        return 1;
    }
    return kill((pid_t)pid, 0) != 0 && errno == ESRCH;
}

static int64_t now_ms(void)
{
    struct timespec ts;

    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static int parse_log_timestamps_ms(const char *log_text, const char *needle, int64_t *out, int max_out)
{
    const char *p = log_text;
    int n = 0;

    while (p != NULL && *p != '\0' && n < max_out) {
        const char *line_end = strchr(p, '\n');

        if (*p == '[') {
            char *end = NULL;
            const char *hit = NULL;
            long long ts = strtoll(p + 1, &end, 10);

            hit = strstr(p, needle);
            if (end != NULL && *end == ']' && hit != NULL && (line_end == NULL || hit < line_end)) {
                out[n++] = (int64_t)ts;
            }
        }
        if (line_end == NULL) {
            break;
        }
        p = line_end + 1;
    }
    return n;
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
    setenv("OIPC_SESSION_ONBOARD_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_RX_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_VIEW_BIN", fake_bin, 1);
    setenv("OIPC_SESSION_LOG", log_path, 1);
    setenv("OIPC_SESSION_POLL_MS", "30", 1);
    setenv("OIPC_SESSION_COUNT_EVERY", "5", 1);
    setenv("OIPC_SESSION_BACKOFF_BASE_MS", "80", 1);
    setenv("OIPC_SESSION_BACKOFF_MAX_MS", "400", 1);
    setenv("OIPC_SESSION_MIN_UPTIME_MS", "2000", 1);
    unsetenv("TG_CONFIG_FILE");
    setenv("OIPC_SESSION_SOURCE", "usb", 1); /* most cases are about the adapter */
    unsetenv("OIPC_SESSION_CODEC");
    unsetenv("OIPC_SESSION_FAKE_MODE");
    unsetenv("OIPC_SESSION_FAKE_EXIT");
    unsetenv("OIPC_SESSION_FAKE_EXIT_AFTER_MS");
    unsetenv("OIPC_SESSION_FAKE_IGNORE_TERM_ROLE");
}

static void wait_for_child_pid(const char *role, int ms)
{
    for (int i = 0; i < ms; i += 10) {
        if (read_child_pid(role) > 0) {
            return;
        }
        usleep(10000);
    }
    fprintf(stderr, "timeout waiting for child_%s.pid\n", role);
    abort();
}

static void wait_for_children_started(const char *const *roles, int n_roles, int ms)
{
    for (int i = 0; i < ms; i += 10) {
        int ready = 1;
        for (int r = 0; r < n_roles; r++) {
            if (read_child_pid(roles[r]) <= 0) {
                ready = 0;
                break;
            }
        }
        if (ready) {
            return;
        }
        usleep(10000);
    }
    fprintf(stderr, "timeout waiting for child pids\n");
    abort();
}

static void write_config(const char *gcase, const char *body)
{
    char path[OIPC_TEST_PATH];
    FILE *f;

    path_cat(path, sizeof path, gcase, "/openipc.conf");
    f = fopen(path, "w");
    assert(f != NULL);
    assert(fputs(body, f) >= 0);
    assert(fclose(f) == 0);
    setenv("TG_CONFIG_FILE", path, 1);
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
    {
        const char *roles[] = {"usb", "rx", "view"};
        wait_for_children_started(roles, 3, 8000);
    }

    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);

    path_cat(marker, sizeof marker, g_case, "/run/child_usb.log");
    char *usb_log = read_all(marker);
    path_cat(marker, sizeof marker, g_case, "/run/child_rx.log");
    char *rx_log = read_all(marker);
    path_cat(marker, sizeof marker, g_case, "/run/child_view.log");
    char *view_log = read_all(marker);
    char *sup_log = read_all(log_path);
    assert(usb_log != NULL && rx_log != NULL && view_log != NULL && sup_log != NULL);
    assert(strstr(usb_log, "--device") != NULL);
    assert(strstr(usb_log, "/001/002") != NULL);
    assert(strstr(usb_log, "--channel-id") != NULL);
    assert(strstr(rx_log, "-K") != NULL);
    assert(strstr(rx_log, "gs.key") != NULL);
    assert(strstr(rx_log, "-a 5602") != NULL);
    assert(strstr(view_log, "-p 5600") != NULL);
    assert(strstr(view_log, "-c auto") != NULL);
    assert(strstr(sup_log, "counters") != NULL);
    assert_no_key_bytes(sup_log);
    free(usb_log);
    free(rx_log);
    free(view_log);
    free(sup_log);
}

static void test_unplug_stops(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char rm_path[OIPC_TEST_PATH];
    pid_t sup;
    int usb_pid;
    int rx_pid;

    case_begin("unplug");
    path_cat(log_path, sizeof log_path, g_case, "/run/unplug.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    {
        const char *roles[] = {"usb", "rx", "view"};
        wait_for_children_started(roles, 3, 8000);
    }
    usb_pid = read_child_pid("usb");
    rx_pid = read_child_pid("rx");
    assert(usb_pid > 0 && rx_pid > 0);

    path_cat(rm_path, sizeof rm_path, usb_root, "/2-1");
    {
        char cmd[OIPC_TEST_PATH + 64];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", rm_path);
        assert(system(cmd) == 0);
    }

    for (int i = 0; i < 200; i++) {
        char *sup_log = read_all(log_path);
        int unplugged = sup_log != NULL && strstr(sup_log, "adapter unplugged") != NULL;

        free(sup_log);
        if (unplugged && pid_dead(usb_pid) && pid_dead(rx_pid)) {
            goto unplug_ok;
        }
        usleep(30000);
    }
    assert(0 && "expected unplug log and stopped children");
unplug_ok:
    setup_sysfs(usb_root, 1);
    for (int i = 0; i < 200; i++) {
        int new_usb = read_child_pid("usb");
        int new_rx = read_child_pid("rx");

        if (new_usb > 0 && new_rx > 0 && new_usb != usb_pid && new_rx != rx_pid && !pid_dead(new_usb) &&
            !pid_dead(new_rx)) {
            break;
        }
        if (i == 199) {
            assert(0 && "expected children to restart after replug");
        }
        usleep(30000);
    }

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
    int64_t starts[16];
    int n_starts = 0;

    case_begin("crash");
    path_cat(log_path, sizeof log_path, g_case, "/run/crash.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "exit", 1);
    setenv("OIPC_SESSION_FAKE_EXIT", "1", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    for (int i = 0; i < 400; i++) {
        char *sup_log = read_all(log_path);

        if (sup_log != NULL) {
            n_starts = parse_log_timestamps_ms(sup_log, "start oipc_usb", starts, 16);
        }
        free(sup_log);
        if (n_starts >= 4) {
            break;
        }
        usleep(30000);
    }
    assert(n_starts >= 4);
    for (int i = 1; i < n_starts; i++) {
        int64_t gap = starts[i] - starts[i - 1];

        assert(gap >= 70);
        if (i == 1) {
            assert(gap >= 140);
        }
        if (i >= 2) {
            assert(gap >= starts[i - 1] - starts[i - 2]);
        }
        assert(gap <= 600);
    }
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_uptime_resets_backoff(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    pid_t sup;
    int64_t starts[16];
    int n_starts = 0;

    case_begin("uptime_reset");
    path_cat(log_path, sizeof log_path, g_case, "/run/uptime_reset.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_MIN_UPTIME_MS", "300", 1);
    setenv("OIPC_SESSION_BACKOFF_BASE_MS", "200", 1);
    setenv("OIPC_SESSION_BACKOFF_MAX_MS", "1600", 1);
    setenv("OIPC_SESSION_FAKE_MODE", "exit_after_ms", 1);
    setenv("OIPC_SESSION_FAKE_EXIT_AFTER_MS", "600", 1);
    setenv("OIPC_SESSION_FAKE_EXIT", "1", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    for (int i = 0; i < 400; i++) {
        char *sup_log = read_all(log_path);

        if (sup_log != NULL) {
            n_starts = parse_log_timestamps_ms(sup_log, "start oipc_usb", starts, 16);
        }
        free(sup_log);
        if (n_starts >= 4) {
            break;
        }
        usleep(30000);
    }
    assert(n_starts >= 4);
    for (int i = 1; i < n_starts; i++) {
        int64_t gap = starts[i] - starts[i - 1];

        assert(gap >= 1000);
        assert(gap < 1350);
    }
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_codec_restart(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char view_marker[OIPC_TEST_PATH];
    pid_t sup;
    int first_view;
    int second_view;
    int third_view;
    int64_t restart_begin;

    case_begin("codec");
    path_cat(log_path, sizeof log_path, g_case, "/run/codec.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_BACKOFF_BASE_MS", "6000", 1);
    setenv("OIPC_SESSION_BACKOFF_MAX_MS", "30000", 1);
    setenv("OIPC_SESSION_FAKE_IGNORE_TERM_ROLE", "view", 1);
    write_config(g_case, "codec=h265\n");
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    wait_for_child_pid("view", 8000);
    first_view = read_child_pid("view");
    assert(first_view > 0);
    path_cat(view_marker, sizeof view_marker, g_case, "/run/child_view.log");
    {
        char *view_log = read_all(view_marker);
        assert(view_log != NULL && strstr(view_log, "-c h265") != NULL);
        free(view_log);
    }

    restart_begin = now_ms();
    write_config(g_case, "codec=h264\n");

    for (int i = 0; i < 120; i++) {
        second_view = read_child_pid("view");
        if (second_view > 0 && second_view != first_view && pid_dead(first_view)) {
            char *view_log = read_all(view_marker);
            if (view_log != NULL && strstr(view_log, "-c h264") != NULL) {
                free(view_log);
                break;
            }
            free(view_log);
        }
        if (i == 119) {
            assert(0 && "expected oipc_view restart with h264");
        }
        usleep(20000);
    }
    assert(now_ms() - restart_begin < 3000);

    restart_begin = now_ms();
    write_config(g_case, "codec=h265\n");
    for (int i = 0; i < 120; i++) {
        third_view = read_child_pid("view");
        if (third_view > 0 && third_view != second_view && pid_dead(second_view)) {
            char *view_log = read_all(view_marker);
            if (view_log != NULL && strstr(view_log, "-c h265") != NULL) {
                free(view_log);
                break;
            }
            free(view_log);
        }
        if (i == 119) {
            assert(0 && "expected second oipc_view restart with h265");
        }
        usleep(20000);
    }
    assert(now_ms() - restart_begin < 3000);

    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    {
        char *sup_log = read_all(log_path);
        assert(sup_log != NULL && strstr(sup_log, "codec changed to h264") != NULL);
        assert(strstr(sup_log, "codec changed to h265") != NULL);
        assert_no_key_bytes(sup_log);
        free(sup_log);
    }
}

static void test_usb_width_fallback(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char marker[OIPC_TEST_PATH];
    pid_t sup;

    case_begin("usb_width");
    path_cat(log_path, sizeof log_path, g_case, "/run/usb_width.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_WIDTH_MHZ", "10", 1);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    wait_for_child_pid("usb", 8000);
    path_cat(marker, sizeof marker, g_case, "/run/child_usb.log");
    {
        char *usb_log = read_all(marker);
        assert(usb_log != NULL);
        assert(strstr(usb_log, "--width 20") != NULL);
        free(usb_log);
    }
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_onboard_without_adapter(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    pid_t sup;
    char *onb_log;
    char *view_log;

    case_begin("onboard");
    path_cat(log_path, sizeof log_path, g_case, "/run/onboard.log");
    env_common(fake_bin, log_path);
    write_config(g_case, "source=onboard\ncodec=h264\n");
    unsetenv("OIPC_SESSION_SOURCE");
    unsetenv("OIPC_SESSION_CODEC");
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 0);

    sup = start_supervisor();
    {
        const char *roles[] = {"onboard", "rx", "view"};
        wait_for_children_started(roles, 3, 8000);
    }

    {
        char path[OIPC_TEST_PATH];
        path_cat(path, sizeof path, g_case, "/run/child_onboard.log");
        onb_log = read_all(path);
    }
    {
        char path[OIPC_TEST_PATH];
        path_cat(path, sizeof path, g_case, "/run/child_view.log");
        view_log = read_all(path);
    }
    assert(onb_log != NULL && view_log != NULL);
    assert(strstr(onb_log, "oipc_onboard") != NULL);
    assert(strstr(onb_log, "--channel-id") != NULL);
    assert(strstr(view_log, "-c h264") != NULL);
    free(onb_log);
    free(view_log);

    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    char *sup_log = read_all(log_path);
    assert(sup_log != NULL);
    assert(strstr(sup_log, "oipc_session start source=onboard") != NULL);
    assert(strstr(sup_log, "start oipc_onboard") != NULL);
    assert_no_key_bytes(sup_log);
    free(sup_log);
}

static void test_devnum_change(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char marker[OIPC_TEST_PATH];
    pid_t sup;
    char *usb_log;
    int old_usb;
    int saw_reenum = 0;

    case_begin("devnum");
    path_cat(log_path, sizeof log_path, g_case, "/run/devnum.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    wait_for_child_pid("usb", 8000);
    path_cat(marker, sizeof marker, g_case, "/run/child_usb.log");
    usb_log = read_all(marker);
    assert(usb_log != NULL);
    assert(strstr(usb_log, "/001/002") != NULL);
    free(usb_log);
    old_usb = read_child_pid("usb");
    assert(old_usb > 0);

    sysfs_set_devnum(usb_root, 4);

    for (int i = 0; i < 200; i++) {
        char *sup_log = read_all(log_path);

        if (sup_log != NULL && strstr(sup_log, "adapter re-enumerated") != NULL) {
            saw_reenum = 1;
        }
        free(sup_log);
        if (saw_reenum && pid_dead(old_usb)) {
            break;
        }
        if (i == 199) {
            assert(0 && "expected re-enumeration and child stop");
        }
        usleep(30000);
    }

    for (int i = 0; i < 200; i++) {
        usb_log = read_all(marker);
        if (usb_log != NULL && strstr(usb_log, "/001/004") != NULL) {
            free(usb_log);
            break;
        }
        free(usb_log);
        if (i == 199) {
            assert(0 && "expected new device path after devnum change");
        }
        usleep(30000);
    }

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

/* On the goggles the menu starts the session by its full path, with a PATH that does not name the mod's directory. */
static void test_children_next_to_program(const char *fake_bin)
{
    static const char *const names[] = {"oipc_usb", "oipc_rx", "oipc_view"};
    static const char *const vars[] = {"OIPC_SESSION_USB_BIN", "OIPC_SESSION_ONBOARD_BIN", "OIPC_SESSION_RX_BIN",
                                       "OIPC_SESSION_VIEW_BIN"};
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char self_dir[OIPC_TEST_PATH];
    char old_path[4096];
    char cmd[2048];
    pid_t sup;
    ssize_t n;

    case_begin("next_to_program");
    path_cat(log_path, sizeof log_path, g_case, "/run/next.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    n = readlink("/proc/self/exe", self_dir, sizeof self_dir - 1u);
    assert(n > 0);
    self_dir[n] = '\0';
    *strrchr(self_dir, '/') = '\0';
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        int k = snprintf(cmd, sizeof cmd, "cp '%s' '%s/%s'", fake_bin, self_dir, names[i]);
        assert(k > 0 && (size_t)k < sizeof cmd);
        assert(system(cmd) == 0);
    }
    for (size_t i = 0; i < sizeof vars / sizeof vars[0]; i++) {
        unsetenv(vars[i]);
    }
    (void)snprintf(old_path, sizeof old_path, "%s", getenv("PATH"));
    setenv("PATH", "/nonexistent", 1);

    sup = start_supervisor();
    setenv("PATH", old_path, 1);
    {
        const char *roles[] = {"usb", "rx", "view"};
        wait_for_children_started(roles, 3, 4000);
    }
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char path[OIPC_TEST_PATH + 32];
        (void)snprintf(path, sizeof path, "%s/%s", self_dir, names[i]);
        assert(unlink(path) == 0);
    }
}

/* What a child writes to stderr, and a child that cannot be started, must be in the session's log. */
static void test_child_errors_in_log(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char *sup_log = NULL;
    pid_t sup;
    int found = 0;

    case_begin("child_errors");
    path_cat(log_path, sizeof log_path, g_case, "/run/errors.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    setenv("OIPC_SESSION_FAKE_STDERR", "fake child says why", 1);
    setenv("OIPC_SESSION_VIEW_BIN", "/nonexistent/oipc_view", 1);
    setenv("OIPC_SESSION_LOG_MAX", "4000", 1);
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root, 1);

    sup = start_supervisor();
    for (int i = 0; i < 100 && !found; i++) {
        sup_log = read_all(log_path);
        found = sup_log != NULL && strstr(sup_log, "fake child says why") != NULL &&
                strstr(sup_log, "cannot start /nonexistent/oipc_view") != NULL;
        if (sup_log != NULL) {
            assert_no_key_bytes(sup_log);
        }
        free(sup_log);
        usleep(30000);
    }
    /* counters are written every few polls, so an unbounded log passes this size within the wait */
    sleep(3);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    unsetenv("OIPC_SESSION_FAKE_STDERR");
    unsetenv("OIPC_SESSION_LOG_MAX");
    if (!found) {
        fprintf(stderr, "child errors missing from the session log\n");
        abort();
    }
    {
        struct stat st;
        char old_log[OIPC_TEST_PATH];
        path_cat(old_log, sizeof old_log, log_path, ".1");
        assert(stat(log_path, &st) == 0 && st.st_size < 8000);
        assert(stat(old_log, &st) == 0 && st.st_size > 0);
    }
}

/* tinkerglass kills every program of a mod 3 s after it asked them to stop. Giving the radio back and closing the
 * decoder take most of that, so they get it, and one that hangs must not use up the rest. */
static void test_stop_budget(const char *fake_bin, const char *stop_ms, const char *hanging_role)
{
    char log_path[OIPC_TEST_PATH];
    char *sup_log;
    pid_t sup;
    int64_t begin;
    int64_t took;

    case_begin("stop_budget");
    path_cat(log_path, sizeof log_path, g_case, "/run/stop.log");
    env_common(fake_bin, log_path);
    write_config(g_case, "source=onboard\n");
    unsetenv("OIPC_SESSION_SOURCE");
    setenv("OIPC_SESSION_FAKE_MODE", "run", 1);
    setenv("OIPC_SESSION_FAKE_STOP_MS", stop_ms, 1);
    if (hanging_role != NULL) {
        setenv("OIPC_SESSION_FAKE_IGNORE_TERM_ROLE", hanging_role, 1);
    }
    sup = start_supervisor();
    {
        const char *roles[] = {"onboard", "rx", "view"};
        wait_for_children_started(roles, 3, 8000);
    }
    usleep(100000);
    begin = now_ms();
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    took = now_ms() - begin;
    unsetenv("OIPC_SESSION_FAKE_STOP_MS");
    sup_log = read_all(log_path);
    assert(sup_log != NULL);
    if (took >= 2900 || (strstr(sup_log, "signal=9") != NULL) != (hanging_role != NULL)) {
        fprintf(stderr, "stop took %lld ms\n%s", (long long)took, sup_log);
        abort();
    }
    free(sup_log);
}

int main(int argc, char **argv)
{
    alarm(180);
    assert(mkdtemp(g_root) != NULL);
    assert(argc >= 2);
    test_starts_children(argv[1]);
    test_onboard_without_adapter(argv[1]);
    test_unplug_stops(argv[1]);
    test_devnum_change(argv[1]);
    test_crash_backoff(argv[1]);
    test_uptime_resets_backoff(argv[1]);
    test_codec_restart(argv[1]);
    test_usb_width_fallback(argv[1]);
    test_missing_key(argv[1]);
    test_children_next_to_program(argv[1]);
    test_child_errors_in_log(argv[1]);
    test_stop_budget(argv[1], "2200", NULL);
    test_stop_budget(argv[1], "0", "view");
    {
        char cmd[OIPC_TEST_PATH + 32];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_root);
        (void)system(cmd);
    }
    printf("oipc_session_test: ok\n");
    return 0;
}