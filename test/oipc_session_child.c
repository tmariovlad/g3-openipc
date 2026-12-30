/* Fake oipc_usb / oipc_rx for host supervisor tests. SPDX-License-Identifier: AGPL-3.0-or-later */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int log_argv(const char *role, char *const argv[])
{
    const char *run = getenv("TG_RUN_DIR");
    char path[512];
    FILE *f;
    int i;

    if (run == NULL || *run == '\0') {
        return -1;
    }
    if (snprintf(path, sizeof path, "%s/child_%s.log", run, role) >= (int)sizeof path) {
        return -1;
    }
    f = fopen(path, "a");
    if (f == NULL) {
        return -1;
    }
    fprintf(f, "argv:");
    for (i = 0; argv[i] != NULL; i++) {
        fprintf(f, " %s", argv[i]);
    }
    fputc('\n', f);
    fclose(f);

    if (snprintf(path, sizeof path, "%s/child_%s.pid", run, role) < (int)sizeof path) {
        f = fopen(path, "w");
        if (f != NULL) {
            fprintf(f, "%d\n", (int)getpid());
            fclose(f);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode;
    const char *only;
    const char *role;
    const char *ignore_term_role;
    int ignore_term = 0;

    alarm(180);
    if (argc < 1 || argv[0] == NULL) {
        return 2;
    }
    role = getenv("OIPC_SESSION_FAKE_ROLE");
    if (role == NULL || *role == '\0') {
        if (strstr(argv[0], "oipc_usb") != NULL) {
            role = "usb";
        } else if (strstr(argv[0], "oipc_onboard") != NULL) {
            role = "onboard";
        } else if (strstr(argv[0], "oipc_view") != NULL) {
            role = "view";
        } else {
            role = "rx";
        }
    }
    mode = getenv("OIPC_SESSION_FAKE_MODE");
    only = getenv("OIPC_SESSION_FAKE_MODE_ROLE");
    if (mode == NULL || (only != NULL && *only != '\0' && strcmp(only, role) != 0)) {
        mode = "run";
    }
    ignore_term_role = getenv("OIPC_SESSION_FAKE_IGNORE_TERM_ROLE");
    if (ignore_term_role != NULL && *ignore_term_role != '\0' && strcmp(ignore_term_role, role) == 0) {
        ignore_term = 1;
    }

    (void)log_argv(role, argv);
    if (getenv("OIPC_SESSION_FAKE_STDERR") != NULL) {
        fprintf(stderr, "%s: %s\n", role, getenv("OIPC_SESSION_FAKE_STDERR"));
    }

    if (strcmp(mode, "exit") == 0) {
        return atoi(getenv("OIPC_SESSION_FAKE_EXIT") ? getenv("OIPC_SESSION_FAKE_EXIT") : "1");
    }
    if (strcmp(mode, "exit_after_ms") == 0) {
        const char *ms_env = getenv("OIPC_SESSION_FAKE_EXIT_AFTER_MS");
        int ms = ms_env != NULL ? atoi(ms_env) : 100;

        if (ms > 0) {
            usleep((useconds_t)ms * 1000u);
        }
        return atoi(getenv("OIPC_SESSION_FAKE_EXIT") ? getenv("OIPC_SESSION_FAKE_EXIT") : "1");
    }
    if (strcmp(mode, "exit_once") == 0) {
        const char *run = getenv("TG_RUN_DIR");
        char mark[512];
        if (run != NULL && snprintf(mark, sizeof mark, "%s/fake_%s_once", run, role) < (int)sizeof mark &&
            access(mark, F_OK) == 0) {
            return 0;
        }
        if (run != NULL) {
            FILE *f = fopen(mark, "w");
            if (f != NULL) {
                fputs("1\n", f);
                fclose(f);
            }
        }
        return 1;
    }

    if (ignore_term) {
        signal(SIGTERM, SIG_IGN);
    } else {
        signal(SIGTERM, on_signal);
    }
    while (!g_stop) {
        usleep(20000);
    }
    if (getenv("OIPC_SESSION_FAKE_STOP_MS") != NULL) {
        usleep((useconds_t)atoi(getenv("OIPC_SESSION_FAKE_STOP_MS")) * 1000u);
    }
    return 0;
}