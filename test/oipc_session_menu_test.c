/* Config → child argv wiring for mod settings. SPDX-License-Identifier: AGPL-3.0-or-later */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "oipc_crypto.h"
#include "oipc_session.h"

#define OIPC_TEST_PATH 512

static char g_root[] = "/tmp/oipc_menu_XXXXXX";
static char g_case[OIPC_TEST_PATH];
static volatile sig_atomic_t g_cleanup_armed;

static void kill_running_supervisor(void);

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
    setenv("TG_RUN_ROOT", run, 1);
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
    setenv("OIPC_SESSION_SETTLE_MS", "100", 1);
    unsetenv("OIPC_SESSION_MIN_UPTIME_MS");
    unsetenv("OIPC_SESSION_RADIO_MIN_UPTIME_MS");
    unsetenv("OIPC_SESSION_FAKE_MODE_ROLE");
    unsetenv("OIPC_SESSION_SOURCE");
    unsetenv("OIPC_SESSION_CODEC");
    unsetenv("OIPC_SESSION_WIFI_CHANNEL");
    unsetenv("OIPC_SESSION_WIDTH_MHZ");
    unsetenv("OIPC_SESSION_ANTENNAS");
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
#ifdef __linux__
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        _exit(oipc_session_main(1, argv));
    }
    return pid;
}

static int run_toggle(void)
{
    pid_t pid = fork();
    int st = 0;
    char *argv[] = {(char *)"oipc_session", (char *)"toggle", NULL};

    assert(pid >= 0);
    if (pid == 0) {
        _exit(oipc_session_main(2, argv));
    }
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st));
    return WEXITSTATUS(st);
}

static pid_t read_state_supervisor_pid(void)
{
    char path[OIPC_TEST_PATH];
    FILE *f;
    long pid = 0;

    path_cat(path, sizeof path, g_case, "/run/openipc/session.state");
    f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    if (fscanf(f, "pid=%ld", &pid) != 1) {
        (void)fscanf(f, "%ld", &pid);
    }
    fclose(f);
    return (pid_t)pid;
}

/* Field 22 of /proc/PID/stat; our programs' names have no spaces. */
static unsigned long long start_time(pid_t pid)
{
    char path[64];
    unsigned long long start = 0;
    FILE *f;

    (void)snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    f = fopen(path, "r");
    assert(f != NULL);
    for (int i = 0; i < 21; i++) {
        assert(fscanf(f, "%*s") != EOF);
    }
    assert(fscanf(f, "%llu", &start) == 1);
    fclose(f);
    return start;
}

static void state_file_path(char *path, size_t cap)
{
    path_cat(path, cap, g_case, "/run/openipc/session.state");
}

static int hold_state_lock_pid(pid_t pid, int *lock_fd_out)
{
    char dir[OIPC_TEST_PATH];
    char path[OIPC_TEST_PATH];
    int fd;
    char msg[32];

    path_cat(dir, sizeof dir, g_case, "/run/openipc");
    assert(mkdir_tree(dir) == 0);
    state_file_path(path, sizeof path);
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    assert(fd >= 0);
    assert(flock(fd, LOCK_EX) == 0);
    assert(ftruncate(fd, 0) == 0);
    (void)snprintf(msg, sizeof msg, "pid=%d\n", (int)pid);
    assert(write(fd, msg, strlen(msg)) == (ssize_t)strlen(msg));
    *lock_fd_out = fd;
    return 0;
}

static void kill_running_supervisor(void)
{
    pid_t sup = read_state_supervisor_pid();
    int st;

    if (sup <= 0 || (kill(sup, 0) != 0 && errno == ESRCH)) {
        return;
    }
    kill(sup, SIGTERM);
    for (int i = 0; i < 100; i++) {
        pid_t r = waitpid(sup, &st, WNOHANG);

        if (r == sup || (kill(sup, 0) != 0 && errno == ESRCH)) {
            return;
        }
        usleep(20000);
    }
    kill(sup, SIGKILL);
    (void)waitpid(sup, &st, 0);
}

static void test_fatal_signal(int sig)
{
    if (g_cleanup_armed) {
        kill_running_supervisor();
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void test_usb_width_10_maps_to_20(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char usb_log_path[OIPC_TEST_PATH];
    char *usb_log;
    pid_t sup;

    case_begin("usb_w10");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=usb\nwidth_mhz=10\nchannel=36\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    sup = start_supervisor();
    wait_pid("usb", 8000);
    path_cat(usb_log_path, sizeof usb_log_path, g_case, "/run/child_usb.log");
    usb_log = read_all(usb_log_path);
    assert(usb_log != NULL);
    assert(strstr(usb_log, "--width 20") != NULL);
    free(usb_log);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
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
    write_config("source=usb\nchannel=149\nwidth_mhz=40\nlink_id=12345\n");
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

static void test_onboard_width(const char *fake_bin, const char *config, const char *want)
{
    char log_path[OIPC_TEST_PATH];
    char onb_log_path[OIPC_TEST_PATH];
    char *onb_log;
    pid_t sup;

    case_begin("onb_width");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config(config);

    sup = start_supervisor();
    wait_pid("onboard", 8000);
    path_cat(onb_log_path, sizeof onb_log_path, g_case, "/run/child_onboard.log");
    onb_log = read_all(onb_log_path);
    assert(onb_log != NULL);
    assert(strstr(onb_log, want) != NULL);
    free(onb_log);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

static void test_menu_toggle_start_stop(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char state_path[OIPC_TEST_PATH];
    pid_t sup;
    int usb_pid;
    int rx_pid;
    int64_t stop_begin;

    case_begin("toggle");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=usb\nchannel=36\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    assert(run_toggle() == 0);
    wait_pid("usb", 8000);
    wait_pid("rx", 8000);
    usb_pid = read_child_pid("usb");
    rx_pid = read_child_pid("rx");
    assert(usb_pid > 0 && rx_pid > 0);
    sup = read_state_supervisor_pid();
    assert(sup > 0 && kill(sup, 0) == 0);
    for (int i = 0; i < 10; i++) {
        usleep(30000);
        assert(kill(sup, 0) == 0);
        assert(kill(usb_pid, 0) == 0);
        assert(kill(rx_pid, 0) == 0);
    }

    state_file_path(state_path, sizeof state_path);
    stop_begin = now_ms();
    assert(run_toggle() == 0);
    assert(now_ms() - stop_begin < 2500);
    assert(access(state_path, F_OK) != 0);
    assert(pid_dead(usb_pid));
    assert(pid_dead(rx_pid));
    {
        int st = 0;
        pid_t r = waitpid(sup, &st, WNOHANG);

        if (r == 0) {
            assert(waitpid(sup, &st, 0) == sup);
        } else {
            assert(r == sup || (r < 0 && errno == ECHILD));
        }
    }
}

static void test_menu_supervisor_identity(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    pid_t decoy;
    pid_t sup;

    case_begin("sup_id");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=usb\nchannel=36\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    decoy = fork();
    assert(decoy >= 0);
    if (decoy == 0) {
        alarm(120);
        for (;;) {
            pause();
        }
    }
    assert(oipc_session_pid_is_supervisor(decoy) == 0);

    assert(run_toggle() == 0);
    wait_pid("usb", 8000);
    sup = read_state_supervisor_pid();
    assert(sup > 0);
    assert(oipc_session_pid_is_supervisor(sup) != 0);
    assert(oipc_session_pid_is_supervisor(decoy) == 0);

    kill(decoy, SIGKILL);
    assert(waitpid(decoy, NULL, 0) == decoy);
    assert(run_toggle() == 0);
}

static void test_menu_stale_pid_not_killed(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    pid_t decoy;
    int st;
    int lock_fd = -1;

    case_begin("stale_pid");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=usb\nchannel=36\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    decoy = fork();
    assert(decoy >= 0);
    if (decoy == 0) {
#ifdef __linux__
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        alarm(120);
        for (;;) {
            pause();
        }
    }

    hold_state_lock_pid(decoy, &lock_fd);
    assert(run_toggle() == 1);
    assert(kill(decoy, 0) == 0);
    (void)flock(lock_fd, LOCK_UN);
    close(lock_fd);

    kill(decoy, SIGTERM);
    assert(waitpid(decoy, &st, 0) == decoy);
}

static void test_radio_settings_restart(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char usb_root[OIPC_TEST_PATH];
    char usb_log_path[OIPC_TEST_PATH];
    pid_t sup;
    int first_usb;
    int second_usb;
    int first_rx;
    int second_rx;
    int64_t restart_begin;

    case_begin("radio_live");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_BACKOFF_BASE_MS", "6000", 1);
    setenv("OIPC_SESSION_BACKOFF_MAX_MS", "30000", 1);
    setenv("OIPC_SESSION_FAKE_IGNORE_TERM_ROLE", "usb", 1);
    write_config("source=usb\nchannel=36\nwidth_mhz=20\nlink_id=1\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    sup = start_supervisor();
    wait_pid("usb", 8000);
    wait_pid("rx", 8000);
    first_usb = read_child_pid("usb");
    first_rx = read_child_pid("rx");
    assert(first_usb > 0 && first_rx > 0);

    restart_begin = now_ms();
    write_config("source=usb\nchannel=149\nwidth_mhz=40\nlink_id=999\n");

    path_cat(usb_log_path, sizeof usb_log_path, g_case, "/run/child_usb.log");
    for (int i = 0; i < 200; i++) {
        second_usb = read_child_pid("usb");
        second_rx = read_child_pid("rx");
        if (second_usb > 0 && second_rx > 0 && second_usb != first_usb && second_rx != first_rx &&
            pid_dead(first_usb) && pid_dead(first_rx)) {
            char rx_log_path[OIPC_TEST_PATH];
            char *usb_log;
            char *rx_log;

            path_cat(rx_log_path, sizeof rx_log_path, g_case, "/run/child_rx.log");
            usb_log = read_all(usb_log_path);
            rx_log = read_all(rx_log_path);
            if (usb_log != NULL && rx_log != NULL && strstr(usb_log, "--wifi-channel 149") != NULL &&
                strstr(usb_log, "--width 40") != NULL && strstr(rx_log, "-i 999") != NULL) {
                free(usb_log);
                free(rx_log);
                break;
            }
            free(usb_log);
            free(rx_log);
        }
        if (i == 199) {
            assert(0 && "expected radio/rx restart with new settings");
        }
        usleep(25000);
    }
    assert(now_ms() - restart_begin < 4000);

    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
    {
        char *sup_log = read_all(log_path);
        assert(sup_log != NULL && strstr(sup_log, "radio settings changed") != NULL);
        free(sup_log);
    }
}

/* The next run of a child is another process, with this in its arguments. */
static void wait_new_child(const char *role, const char *log_name, const char *args, int *pid)
{
    char path[OIPC_TEST_PATH];

    path_cat(path, sizeof path, g_case, log_name);
    for (int i = 0; i < 400; i++) {
        const int now = read_child_pid(role);
        char *log = now > 0 && now != *pid ? read_all(path) : NULL;
        const char *last = log;     /* the log keeps the runs before it */
        int there;

        for (const char *at = log; at != NULL && (at = strstr(at, "argv:")) != NULL; at++) {
            last = at;
        }
        there = last != NULL && strstr(last, args) != NULL;
        free(log);
        if (there) {
            *pid = now;
            return;
        }
        usleep(25000);
    }
    fprintf(stderr, "no new %s with %s\n", role, args);
    assert(0 && "expected a restart with the new setting");
}

/* Four antennas, one, and four again by the menu's setting: the radio program and oipc_rx start anew each time, and the
 * viewer stays. */
static void test_antennas_restart(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    int radio = 0;
    int rx = 0;
    int view;
    pid_t sup;

    case_begin("antennas");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=onboard\n");
    sup = start_supervisor();
    wait_new_child("onboard", "/run/child_onboard.log", "--antennas 4", &radio);
    wait_new_child("rx", "/run/child_rx.log", "-i ", &rx);
    wait_pid("view", 8000);
    view = read_child_pid("view");
    write_config("source=onboard\nantennas=1\n");
    wait_new_child("onboard", "/run/child_onboard.log", "--antennas 1", &radio);
    wait_new_child("rx", "/run/child_rx.log", "-i ", &rx);
    write_config("source=onboard\nantennas=4\n");
    wait_new_child("onboard", "/run/child_onboard.log", "--antennas 4", &radio);
    wait_new_child("rx", "/run/child_rx.log", "-i ", &rx);
    assert(read_child_pid("view") == view);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

/* The display's two settings: the viewer starts anew with them, radio and oipc_rx stay. Without them its arguments are what they
 * always were. */
static void test_display_restart(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char view_log[OIPC_TEST_PATH];
    char *log;
    int radio = 0;
    int view = 0;
    pid_t sup;

    case_begin("display");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    path_cat(view_log, sizeof view_log, g_case, "/run/child_view.log");
    env_common(fake_bin, log_path);
    write_config("source=onboard\n");
    sup = start_supervisor();
    wait_new_child("onboard", "/run/child_onboard.log", "--antennas 4", &radio);
    wait_new_child("view", "/run/child_view.log", "-c auto", &view);
    log = read_all(view_log);
    assert(log != NULL && strstr(log, "-l") == NULL && strstr(log, "-d") == NULL);
    free(log);
    write_config("source=onboard\npanel_lock=on\n");
    wait_new_child("view", "/run/child_view.log", "-c auto -l", &view);
    write_config("source=onboard\npanel_lock=on\nstrip_form=direct\n");
    wait_new_child("view", "/run/child_view.log", "-c auto -l -d", &view);
    write_config("source=onboard\nstrip_form=direct\n");
    wait_new_child("view", "/run/child_view.log", "-c auto -d", &view);
    assert(read_child_pid("onboard") == radio);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

/* How often `needle` is in a file of this case. */
static int count_in(const char *name, const char *needle)
{
    char path[OIPC_TEST_PATH];
    char *text;
    int n = 0;

    path_cat(path, sizeof path, g_case, name);
    text = read_all(path);
    for (const char *at = text; at != NULL && (at = strstr(at, needle)) != NULL; at++) {
        n++;
    }
    free(text);
    return n;
}

static int radio_starts(void)
{
    return count_in("/run/child_onboard.log", "argv:");
}

static void wait_count(const char *name, const char *needle, int want)
{
    for (int i = 0; i < 500; i++) {
        if (count_in(name, needle) >= want) {
            return;
        }
        usleep(20000);
    }
    fprintf(stderr, "%s: %d times \"%s\" instead of %d\n", name, count_in(name, needle), needle, want);
    assert(0 && "timeout");
}

#define STATE "/run/openipc/session.state"
#define GAVE_UP "failed 5 times in a row"

/* The internal radio's program ends with this code after ms; everything else runs. */
static void failing_radio(const char *fake_bin, const char *name, const char *code, const char *ms)
{
    char log_path[OIPC_TEST_PATH];

    case_begin(name);
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_FAKE_MODE", "exit_after_ms", 1);
    setenv("OIPC_SESSION_FAKE_MODE_ROLE", "onboard", 1);
    setenv("OIPC_SESSION_FAKE_EXIT", code, 1);
    setenv("OIPC_SESSION_FAKE_EXIT_AFTER_MS", ms, 1);
    setenv("OIPC_SESSION_BACKOFF_BASE_MS", "20", 1);
    setenv("OIPC_SESSION_BACKOFF_MAX_MS", "30000", 1);
    setenv("OIPC_SESSION_MIN_UPTIME_MS", "100", 1);
    write_config("source=onboard\n");
}

/* Five loads with longer and longer pauses, then none until the user changes something. The rest of the session stays. */
static void test_loads_stop(const char *fake_bin)
{
    char path[OIPC_TEST_PATH];
    char *log;
    long long last = 0;
    int n = 0;
    int rx;
    int view;

    failing_radio(fake_bin, "loads", "1", "150");
    assert(run_toggle() == 0);
    wait_count("/run/sup.log", GAVE_UP, 1);
    wait_count(STATE, "value=Radio stopped\n", 1);
    rx = read_child_pid("rx");
    view = read_child_pid("view");
    assert(!pid_dead(rx) && !pid_dead(view));
    usleep(1500000); /* the next pause would be 640 ms */
    assert(radio_starts() == 5);
    assert(read_child_pid("rx") == rx && read_child_pid("view") == view && !pid_dead(rx) && !pid_dead(view));

    path_cat(path, sizeof path, g_case, "/run/sup.log");
    log = read_all(path);
    assert(log != NULL);
    for (const char *line = log; line != NULL; line = strchr(line, '\n'), line = line != NULL ? line + 1 : NULL) {
        long long at;
        char what[32] = "";

        if (sscanf(line, "[%lld] start %31s", &at, what) != 2 || strcmp(what, "oipc_onboard") != 0) {
            continue;
        }
        if (n > 0) {
            assert(at - last >= 140 + (20 << n)); /* the end is seen a moment early at worst */
        }
        last = at;
        n++;
    }
    free(log);
    assert(n == 5);

    path_cat(path, sizeof path, g_case, "/data/gs.key");
    write_key(path);
    wait_count("/run/sup.log", GAVE_UP, 2);
    assert(radio_starts() == 10);
    write_config("source=onboard\nchannel=165\n");
    wait_count("/run/sup.log", GAVE_UP, 3);
    assert(radio_starts() == 15);
    write_config("source=onboard\nchannel=165\ncodec=h264\n");
    wait_count("/run/sup.log", GAVE_UP, 4);
    assert(radio_starts() == 20);
    assert(run_toggle() == 0);
}

/* Failures with a long flight between them do not add up. */
static void test_loads_far_apart(const char *fake_bin)
{
    failing_radio(fake_bin, "far_apart", "1", "150");
    setenv("OIPC_SESSION_RADIO_MIN_UPTIME_MS", "100", 1);
    assert(run_toggle() == 0);
    wait_count("/run/child_onboard.log", "argv:", 8);
    assert(count_in("/run/sup.log", GAVE_UP) == 0);
    assert(run_toggle() == 0);
}

/* The radio was not touched, because an aircraft is armed for example: that ends without the user doing anything here. */
static void test_refusals_go_on(const char *fake_bin)
{
    failing_radio(fake_bin, "refused", "3", "0");
    setenv("OIPC_SESSION_BACKOFF_MAX_MS", "100", 1);
    assert(run_toggle() == 0);
    wait_count("/run/child_onboard.log", "argv:", 8);
    assert(count_in("/run/sup.log", GAVE_UP) == 0);
    wait_count(STATE, "value=Radio waits\n", 1);
    assert(run_toggle() == 0);
}

/* The toggle's file also says how the session is; the pid stays its first line and nothing of a longer text is left. */
static void test_state_file(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    char key_path[OIPC_TEST_PATH];
    char pid_line[32];
    char start_line[48];
    pid_t sup;

    case_begin("state");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    write_config("source=onboard\n");
    path_cat(key_path, sizeof key_path, g_case, "/data/gs.key");
    assert(run_toggle() == 0);
    wait_count(STATE, "tone=green\nvalue=On\ndetail=Internal radio, channel 161, 20 MHz\n", 1);
    sup = read_state_supervisor_pid();
    (void)snprintf(pid_line, sizeof pid_line, "pid=%d\n", (int)sup);
    assert(unlink(key_path) == 0);
    wait_count(STATE, "tone=amber\nvalue=No key\n", 1);
    write_key(key_path);
    wait_count(STATE, "value=On\n", 1);
    usleep(100000);
    /* Who writes it: the pid, and when that process started, as another may have the pid after a power cut. */
    (void)snprintf(start_line, sizeof start_line, "\nstart=%llu\n", start_time(sup));
    assert(count_in(STATE, "\n") == 5 && count_in(STATE, pid_line) == 1 && read_state_supervisor_pid() == sup);
    assert(count_in(STATE, start_line) == 1);
    write_config("source=usb\n");
    wait_count(STATE, "value=No adapter\n", 1);
    assert(run_toggle() == 0);
}

/* The menu saves every step on the way to a channel: one restart, once it stays, and none for going back. */
static void test_settings_settle(const char *fake_bin)
{
    char log_path[OIPC_TEST_PATH];
    int radio = 0;
    int rx = 0;
    int64_t changed;
    pid_t sup;

    case_begin("settle");
    path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
    env_common(fake_bin, log_path);
    setenv("OIPC_SESSION_SETTLE_MS", "800", 1);
    write_config("source=onboard\nchannel=161\n");
    sup = start_supervisor();
    wait_new_child("onboard", "/run/child_onboard.log", "--wifi-channel 161", &radio);
    wait_new_child("rx", "/run/child_rx.log", "-i ", &rx);
    write_config("source=onboard\nchannel=149\n");
    usleep(200000);
    write_config("source=onboard\nchannel=153\n");
    usleep(200000);
    changed = now_ms();
    write_config("source=onboard\nchannel=157\n");
    wait_new_child("onboard", "/run/child_onboard.log", "--wifi-channel 157", &radio);
    assert(now_ms() - changed >= 700);
    wait_new_child("rx", "/run/child_rx.log", "-i ", &rx);
    assert(radio_starts() == 2);
    write_config("source=onboard\nchannel=165\n");
    usleep(200000);
    write_config("source=onboard\nchannel=157\n");
    usleep(1500000);
    assert(radio_starts() == 2 && read_child_pid("rx") == rx);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

/* A setting that changes nothing for the program that runs does not restart it. */
static void test_settings_without_effect(const char *fake_bin)
{
    static const char *const cases[][3] = {
        {"onboard", "source=onboard\nwidth_mhz=10\nantennas=4\n", "source=onboard\nwidth_mhz=40\nantennas=1\n"},
        {"usb", "source=usb\nwidth_mhz=20\nantennas=4\n", "source=usb\nwidth_mhz=10\nantennas=1\n"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char log_path[OIPC_TEST_PATH];
        char usb_root[OIPC_TEST_PATH];
        int radio;
        pid_t sup;

        case_begin("no_effect");
        path_cat(log_path, sizeof log_path, g_case, "/run/sup.log");
        env_common(fake_bin, log_path);
        path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
        setup_sysfs(usb_root);
        write_config(cases[i][1]);
        sup = start_supervisor();
        wait_pid(cases[i][0], 8000);
        radio = read_child_pid(cases[i][0]);
        write_config(cases[i][2]);
        usleep(800000);
        assert(read_child_pid(cases[i][0]) == radio && !pid_dead(radio));
        assert(count_in("/run/sup.log", "radio settings changed") == 0);
        kill(sup, SIGTERM);
        assert(waitpid(sup, NULL, 0) == sup);
    }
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
    write_config("source=usb\nchannel=12\n");
    path_cat(usb_root, sizeof usb_root, g_case, "/sys/bus/usb/devices");
    setup_sysfs(usb_root);

    sup = start_supervisor();
    wait_pid("usb", 8000);
    path_cat(usb_log_path, sizeof usb_log_path, g_case, "/run/child_usb.log");
    usb_log = read_all(usb_log_path);
    assert(usb_log != NULL);
    assert(strstr(usb_log, "--wifi-channel 161") != NULL);
    free(usb_log);
    kill(sup, SIGTERM);
    assert(waitpid(sup, NULL, 0) == sup);
}

int main(int argc, char **argv)
{
    alarm(180);
    assert(mkdtemp(g_root) != NULL);
    assert(argc >= 2);
    signal(SIGABRT, test_fatal_signal);
    signal(SIGALRM, test_fatal_signal);
    g_cleanup_armed = 1;
    test_usb_width_10_maps_to_20(argv[1]);
    test_usb_channel_and_link(argv[1]);
    test_onboard_width(argv[1], "source=onboard\nwidth_mhz=40\nchannel=36\n", "--width 10");
    test_onboard_width(argv[1], "width_mhz=40\n", "--width 10"); /* the source nobody chose */
    test_onboard_width(argv[1], "channel=149\n", "--width 20"); /* the width nobody chose */
    test_onboard_width(argv[1], "source=onboard\nwidth_mhz=10\n", "--width 10");
    test_onboard_width(argv[1], "source=onboard\nwidth_mhz=20\n", "--width 20");
    test_menu_toggle_start_stop(argv[1]);
    test_menu_supervisor_identity(argv[1]);
    test_menu_stale_pid_not_killed(argv[1]);
    test_radio_settings_restart(argv[1]);
    test_antennas_restart(argv[1]);
    test_display_restart(argv[1]);
    test_loads_stop(argv[1]);
    test_loads_far_apart(argv[1]);
    test_refusals_go_on(argv[1]);
    test_state_file(argv[1]);
    test_settings_settle(argv[1]);
    test_settings_without_effect(argv[1]);
    test_invalid_channel_default(argv[1]);
    {
        char cmd[OIPC_TEST_PATH + 32];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", g_root);
        (void)system(cmd);
    }
    printf("oipc_session_menu_test: ok\n");
    return 0;
}