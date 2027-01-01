/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oipc_session.h"

#include "oipc_crypto.h"
#include "oipc_settings.h"
#include "oipc_wire.h"
#include "tg_contract.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/file.h>

#define OIPC_SESSION_KEY_NAME "gs.key"
#define OIPC_SESSION_LOG_NAME "openipc.log"
#define OIPC_SESSION_LOG_MAX_DEFAULT (512 * 1024)
/* tinkerglass sends SIGTERM to every program of a mod and SIGKILL 3 s later. Within that the radio must be given back
 * and the decoder closed (up to about 1.5 s), then the session ends; the toggle waits a little longer than the session.
 * All of it is measured with the clock: on a busy processor a 10 ms sleep takes much longer. */
#define OIPC_SESSION_CHILD_STOP_MS 2500
#define OIPC_SESSION_VIEW_STOP_MS 1700
#define OIPC_SESSION_TOGGLE_STOP_MS 2900
#define OIPC_SESSION_AGG_PORT_DEFAULT 5602
#define OIPC_SESSION_CLIENT_PORT_DEFAULT 5600
#define OIPC_SESSION_RADIO_PORT_DEFAULT 0u
#define OIPC_SESSION_STATE_REL "openipc/session.state"

#define OIPC_VID_DEFAULT 0x0bdau
#define OIPC_PID_DEFAULT 0xa81au
#define OIPC_SESSION_CONFIG_MAX 4096

/* A load of the internal radio may take 120 s and resets it. One that ended sooner than this was no success, and after so
 * many of them in a row the radio stays with DJI. */
#define OIPC_SESSION_RADIO_MIN_UPTIME_MS 150000
#define OIPC_SESSION_RADIO_LOADS 5
/* The menu saves every step on the way to a channel, and each restart of the internal radio costs a restore and a load. */
#define OIPC_SESSION_SETTLE_MS 2000

typedef struct {
    uint64_t poll_loops;
    uint64_t adapter_present;
    uint64_t adapter_gone;
    uint64_t usb_starts;
    uint64_t usb_exits;
    uint64_t onboard_starts;
    uint64_t onboard_exits;
    uint64_t rx_starts;
    uint64_t rx_exits;
    uint64_t view_starts;
    uint64_t view_exits;
    uint64_t key_missing;
    uint64_t restarts_after_backoff;
} oipc_session_counters;

typedef enum {
    OIPC_CHILD_RADIO = 0,
    OIPC_CHILD_RX = 1,
    OIPC_CHILD_VIEW = 2
} oipc_session_child_kind;

/* What a radio program and oipc_rx are started with, as far as it matters to them. */
typedef struct {
    int channel;
    int width_mhz;
    int antennas;
    uint32_t link_id;
} oipc_session_radio;

typedef struct {
    pid_t radio_pid;
    pid_t rx_pid;
    pid_t view_pid;
    int radio_failures;
    int radio_loads_failed; /* of the internal radio, in a row */
    int radio_refused;      /* the internal radio's program last ended without having touched the radio */
    int rx_failures;
    int view_failures;
    int64_t radio_backoff_until_ms;
    int64_t rx_backoff_until_ms;
    int64_t view_backoff_until_ms;
    int64_t radio_spawn_ms;
    int64_t rx_spawn_ms;
    int64_t view_spawn_ms;
    char adapter_id[64];
    char device_path[128];
    char key_path[PATH_MAX];
    char codec[8];
    oipc_settings_source source;
    oipc_settings_source radio_source;
    int channel;
    int width_mhz;
    int antennas;
    uint32_t link_id;
    int panel_lock;
    int strips_direct;
    int have_key;
} oipc_session_children;

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void install_stop_handlers(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
}

static int64_t mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static int env_ms(const char *name, int fallback, int min_ms)
{
    const char *v = getenv(name);
    char *end = NULL;
    long x;

    if (v == NULL || *v == '\0') {
        return fallback;
    }
    x = strtol(v, &end, 10);
    if (end == v || *end != '\0' || x < min_ms) {
        return fallback;
    }
    return (int)x;
}

static const char *env_str(const char *name, const char *fallback)
{
    const char *v = getenv(name);

    return (v != NULL && *v != '\0') ? v : fallback;
}

static int run_dir_path(char *out, size_t cap, const char *leaf)
{
    const char *dir = getenv("TG_RUN_DIR");

    if (dir == NULL || *dir == '\0') {
        const char *id = getenv("TG_MOD_ID");
        if (id == NULL || *id == '\0') {
            id = "openipc";
        }
        return snprintf(out, cap, "%s/%s/%s", TG_PATH_RUN, id, leaf) > 0 ? 0 : -1;
    }
    return snprintf(out, cap, "%s/%s", dir, leaf) > 0 ? 0 : -1;
}

static int mod_data_path(char *out, size_t cap, const char *leaf)
{
    const char *dir = getenv("TG_DATA_DIR");

    if (dir == NULL || *dir == '\0') {
        const char *id = getenv("TG_MOD_ID");
        if (id == NULL || *id == '\0') {
            id = "openipc";
        }
        return snprintf(out, cap, "%s/%s/%s", TG_PATH_DATA, id, leaf) > 0 ? 0 : -1;
    }
    return snprintf(out, cap, "%s/%s", dir, leaf) > 0 ? 0 : -1;
}

static int mod_config_path(char *out, size_t cap)
{
    const char *env = getenv("TG_CONFIG_FILE");
    const char *id;

    if (env != NULL && *env != '\0') {
        return snprintf(out, cap, "%s", env) > 0 ? 0 : -1;
    }
    id = getenv("TG_MOD_ID");
    if (id == NULL || *id == '\0') {
        id = "openipc";
    }
    return snprintf(out, cap, "%s/%s.conf", TG_PATH_CONFIG, id) > 0 ? 0 : -1;
}

static int load_config_text(char *text, size_t cap)
{
    char path[PATH_MAX];
    ssize_t n;
    int fd;

    if (text == NULL || cap == 0) {
        return -1;
    }
    text[0] = '\0';
    if (mod_config_path(path, sizeof path) != 0) {
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? 0 : -1;
    }
    n = read(fd, text, cap - 1u);
    close(fd);
    if (n < 0) {
        return -1;
    }
    text[n] = '\0';
    return 0;
}

static void read_session_settings(oipc_session_children *ch, oipc_settings *cfg)
{
    char text[OIPC_SESSION_CONFIG_MAX];
    oipc_settings_env env = {
        .source = getenv("OIPC_SESSION_SOURCE"),
        .codec = getenv("OIPC_SESSION_CODEC"),
        .channel = getenv("OIPC_SESSION_WIFI_CHANNEL"),
        .width_mhz = getenv("OIPC_SESSION_WIDTH_MHZ"),
        .antennas = getenv("OIPC_SESSION_ANTENNAS"),
        .link_id = getenv("OIPC_SESSION_LINK_ID"),
        .panel_lock = getenv("OIPC_SESSION_PANEL_LOCK"),
        .strip_form = getenv("OIPC_SESSION_STRIP_FORM"),
    };

    if (load_config_text(text, sizeof text) != 0) {
        text[0] = '\0';
    }
    oipc_settings_load(cfg, text, &env);
    ch->source = cfg->source;
    ch->channel = cfg->channel;
    ch->width_mhz = cfg->width_mhz;
    ch->antennas = cfg->antennas;
    ch->link_id = cfg->link_id;
    ch->panel_lock = cfg->panel_lock;
    ch->strips_direct = cfg->strips_direct;
    (void)snprintf(ch->codec, sizeof ch->codec, "%s", cfg->codec);
}

static oipc_session_radio radio_settings(const oipc_session_children *ch)
{
    oipc_session_radio r = {
        .channel = ch->channel,
        .width_mhz = oipc_settings_radio_width_mhz(ch->source, ch->width_mhz),
        .antennas = OIPC_SETTINGS_ANTENNAS_DEFAULT,
        .link_id = ch->link_id,
    };

    if (ch->source == OIPC_SETTINGS_SRC_ONBOARD && r.width_mhz == 20) {
        r.antennas = ch->antennas;
    }
    return r;
}

static int same_radio(const oipc_session_radio *a, const oipc_session_radio *b)
{
    return a->channel == b->channel && a->width_mhz == b->width_mhz && a->antennas == b->antennas &&
           a->link_id == b->link_id;
}

static int session_loop(void);

static int g_state_lock_fd = -1;

static int mkdir_one(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST) {
        return 0;
    }
    return -1;
}

static int ensure_parent_dir(const char *file_path)
{
    char buf[PATH_MAX];
    size_t len;
    char *slash;

    if (snprintf(buf, sizeof buf, "%s", file_path) <= 0) {
        return -1;
    }
    slash = strrchr(buf, '/');
    if (slash == NULL || slash == buf) {
        return 0;
    }
    *slash = '\0';
    len = strlen(buf);
    for (size_t i = 1; i < len; i++) {
        if (buf[i] != '/') {
            continue;
        }
        buf[i] = '\0';
        if (mkdir_one(buf) != 0) {
            return -1;
        }
        buf[i] = '/';
    }
    return mkdir_one(buf);
}

#ifdef __linux__
static int pid_comm_is_oipc_session(pid_t pid)
{
    char proc_path[64];
    char comm[32];
    FILE *f;

    if (snprintf(proc_path, sizeof proc_path, "/proc/%d/comm", (int)pid) <= 0) {
        return 0;
    }
    f = fopen(proc_path, "r");
    if (f == NULL) {
        return 0;
    }
    if (fgets(comm, sizeof comm, f) == NULL) {
        fclose(f);
        return 0;
    }
    fclose(f);
    return strcmp(comm, "oipc_session\n") == 0;
}

static int pid_is_session_supervisor(pid_t pid)
{
    char proc_path[64];
    char buf[512];
    ssize_t n;
    int fd;

    if (pid <= 0) {
        return 0;
    }
    if (pid_comm_is_oipc_session(pid)) {
        return 1;
    }
    if (snprintf(proc_path, sizeof proc_path, "/proc/%d/cmdline", (int)pid) <= 0) {
        return 0;
    }
    fd = open(proc_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof buf - 1u);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    {
        ssize_t arg0_len = 0;
        const char *base = buf;

        while (arg0_len < n && buf[arg0_len] != '\0') {
            arg0_len++;
        }
        for (ssize_t i = 0; i < arg0_len; i++) {
            if (buf[i] == '/') {
                base = &buf[i + 1];
            }
        }
        return strcmp(base, "oipc_session") == 0;
    }
}
#else
static int pid_is_session_supervisor(pid_t pid)
{
    (void)pid;
    return 0;
}
#endif

#ifdef OIPC_SESSION_TEST_BUILD
int oipc_session_pid_is_supervisor(pid_t pid)
{
    return pid_is_session_supervisor(pid);
}
#endif

static void release_state_lock(const char *path)
{
    (void)path;
    if (g_state_lock_fd >= 0) {
        (void)flock(g_state_lock_fd, LOCK_UN);
        close(g_state_lock_fd);
        g_state_lock_fd = -1;
    }
}

static int state_file_path(char *out, size_t cap)
{
    const char *root = getenv("TG_RUN_ROOT");
    const char *rel = getenv("OIPC_SESSION_STATE_REL");

    if (rel == NULL || *rel == '\0') {
        rel = OIPC_SESSION_STATE_REL;
    }
    if (root == NULL || *root == '\0') {
        root = TG_PATH_RUN;
    }
    return snprintf(out, cap, "%s/%s", root, rel) > 0 ? 0 : -1;
}

static pid_t read_state_pid(const char *path)
{
    FILE *f;
    long pid = 0;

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

/* The first lines of the state file: who writes it. With the start time, another process that gets the same pid after a power
 * cut is not taken for this one: the file is on flash and is still there then. */
static int state_self(char *out, size_t cap)
{
    char stat[512];
    const char *p = NULL;
    unsigned long long start = 0;
    size_t n = 0;
    FILE *f = fopen("/proc/self/stat", "r");

    if (f != NULL) {
        n = fread(stat, 1, sizeof stat - 1u, f);
        fclose(f);
    }
    stat[n] = '\0';
    p = strrchr(stat, ')'); /* the name before it may have spaces */
    for (int field = 2; p != NULL && field < 22; field++) {
        p = strchr(p, ' ');
        if (p != NULL) {
            p++;
        }
    }
    if (p != NULL) {
        start = strtoull(p, NULL, 10);
    }
    return start == 0 ? snprintf(out, cap, "pid=%d\n", (int)getpid())
                      : snprintf(out, cap, "pid=%d\nstart=%llu\n", (int)getpid(), start);
}

static void remove_state_file(const char *path)
{
    (void)unlink(path);
}

static int pid_running(pid_t pid)
{
    if (pid <= 0 || kill(pid, 0) != 0) {
        return 0;
    }
#ifdef __linux__
    {
        char proc_path[64];
        char state = 0;
        FILE *f;

        if (snprintf(proc_path, sizeof proc_path, "/proc/%d/stat", (int)pid) > 0) {
            f = fopen(proc_path, "r");
            if (f != NULL) {
                if (fscanf(f, "%*d %*s %c", &state) == 1 && state == 'Z') {
                    fclose(f);
                    return 0;
                }
                fclose(f);
            }
        }
    }
#endif
    return 1;
}

static int session_toggle(void)
{
    char state_path[PATH_MAX];
    pid_t old_pid = 0;

    if (state_file_path(state_path, sizeof state_path) != 0) {
        return 1;
    }
    {
        int sfd = open(state_path, O_RDWR | O_CLOEXEC);
        int stop_running = 0;
        pid_t listed_pid = 0;

        if (access(state_path, F_OK) == 0) {
            listed_pid = read_state_pid(state_path);
        }
        if (listed_pid > 0 && pid_running(listed_pid) && pid_is_session_supervisor(listed_pid)) {
            stop_running = 1;
            old_pid = listed_pid;
        }

        if (sfd >= 0) {
            if (flock(sfd, LOCK_EX | LOCK_NB) != 0) {
                if (errno == EWOULDBLOCK) {
                    stop_running = 1;
                    if (old_pid <= 0) {
                        old_pid = read_state_pid(state_path);
                    }
                } else {
                    close(sfd);
                    sfd = -1;
                }
            } else if (!stop_running) {
                (void)flock(sfd, LOCK_UN);
                close(sfd);
                remove_state_file(state_path);
                sfd = -1;
            }
        }
        if (stop_running) {
            int may_kill = 0;

            if (old_pid <= 0) {
                old_pid = read_state_pid(state_path);
            }
            if (pid_running(old_pid)) {
                may_kill = pid_is_session_supervisor(old_pid);
            }
            if (may_kill) {
                const int stop_wait_ms = env_ms("OIPC_SESSION_TOGGLE_STOP_MS", OIPC_SESSION_TOGGLE_STOP_MS, 100);

                const int64_t deadline = mono_ms() + stop_wait_ms;

                kill(old_pid, SIGTERM);
                while (mono_ms() < deadline) {
                    if (waitpid(old_pid, NULL, WNOHANG) == old_pid) {
                        break;
                    }
                    if (!pid_running(old_pid)) {
                        (void)waitpid(old_pid, NULL, WNOHANG);
                        break;
                    }
                    usleep(10000);
                }
                if (waitpid(old_pid, NULL, WNOHANG) != old_pid && pid_running(old_pid)) {
                    kill(old_pid, SIGKILL);
                    for (int waited = 0; waited < 200; waited += 10) {
                        if (waitpid(old_pid, NULL, WNOHANG) == old_pid) {
                            break;
                        }
                        usleep(10000);
                    }
                }
            }
            if (!may_kill) {
                if (sfd >= 0) {
                    close(sfd);
                }
                return 1;
            }
            if (sfd >= 0) {
                (void)flock(sfd, LOCK_UN);
            }
            for (int i = 0; i < 40; i++) {
                int tfd = open(state_path, O_RDWR | O_CLOEXEC);

                if (tfd >= 0 && flock(tfd, LOCK_EX | LOCK_NB) == 0) {
                    (void)flock(tfd, LOCK_UN);
                    close(tfd);
                    remove_state_file(state_path);
                    break;
                }
                if (tfd >= 0) {
                    close(tfd);
                }
                usleep(25000);
            }
            if (sfd >= 0) {
                close(sfd);
            }
            return 0;
        }
        if (sfd >= 0) {
            close(sfd);
        }
    }

    {
        int ready_pipe[2] = {-1, -1};
        pid_t child;

        if (pipe(ready_pipe) != 0) {
            return 1;
        }
        child = fork();
        if (child < 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
            return 1;
        }
        if (child > 0) {
            char ready = 0;

            close(ready_pipe[1]);
            for (int i = 0; i < 500; i++) {
                ssize_t n = read(ready_pipe[0], &ready, 1);

                if (n == 1) {
                    break;
                }
                if (n < 0 && errno != EINTR) {
                    break;
                }
                usleep(10000);
            }
            close(ready_pipe[0]);
            if (ready != 1) {
                kill(child, SIGKILL);
                (void)waitpid(child, NULL, 0);
                return 1;
            }
            return 0; /* the child wrote its pid before it said ready */
        }
        close(ready_pipe[0]);
        if (setsid() < 0) {
            close(ready_pipe[1]);
            _exit(1);
        }
#ifdef __linux__
        (void)prctl(PR_SET_NAME, "oipc_session", 0, 0, 0);
#endif
        install_stop_handlers();
        {
            int nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);

            if (nullfd >= 0) {
                (void)dup2(nullfd, STDIN_FILENO);
                (void)dup2(nullfd, STDOUT_FILENO);
                (void)dup2(nullfd, STDERR_FILENO);
                if (nullfd > STDERR_FILENO) {
                    close(nullfd);
                }
            }
        }
        {
            char msg[64];
            int lfd;
            char ready = 1;

            if (ensure_parent_dir(state_path) != 0) {
                close(ready_pipe[1]);
                _exit(1);
            }
            lfd = open(state_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            if (lfd < 0) {
                close(ready_pipe[1]);
                _exit(1);
            }
            if (flock(lfd, LOCK_EX) != 0) {
                close(lfd);
                close(ready_pipe[1]);
                _exit(1);
            }
            g_state_lock_fd = lfd;
            (void)state_self(msg, sizeof msg);
            if (ftruncate(lfd, 0) != 0) {
                release_state_lock(state_path);
                close(ready_pipe[1]);
                _exit(1);
            }
            if (write(lfd, msg, strlen(msg)) < 0) {
                release_state_lock(state_path);
                close(ready_pipe[1]);
                _exit(1);
            }
            if (write(ready_pipe[1], &ready, 1) != 1) {
                release_state_lock(state_path);
                close(ready_pipe[1]);
                _exit(1);
            }
            close(ready_pipe[1]);
        }
        _exit(session_loop());
    }
}

static int read_sysfs_token(const char *path, char *out, size_t cap)
{
    ssize_t n;
    int fd;

    if (cap == 0) {
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    n = read(fd, out, cap - 1u);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return 0;
}

static int parse_hex16(const char *s, uint16_t *out)
{
    char *end = NULL;
    unsigned long v;

    if (s == NULL || *s == '\0') {
        return -1;
    }
    v = strtoul(s, &end, 16);
    if (end == s || *end != '\0' || v > 0xfffful) {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

static int adapter_match_dir(const char *usb_root, const char *name, char *device_path, size_t dev_cap,
                             char *adapter_id, size_t id_cap)
{
    char path[PATH_MAX];
    char vendor[16];
    char product[16];
    char busnum[16];
    char devnum[16];
    uint16_t vid;
    uint16_t pid;
    const char *nodes = env_str("OIPC_USB_NODES", TG_PATH_USB_NODES);

    if (snprintf(path, sizeof path, "%s/%s/idVendor", usb_root, name) >= (int)sizeof path) {
        return -1;
    }
    if (read_sysfs_token(path, vendor, sizeof vendor) != 0) {
        return -1;
    }
    if (snprintf(path, sizeof path, "%s/%s/idProduct", usb_root, name) >= (int)sizeof path) {
        return -1;
    }
    if (read_sysfs_token(path, product, sizeof product) != 0) {
        return -1;
    }
    if (parse_hex16(vendor, &vid) != 0 || parse_hex16(product, &pid) != 0) {
        return -1;
    }
    if (vid != OIPC_VID_DEFAULT || pid != OIPC_PID_DEFAULT) {
        return -1;
    }

    if (snprintf(path, sizeof path, "%s/%s/busnum", usb_root, name) >= (int)sizeof path) {
        return -1;
    }
    if (read_sysfs_token(path, busnum, sizeof busnum) != 0) {
        return -1;
    }
    if (snprintf(path, sizeof path, "%s/%s/devnum", usb_root, name) >= (int)sizeof path) {
        return -1;
    }
    if (read_sysfs_token(path, devnum, sizeof devnum) != 0) {
        return -1;
    }
    if (snprintf(device_path, dev_cap, "%s/%03u/%03u", nodes, (unsigned)atoi(busnum), (unsigned)atoi(devnum)) >=
        (int)dev_cap) {
        return -1;
    }
    if (snprintf(adapter_id, id_cap, "%s", name) >= (int)id_cap) {
        return -1;
    }
    return 0;
}

static int find_adapter(char *device_path, size_t dev_cap, char *adapter_id, size_t id_cap)
{
    const char *usb_root = env_str("OIPC_USB_DEVICES", TG_PATH_USB_SYSFS);
    DIR *dir;
    struct dirent *ent;
    char best_dev[128];
    char best_id[64];
    int found = 0;

    dir = opendir(usb_root);
    if (dir == NULL) {
        return -1;
    }
    best_dev[0] = '\0';
    best_id[0] = '\0';
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (adapter_match_dir(usb_root, ent->d_name, device_path, dev_cap, adapter_id, id_cap) == 0) {
            if (!found || strcmp(ent->d_name, best_id) < 0) {
                (void)snprintf(best_dev, sizeof best_dev, "%s", device_path);
                (void)snprintf(best_id, sizeof best_id, "%s", adapter_id);
                found = 1;
            }
        }
    }
    closedir(dir);
    if (!found) {
        return -1;
    }
    (void)snprintf(device_path, dev_cap, "%s", best_dev);
    (void)snprintf(adapter_id, id_cap, "%s", best_id);
    return 0;
}

static int key_usable(const char *path, struct stat *st)
{
    if (path == NULL || stat(path, st) != 0 || !S_ISREG(st->st_mode)) {
        return 0;
    }
    if (st->st_size != (off_t)(OIPC_CRYPTO_BOX_SECRETKEYBYTES + OIPC_CRYPTO_BOX_PUBLICKEYBYTES)) {
        return 0;
    }
    return 1;
}

static FILE *g_log;

static void log_msg(const char *fmt, ...);

static int log_path(char *out, size_t cap)
{
    const char *override = getenv("OIPC_SESSION_LOG");

    if (override != NULL && *override != '\0') {
        return snprintf(out, cap, "%s", override) > 0 ? 0 : -1;
    }
    return run_dir_path(out, cap, OIPC_SESSION_LOG_NAME);
}

static void log_open(void)
{
    char path[PATH_MAX];
    int fd;

    if (g_log != NULL || log_path(path, sizeof path) != 0) {
        return;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    g_log = fdopen(fd, "a");
    if (g_log != NULL) {
        setvbuf(g_log, NULL, _IOLBF, 0);
    } else {
        close(fd);
    }
}

/* Keep the log bounded: its contents move to <log>.1. The children write to this same file (O_APPEND), so it is
 * emptied, not renamed. */
static void log_rotate(long max_bytes)
{
    char path[PATH_MAX];
    char old_path[PATH_MAX + 2];
    char buf[4096];
    struct stat st;
    ssize_t n;
    int in;
    int out;

    if (g_log == NULL || fstat(fileno(g_log), &st) != 0 || st.st_size <= max_bytes ||
        log_path(path, sizeof path) != 0) {
        return;
    }
    (void)snprintf(old_path, sizeof old_path, "%s.1", path);
    in = open(path, O_RDONLY | O_CLOEXEC);
    out = open(old_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof buf)) > 0) {
        if (write(out, buf, (size_t)n) != n) {
            break;
        }
    }
    if (in >= 0) {
        close(in);
    }
    if (out >= 0) {
        close(out);
    }
    if (ftruncate(fileno(g_log), 0) != 0) {
        log_msg("cannot empty the log: %s", strerror(errno));
    }
}

static void log_msg(const char *fmt, ...)
{
    va_list ap;
    int64_t now;

    log_open();
    if (g_log == NULL) {
        return;
    }
    now = mono_ms();
    fprintf(g_log, "[%lld] ", (long long)now);
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
}

/* For the menu and the mod's page: how the session is, next to the pid that the toggle needs. Written in place, as the lock
 * is on this very file, and only when it changes: the directory is on flash. */
static void tell_state(const char *tone, const char *value, const char *detail)
{
    static char told[256];
    char text[sizeof told];
    char self[64];
    int n;

    if (g_state_lock_fd < 0) {
        return;
    }
    (void)state_self(self, sizeof self);
    n = snprintf(text, sizeof text, "%stone=%s\nvalue=%s\ndetail=%s\n", self, tone, value, detail);
    if (n <= 0 || n >= (int)sizeof text || strcmp(text, told) == 0) {
        return;
    }
    if (pwrite(g_state_lock_fd, text, (size_t)n, 0) != n || ftruncate(g_state_lock_fd, n) != 0) {
        log_msg("cannot write the state file: %s", strerror(errno));
    }
    (void)snprintf(told, sizeof told, "%s", text);
}

static void tell_session(const oipc_session_children *ch, int64_t now, int min_uptime_ms, int radio_min_uptime_ms)
{
    const int64_t up = ch->radio_pid > 0 ? now - ch->radio_spawn_ms : 0;
    const int onboard = ch->source == OIPC_SETTINGS_SRC_ONBOARD;
    char detail[96];

    if (!ch->have_key) {
        tell_state("amber", "No key", "Upload " OIPC_SESSION_KEY_NAME " on this mod's page in the web app");
    } else if (!onboard && ch->adapter_id[0] == '\0') {
        tell_state("amber", "No adapter", "The USB Wi-Fi adapter is not plugged in");
    } else if (onboard && ch->radio_loads_failed >= OIPC_SESSION_RADIO_LOADS) {
        tell_state("red", "Radio stopped", "It failed several times. Change a setting, or switch off and on again");
    } else if (onboard && ch->radio_refused && up < min_uptime_ms) {
        tell_state("amber", "Radio waits", "ANALOG is on, an O4 aircraft is armed, or too warm: see " OIPC_SESSION_LOG_NAME);
    } else if (onboard && ch->radio_loads_failed > 0 && up < radio_min_uptime_ms) {
        (void)snprintf(detail, sizeof detail, "The internal radio failed %d of %d times", ch->radio_loads_failed,
                       OIPC_SESSION_RADIO_LOADS);
        tell_state("amber", "Trying again", detail);
    } else {
        (void)snprintf(detail, sizeof detail, "%s, channel %d, %d MHz", onboard ? "Internal radio" : "USB adapter",
                       ch->channel, oipc_settings_radio_width_mhz(ch->source, ch->width_mhz));
        tell_state("green", "On", detail);
    }
}

static void log_counters(const oipc_session_counters *c)
{
    log_msg("counters poll=%llu adapter=%llu gone=%llu usb_start=%llu usb_exit=%llu "
            "onb_start=%llu onb_exit=%llu rx_start=%llu rx_exit=%llu view_start=%llu view_exit=%llu "
            "key_missing=%llu backoff_restart=%llu",
            (unsigned long long)c->poll_loops, (unsigned long long)c->adapter_present,
            (unsigned long long)c->adapter_gone, (unsigned long long)c->usb_starts,
            (unsigned long long)c->usb_exits, (unsigned long long)c->onboard_starts,
            (unsigned long long)c->onboard_exits, (unsigned long long)c->rx_starts,
            (unsigned long long)c->rx_exits, (unsigned long long)c->view_starts,
            (unsigned long long)c->view_exits, (unsigned long long)c->key_missing,
            (unsigned long long)c->restarts_after_backoff);
}

static void kill_child(pid_t *pid, int sig)
{
    if (pid == NULL || *pid <= 0) {
        return;
    }
    if (kill(*pid, sig) != 0 && errno != ESRCH) {
        (void)0;
    }
}

static void log_child_exit(pid_t pid, int st, uint64_t *exit_counter)
{
    if (exit_counter != NULL) {
        (*exit_counter)++;
    }
    if (WIFEXITED(st)) {
        log_msg("child pid=%d exit=%d", (int)pid, WEXITSTATUS(st));
    } else if (WIFSIGNALED(st)) {
        log_msg("child pid=%d signal=%d", (int)pid, WTERMSIG(st));
    }
}

static int reap_child(pid_t *pid, uint64_t *exit_counter, int *wait_st)
{
    int st;
    pid_t r;

    if (pid == NULL || *pid <= 0) {
        return 0;
    }
    r = waitpid(*pid, &st, WNOHANG);
    if (r <= 0) {
        return 0;
    }
    if (wait_st != NULL) {
        *wait_st = st;
    }
    log_child_exit(r, st, exit_counter);
    *pid = 0;
    return 1;
}

static void stop_child_sync(pid_t *pid, uint64_t *exit_counter, int term_wait_ms)
{
    pid_t child;
    int64_t deadline;
    int st = 0;
    int got_status = 0;

    if (pid == NULL || *pid <= 0) {
        return;
    }
    child = *pid;
    deadline = mono_ms() + term_wait_ms;
    kill_child(pid, SIGTERM);
    while (mono_ms() < deadline) {
        pid_t r = waitpid(child, &st, WNOHANG);

        if (r == child) {
            got_status = 1;
            break;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r < 0 && errno == ECHILD) {
            *pid = 0;
            return;
        }
        usleep(10000);
    }
    if (!got_status) {
        kill_child(pid, SIGKILL);
        for (;;) {
            pid_t r = waitpid(child, &st, 0);

            if (r == child) {
                got_status = 1;
                break;
            }
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r < 0 && errno == ECHILD) {
                *pid = 0;
                return;
            }
            break;
        }
    }
    if (got_status) {
        log_child_exit(child, st, exit_counter);
    }
    *pid = 0;
}

static uint64_t *radio_exit_counter(oipc_session_counters *ctr, oipc_settings_source src)
{
    return src == OIPC_SETTINGS_SRC_ONBOARD ? &ctr->onboard_exits : &ctr->usb_exits;
}

static void stop_children(oipc_session_children *ch, oipc_session_counters *ctr)
{
    uint64_t *radio_exits = radio_exit_counter(ctr, ch->radio_source);
    const int64_t deadline = mono_ms() + OIPC_SESSION_CHILD_STOP_MS;
    int killed = 0;

    kill_child(&ch->radio_pid, SIGTERM);
    kill_child(&ch->rx_pid, SIGTERM);
    kill_child(&ch->view_pid, SIGTERM);
    for (;;) {
        reap_child(&ch->radio_pid, radio_exits, NULL);
        reap_child(&ch->rx_pid, &ctr->rx_exits, NULL);
        reap_child(&ch->view_pid, &ctr->view_exits, NULL);
        if (ch->radio_pid <= 0 && ch->rx_pid <= 0 && ch->view_pid <= 0) {
            return;
        }
        if (!killed && mono_ms() >= deadline) {
            killed = 1;
            kill_child(&ch->radio_pid, SIGKILL);
            kill_child(&ch->rx_pid, SIGKILL);
            kill_child(&ch->view_pid, SIGKILL);
        }
        if (mono_ms() >= deadline + 200) {
            return;
        }
        usleep(10000);
    }
}

/* The programs of the mod are installed in one directory, which is not in the PATH the menu starts us with. */
static int child_path(char *out, size_t cap, const char *env_name, const char *name)
{
    const char *over = getenv(env_name);
    char *slash;
    ssize_t n;

    if (over != NULL && *over != '\0') {
        return (size_t)snprintf(out, cap, "%s", over) < cap ? 0 : -1;
    }
    n = readlink("/proc/self/exe", out, cap - 1u);
    if (n <= 0) {
        return -1;
    }
    out[n] = '\0';
    slash = strrchr(out, '/');
    if (slash == NULL) {
        return -1;
    }
    slash++;
    return (size_t)snprintf(slash, cap - (size_t)(slash - out), "%s", name) < cap - (size_t)(slash - out) ? 0 : -1;
}

/* Start one program with its stderr in the session log. */
static pid_t spawn_program(const char *env_name, char *const argv[])
{
    char bin[PATH_MAX];
    pid_t pid;

    if (child_path(bin, sizeof bin, env_name, argv[0]) != 0) {
        log_msg("cannot form the path of %s", argv[0]);
        return -1;
    }
    log_open();
    pid = fork();
    if (pid != 0) {
        return pid;
    }
#ifdef __linux__
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
    if (g_log != NULL) {
        (void)dup2(fileno(g_log), STDERR_FILENO);
    }
    execv(bin, argv);
    dprintf(STDERR_FILENO, "cannot start %s: %s\n", bin, strerror(errno));
    _exit(127);
}

static pid_t spawn_radio(const oipc_session_children *ch, uint32_t channel_id, int width_mhz, int agg_port)
{
    char device[sizeof ch->device_path];
    char ch_hex[16];
    char wifi[12];
    char width[12];
    char antennas[12];
    char port[12];

    (void)snprintf(device, sizeof device, "%s", ch->device_path);
    (void)snprintf(ch_hex, sizeof ch_hex, "%08x", channel_id);
    (void)snprintf(wifi, sizeof wifi, "%d", ch->channel);
    (void)snprintf(width, sizeof width, "%d", width_mhz);
    (void)snprintf(antennas, sizeof antennas, "%d", ch->antennas);
    (void)snprintf(port, sizeof port, "%d", agg_port);

    if (ch->source == OIPC_SETTINGS_SRC_ONBOARD) {
        char *argv[] = {(char *)"oipc_onboard", (char *)"--channel-id", ch_hex, (char *)"--wifi-channel", wifi,
                        (char *)"--width", width, (char *)"--antennas", antennas, (char *)"--udp-port", port, NULL};

        log_msg("start oipc_onboard channel_id=%s", ch_hex);
        return spawn_program("OIPC_SESSION_ONBOARD_BIN", argv);
    }
    {
        char *argv[] = {(char *)"oipc_usb", (char *)"--device", device, (char *)"--channel-id", ch_hex,
                        (char *)"--wifi-channel", wifi, (char *)"--width", width, (char *)"--udp-port", port, NULL};

        log_msg("start oipc_usb device=%s channel_id=%s", device, ch_hex);
        return spawn_program("OIPC_SESSION_USB_BIN", argv);
    }
}

static pid_t spawn_view(int client_port, const oipc_session_children *ch)
{
    char port[12];
    char codec_buf[16];
    char *argv[] = {(char *)"oipc_view", (char *)"-p", port, (char *)"-c", codec_buf, NULL, NULL, NULL};
    int n = 5;

    (void)snprintf(port, sizeof port, "%d", client_port);
    (void)snprintf(codec_buf, sizeof codec_buf, "%s", ch->codec);
    if (ch->panel_lock) {
        argv[n++] = (char *)"-l";
    }
    if (ch->strips_direct) {
        argv[n++] = (char *)"-d";
    }
    log_msg("start oipc_view port=%s codec=%s panel_lock=%d strips_direct=%d", port, ch->codec, ch->panel_lock, ch->strips_direct);
    return spawn_program("OIPC_SESSION_VIEW_BIN", argv);
}

static pid_t spawn_rx(const oipc_session_children *ch, int agg_port, int client_port, uint32_t link_id,
                      uint8_t radio_port)
{
    char keypath[sizeof ch->key_path];
    char listen[12];
    char client[12];
    char link[16];
    char port[8];
    char *argv[] = {(char *)"oipc_rx", (char *)"-K", keypath, (char *)"-a", listen, (char *)"-c",
                    (char *)"127.0.0.1", (char *)"-u", client, (char *)"-i", link, (char *)"-p", port, NULL};

    (void)snprintf(keypath, sizeof keypath, "%s", ch->key_path);
    (void)snprintf(listen, sizeof listen, "%d", agg_port);
    (void)snprintf(client, sizeof client, "%d", client_port);
    (void)snprintf(link, sizeof link, "%u", link_id);
    (void)snprintf(port, sizeof port, "%u", (unsigned)radio_port);
    log_msg("start oipc_rx key=%s listen=%s", OIPC_SESSION_KEY_NAME, listen);
    return spawn_program("OIPC_SESSION_RX_BIN", argv);
}

static void apply_backoff(int64_t *until_ms, int64_t now, int base_ms, int max_ms, int failures)
{
    int shift;
    int64_t delay;

    if (failures <= 0 || until_ms == NULL) {
        return;
    }
    shift = failures;
    if (shift > 6) {
        shift = 6;
    }
    delay = (int64_t)base_ms << shift;
    if (delay > max_ms) {
        delay = max_ms;
    }
    {
        int64_t candidate = now + delay;

        if (*until_ms < candidate) {
            *until_ms = candidate;
        }
    }
}

static void note_child_exit(oipc_session_children *ch, int64_t now, int min_uptime_ms, oipc_session_child_kind kind,
                            int wait_st)
{
    int64_t up;
    int *failures;
    int crashed = 0;

    if (WIFSIGNALED(wait_st)) {
        crashed = 1;
    } else if (WIFEXITED(wait_st) && WEXITSTATUS(wait_st) != 0) {
        crashed = 1;
    }

    if (kind == OIPC_CHILD_RADIO) {
        up = ch->radio_spawn_ms > 0 ? now - ch->radio_spawn_ms : 0;
        ch->radio_spawn_ms = 0;
        failures = &ch->radio_failures;
    } else if (kind == OIPC_CHILD_RX) {
        up = ch->rx_spawn_ms > 0 ? now - ch->rx_spawn_ms : 0;
        ch->rx_spawn_ms = 0;
        failures = &ch->rx_failures;
    } else {
        up = ch->view_spawn_ms > 0 ? now - ch->view_spawn_ms : 0;
        ch->view_spawn_ms = 0;
        failures = &ch->view_failures;
    }

    if (up >= min_uptime_ms) {
        *failures = 0;
    }
    if (crashed || up < min_uptime_ms) {
        (*failures)++;
    }
}

/* The user changed something: whatever failed before may work now. */
static void radio_anew(oipc_session_children *ch)
{
    ch->radio_failures = 0;
    ch->radio_loads_failed = 0;
    ch->radio_refused = 0;
    ch->radio_backoff_until_ms = 0;
}

/* A load that failed counts, a radio that was not touched does not: that passes when the aircraft lands. */
static void note_load(oipc_session_children *ch, int64_t up_ms, int min_uptime_ms, int wait_st)
{
    ch->radio_refused = WIFEXITED(wait_st) && WEXITSTATUS(wait_st) == OIPC_ONBOARD_EXIT_REFUSED;
    if (up_ms >= min_uptime_ms) {
        ch->radio_loads_failed = 0;
    }
    if (ch->radio_refused || ch->radio_failures == 0) {
        return;
    }
    ch->radio_loads_failed++;
    if (ch->radio_loads_failed == OIPC_SESSION_RADIO_LOADS) {
        log_msg("the internal radio failed %d times in a row: it stays with DJI until a setting, %s or the menu switch "
                "changes", ch->radio_loads_failed, OIPC_SESSION_KEY_NAME);
    }
}

static int session_loop(void)
{
    const int poll_ms = env_ms("OIPC_SESSION_POLL_MS", 250, 10);
    const int backoff_base = env_ms("OIPC_SESSION_BACKOFF_BASE_MS", 500, 1);
    const int backoff_max = env_ms("OIPC_SESSION_BACKOFF_MAX_MS", 30000, 1);
    /* DJI's live view can hold the video plane for some seconds; the picture must not wait long after it lets go. */
    const int view_backoff_max = backoff_max < 4000 ? backoff_max : 4000;
    const int agg_port = env_ms("OIPC_SESSION_AGG_PORT", OIPC_SESSION_AGG_PORT_DEFAULT, 1);
    const int client_port = env_ms("OIPC_SESSION_CLIENT_PORT", OIPC_SESSION_CLIENT_PORT_DEFAULT, 1);
    const uint8_t radio_port = (uint8_t)strtoul(env_str("OIPC_SESSION_RADIO_PORT", "0"), NULL, 10);
    const int counter_every = env_ms("OIPC_SESSION_COUNT_EVERY", 20, 1);
    const int min_uptime_ms = env_ms("OIPC_SESSION_MIN_UPTIME_MS", 2000, 1);
    const int radio_min_uptime_ms = env_ms("OIPC_SESSION_RADIO_MIN_UPTIME_MS", OIPC_SESSION_RADIO_MIN_UPTIME_MS, 1);
    const int settle_ms = env_ms("OIPC_SESSION_SETTLE_MS", OIPC_SESSION_SETTLE_MS, 0);
    const long log_max = env_ms("OIPC_SESSION_LOG_MAX", OIPC_SESSION_LOG_MAX_DEFAULT, 1);
    char state_path[PATH_MAX];

    oipc_session_counters ctr = {0};
    oipc_session_children ch = {0};
    oipc_settings cfg;
    char adapter_path[PATH_MAX];
    int adapter_attached = 0;
    oipc_settings_source last_source = OIPC_SETTINGS_SRC_USB;
    oipc_session_radio used; /* by the radio program and oipc_rx */
    oipc_session_radio seen; /* in the settings, since seen_ms */
    int64_t seen_ms = 0;
    struct stat key = {0};
    char last_codec[sizeof ch.codec];
    int last_lock;
    int last_direct;

    install_stop_handlers();

    if (mod_data_path(ch.key_path, sizeof ch.key_path, OIPC_SESSION_KEY_NAME) != 0) {
        log_msg("cannot form key path");
        return 1;
    }
    ch.have_key = key_usable(ch.key_path, &key);
    read_session_settings(&ch, &cfg);
    last_source = ch.source;
    used = seen = radio_settings(&ch);
    (void)snprintf(last_codec, sizeof last_codec, "%s", ch.codec);
    last_lock = ch.panel_lock;
    last_direct = ch.strips_direct;

    log_msg("oipc_session start source=%s channel=%d width=%d antennas=%d link_id=%u codec=%s key_present=%d",
            ch.source == OIPC_SETTINGS_SRC_ONBOARD ? "onboard" : "usb", ch.channel, ch.width_mhz, ch.antennas,
            (unsigned)ch.link_id, ch.codec, ch.have_key);
    log_counters(&ctr);

    while (!g_stop) {
        int64_t now = mono_ms();
        char dev[128];
        char id[64];
        int present = 0;
        int session_ready;
        int settling = 0;
        oipc_session_radio want;
        struct stat key_now;
        uint32_t channel_id;
        int radio_width_mhz;
        ctr.poll_loops++;
        log_rotate(log_max);
        read_session_settings(&ch, &cfg);
        channel_id = oipc_channel_id(ch.link_id & OIPC_WFB_LINK_ID_MASK, radio_port);
        want = radio_settings(&ch);
        radio_width_mhz = want.width_mhz;
        if (!same_radio(&want, &seen)) {
            seen = want;
            seen_ms = now;
        }
        if (ch.source != last_source) {
            log_msg("source changed to %s", ch.source == OIPC_SETTINGS_SRC_ONBOARD ? "onboard" : "usb");
            stop_children(&ch, &ctr);
            radio_anew(&ch);
            ch.rx_failures = 0;
            ch.view_failures = 0;
            ch.rx_backoff_until_ms = 0;
            ch.view_backoff_until_ms = 0;
            ch.radio_spawn_ms = 0;
            ch.rx_spawn_ms = 0;
            ch.view_spawn_ms = 0;
            adapter_attached = 0;
            ch.adapter_id[0] = '\0';
            ch.device_path[0] = '\0';
            last_source = ch.source;
            used = want;
        } else if (!same_radio(&want, &used) && ch.source == OIPC_SETTINGS_SRC_ONBOARD && now - seen_ms < settle_ms) {
            settling = 1;
        } else if (!same_radio(&want, &used)) {
            log_msg("radio settings changed channel=%d width=%d antennas=%d link_id=%u", ch.channel, ch.width_mhz,
                    ch.antennas, (unsigned)ch.link_id);
            stop_child_sync(&ch.radio_pid, radio_exit_counter(&ctr, ch.radio_source), OIPC_SESSION_CHILD_STOP_MS);
            stop_child_sync(&ch.rx_pid, &ctr.rx_exits, OIPC_SESSION_CHILD_STOP_MS);
            radio_anew(&ch);
            ch.rx_failures = 0;
            ch.rx_backoff_until_ms = 0;
            used = want;
        }
        if (strcmp(ch.codec, last_codec) != 0 || ch.panel_lock != last_lock || ch.strips_direct != last_direct) {
            if (strcmp(ch.codec, last_codec) != 0) {
                log_msg("codec changed to %s", ch.codec);
            } else {
                log_msg("display settings changed panel_lock=%d strips_direct=%d", ch.panel_lock, ch.strips_direct);
            }
            stop_child_sync(&ch.view_pid, &ctr.view_exits, OIPC_SESSION_VIEW_STOP_MS);
            ch.view_failures = 0;
            ch.view_spawn_ms = 0;
            ch.view_backoff_until_ms = 0;
            radio_anew(&ch);
            (void)snprintf(last_codec, sizeof last_codec, "%s", ch.codec);
            last_lock = ch.panel_lock;
            last_direct = ch.strips_direct;
        }

        {
            int wait_st = 0;

            if (reap_child(&ch.radio_pid, radio_exit_counter(&ctr, ch.radio_source), &wait_st)) {
                const int onboard = ch.radio_source == OIPC_SETTINGS_SRC_ONBOARD;
                const int64_t up_ms = now - ch.radio_spawn_ms;

                note_child_exit(&ch, now, onboard ? radio_min_uptime_ms : min_uptime_ms, OIPC_CHILD_RADIO, wait_st);
                if (onboard) {
                    note_load(&ch, up_ms, radio_min_uptime_ms, wait_st);
                }
                apply_backoff(&ch.radio_backoff_until_ms, now, backoff_base, backoff_max, ch.radio_failures);
            }
        }
        {
            int wait_st = 0;

            if (reap_child(&ch.rx_pid, &ctr.rx_exits, &wait_st)) {
                note_child_exit(&ch, now, min_uptime_ms, OIPC_CHILD_RX, wait_st);
                apply_backoff(&ch.rx_backoff_until_ms, now, backoff_base, backoff_max, ch.rx_failures);
            }
        }
        {
            int wait_st = 0;

            if (reap_child(&ch.view_pid, &ctr.view_exits, &wait_st)) {
                note_child_exit(&ch, now, min_uptime_ms, OIPC_CHILD_VIEW, wait_st);
                apply_backoff(&ch.view_backoff_until_ms, now, backoff_base, view_backoff_max, ch.view_failures);
            }
        }

        if (ch.source == OIPC_SETTINGS_SRC_USB) {
            present = find_adapter(dev, sizeof dev, id, sizeof id) == 0;
            if (present) {
                (void)snprintf(adapter_path, sizeof adapter_path, "%s/%s",
                               env_str("OIPC_USB_DEVICES", TG_PATH_USB_SYSFS), id);
            }

            if (!present && adapter_attached) {
                ctr.adapter_gone++;
                log_msg("adapter unplugged id=%s", ch.adapter_id);
                stop_children(&ch, &ctr);
                ch.radio_failures = 0;
                ch.rx_failures = 0;
                ch.view_failures = 0;
                ch.radio_backoff_until_ms = 0;
                ch.rx_backoff_until_ms = 0;
                ch.view_backoff_until_ms = 0;
                ch.radio_spawn_ms = 0;
                ch.rx_spawn_ms = 0;
                ch.view_spawn_ms = 0;
                adapter_attached = 0;
                ch.adapter_id[0] = '\0';
                ch.device_path[0] = '\0';
                log_counters(&ctr);
            }

            if (present && !adapter_attached) {
                ctr.adapter_present++;
                adapter_attached = 1;
                (void)snprintf(ch.adapter_id, sizeof ch.adapter_id, "%s", id);
                (void)snprintf(ch.device_path, sizeof ch.device_path, "%s", dev);
                ch.radio_backoff_until_ms = 0;
                ch.rx_backoff_until_ms = 0;
                ch.view_backoff_until_ms = 0;
                log_msg("adapter present id=%s device=%s", ch.adapter_id, ch.device_path);
            }

            if (present && adapter_attached &&
                (strcmp(id, ch.adapter_id) != 0 || strcmp(dev, ch.device_path) != 0)) {
                log_msg("adapter re-enumerated id=%s->%s device=%s->%s", ch.adapter_id, id, ch.device_path, dev);
                stop_children(&ch, &ctr);
                ch.radio_failures = 0;
                ch.rx_failures = 0;
                ch.view_failures = 0;
                ch.radio_backoff_until_ms = 0;
                ch.rx_backoff_until_ms = 0;
                ch.view_backoff_until_ms = 0;
                ch.radio_spawn_ms = 0;
                ch.rx_spawn_ms = 0;
                ch.view_spawn_ms = 0;
                (void)snprintf(ch.adapter_id, sizeof ch.adapter_id, "%s", id);
                (void)snprintf(ch.device_path, sizeof ch.device_path, "%s", dev);
                (void)snprintf(adapter_path, sizeof adapter_path, "%s/%s",
                               env_str("OIPC_USB_DEVICES", TG_PATH_USB_SYSFS), id);
            }
        }

        if (!key_usable(ch.key_path, &key_now)) {
            if (ch.have_key) {
                log_msg("key missing or invalid at data slot");
            } else if (ctr.key_missing == 0) {
                log_msg("waiting for %s in mod data slot", OIPC_SESSION_KEY_NAME);
            }
            ch.have_key = 0;
            ctr.key_missing++;
            stop_children(&ch, &ctr);
            tell_session(&ch, now, min_uptime_ms, radio_min_uptime_ms);
            if (ctr.poll_loops % (unsigned long long)counter_every == 0) {
                log_counters(&ctr);
            }
            usleep((useconds_t)poll_ms * 1000u);
            continue;
        }
        ch.have_key = 1;
        if (key_now.st_ino != key.st_ino || key_now.st_mtim.tv_sec != key.st_mtim.tv_sec ||
            key_now.st_mtim.tv_nsec != key.st_mtim.tv_nsec) {
            key = key_now;
            radio_anew(&ch);
        }
        tell_session(&ch, now, min_uptime_ms, radio_min_uptime_ms);

        session_ready = 1;
        if (ch.source == OIPC_SETTINGS_SRC_USB) {
            session_ready = present && adapter_attached && access(adapter_path, F_OK) == 0;
        }

        if (!session_ready) {
            if (ctr.poll_loops % (unsigned long long)counter_every == 0) {
                log_counters(&ctr);
            }
            usleep((useconds_t)poll_ms * 1000u);
            continue;
        }

        now = mono_ms();
        if (ch.radio_pid <= 0 && !settling && now >= ch.radio_backoff_until_ms &&
            ch.radio_loads_failed < OIPC_SESSION_RADIO_LOADS) {
            pid_t pid = spawn_radio(&ch, channel_id, radio_width_mhz, agg_port);

            if (pid > 0) {
                if (ch.source == OIPC_SETTINGS_SRC_USB) {
                    ctr.usb_starts++;
                } else {
                    ctr.onboard_starts++;
                }
                if (ch.radio_failures > 0) {
                    ctr.restarts_after_backoff++;
                }
                ch.radio_pid = pid;
                ch.radio_spawn_ms = now;
                ch.radio_source = ch.source;
            } else {
                ch.radio_failures++;
                apply_backoff(&ch.radio_backoff_until_ms, now, backoff_base, backoff_max, ch.radio_failures);
            }
        }

        if (ch.rx_pid <= 0 && !settling && now >= ch.rx_backoff_until_ms) {
            pid_t pid = spawn_rx(&ch, agg_port, client_port, ch.link_id & OIPC_WFB_LINK_ID_MASK, radio_port);

            if (pid > 0) {
                ctr.rx_starts++;
                if (ch.rx_failures > 0) {
                    ctr.restarts_after_backoff++;
                }
                ch.rx_pid = pid;
                ch.rx_spawn_ms = now;
            } else {
                ch.rx_failures++;
                apply_backoff(&ch.rx_backoff_until_ms, now, backoff_base, backoff_max, ch.rx_failures);
            }
        }

        if (ch.view_pid <= 0 && now >= ch.view_backoff_until_ms) {
            pid_t pid = spawn_view(client_port, &ch);

            if (pid > 0) {
                ctr.view_starts++;
                if (ch.view_failures > 0) {
                    ctr.restarts_after_backoff++;
                }
                ch.view_pid = pid;
                ch.view_spawn_ms = now;
            } else {
                ch.view_failures++;
                apply_backoff(&ch.view_backoff_until_ms, now, backoff_base, view_backoff_max, ch.view_failures);
            }
        }

        if (ctr.poll_loops % (unsigned long long)counter_every == 0) {
            log_counters(&ctr);
        }
        usleep((useconds_t)poll_ms * 1000u);
    }

    stop_children(&ch, &ctr);
    log_msg("oipc_session stop");
    log_counters(&ctr);
    if (state_file_path(state_path, sizeof state_path) == 0) {
        release_state_lock(state_path);
        remove_state_file(state_path);
    }
    return 0;
}

int oipc_session_main(int argc, char **argv)
{
    int i;

    for (i = 1; i < argc; i++) {
        if (argv[i] != NULL && strcmp(argv[i], "toggle") == 0) {
            return session_toggle();
        }
    }
    return session_loop();
}

#ifndef OIPC_SESSION_TEST_BUILD
int main(int argc, char **argv)
{
    return oipc_session_main(argc, argv);
}
#endif