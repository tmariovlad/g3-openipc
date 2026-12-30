/* The loader's side of the boot loader's console, over a pseudo terminal that answers in pieces, late, or with a prompt in
 * its echo; and what the loader asks before it resets the radio. There is no radio here, so the reset itself fails. */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <sys/wait.h>

static int g_service = 1, g_service_set;    /* DJI's */
static int fake_property_set(const char *name, const char *value)
{
    (void)name;
    g_service = value[0] == '1';
    g_service_set++;
    return 0;
}
static int fake_property_get(const char *name, char *value)
{
    (void)name;
    strcpy(value, g_service ? "running" : "stopped");
    return (int)strlen(value);
}
#define __system_property_set fake_property_set
#define __system_property_get fake_property_get
#include "iq_cap_radio.c"

#define ADDR 0x1234a504u
#define WORD 0x1234abcdu
#define ASKED "dw 0x1234a504 4\r\n"
#define ANSWER "0x1234a504: 1234abcd\r\n"
#define READY "[1207] "

typedef struct { int ms; const char *text; } piece_t;   /* sent ms after the one before */

static int g_failed;

#define CHECK(c, ...) \
    do { if (!(c)) { fprintf(stderr, "FAILED line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); g_failed = 1; } } while (0)

/* A console that answers `commands` commands, each with the pieces up to one without text. */
static pid_t console(const piece_t *pieces, int commands, int *tty)
{
    const int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0) abort();
    *tty = open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    struct termios t;
    if (*tty < 0 || tcgetattr(*tty, &t) != 0) abort();
    cfmakeraw(&t);
    if (tcsetattr(*tty, TCSANOW, &t) != 0) abort();
    const pid_t pid = fork();
    if (pid < 0) abort();
    if (pid == 0) {
        alarm(30);
        while (commands-- > 0) {
            char c = 0;
            while (c != '\r') if (read(master, &c, 1) != 1) _exit(0);
            for (const piece_t *p = pieces; p->text; p++) {
                usleep((useconds_t)p->ms * 1000u);
                if (write(master, p->text, strlen(p->text)) < 0) _exit(1);
            }
        }
        pause();
    }
    close(master);
    return pid;
}

static void done(pid_t pid, int tty)
{
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    close(tty);
}

/* One read against these pieces: it must give the word, or fail, and not end before the last piece was sent. */
static void check_read(const char *name, const piece_t *pieces, int want)
{
    int tty, sent = 0;
    uint32_t v = 0;
    const pid_t pid = console(pieces, 1, &tty);
    for (const piece_t *p = pieces; p->text; p++) sent += p->ms;
    const uint64_t t0 = now_us();
    const int r = tty_read_word(ADDR, &v, &tty);
    const int took = (int)((now_us() - t0) / 1000u);
    CHECK(r == want, "%s: %d instead of %d", name, r, want);
    CHECK(r != 0 || v == WORD, "%s: 0x%08x", name, v);
    CHECK(took >= (want == 0 ? sent : 600), "%s: over after %d ms", name, took);
    done(pid, tty);
}

typedef struct { int asked, refuse_at, service_then; } asks_t;

static int may(void *ctx, int reset_next, char *err, size_t errlen)
{
    asks_t *a = (asks_t *)ctx;
    CHECK(reset_next, "a stage of the load without a reset");
    a->service_then = g_service;
    if (++a->asked != a->refuse_at) return 0;
    snprintf(err, errlen, "refused");
    return -1;
}

/* Asked before DJI's service is stopped, and again when it has stopped, right before the reset. */
static void check_before_reset(int refuse_at, int want, int asked, int service_stops)
{
    char hook[] = "/tmp/oipc_hook_XXXXXX", err[256] = "";
    static const uint8_t program[IQCAP_HOOK_MIN_BYTES];
    asks_t a = { 0, refuse_at, 1 };
    const int fd = mkstemp(hook);
    if (fd < 0 || write(fd, program, sizeof(program)) != (ssize_t)sizeof(program)) abort();
    close(fd);
    g_service = 1;
    g_service_set = 0;
    const int r = iqcap_radio_load_unmodified(hook, NULL, may, &a, NULL, err, sizeof(err));
    unlink(hook);
    CHECK(r == want && a.asked == asked, "refused at %d: %d after %d questions (%s)", refuse_at, r, a.asked, err);
    CHECK(g_service_set == service_stops && a.service_then == !service_stops, "refused at %d: the service was set %d times",
          refuse_at, g_service_set);
}

int main(void)
{
    if (access(PATH_RADIO_RESET, F_OK) == 0) {
        fprintf(stderr, "this machine has the pin that resets the radio: not here\n");
        return 1;
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    check_read("in one piece", (const piece_t[]){ { 0, ASKED ANSWER READY }, { 0, NULL } }, 0);
    check_read("the prompt in pieces", (const piece_t[]){ { 0, ASKED ANSWER "[12" }, { 40, "07]" }, { 40, " " }, { 0, NULL } }, 0);
    check_read("the word in pieces", (const piece_t[]){ { 0, ASKED "0x1234a504: 12" }, { 40, "34abcd\r\n" READY }, { 0, NULL } }, 0);
    check_read("the address in pieces", (const piece_t[]){ { 0, ASKED "0x1234" }, { 40, "a504: 1234abcd\r\n" READY }, { 0, NULL } }, 0);
    check_read("a prompt in the echo", (const piece_t[]){ { 0, READY }, { 60, ASKED }, { 60, ANSWER READY }, { 0, NULL } }, 0);
    check_read("a prompt in the echo's end", (const piece_t[]){ { 0, "dw 0x1234a504 4 [x] " }, { 60, "\r\n" ANSWER READY }, { 0, NULL } }, 0);
    check_read("a late prompt", (const piece_t[]){ { 0, ASKED ANSWER }, { 300, READY }, { 0, NULL } }, 0);
    check_read("a late answer", (const piece_t[]){ { 0, ASKED }, { 300, ANSWER READY }, { 0, NULL } }, 0);
    check_read("capital letters", (const piece_t[]){ { 0, ASKED "0x1234A504: 1234ABCD\r\n" READY }, { 0, NULL } }, 0);
    check_read("the word before gave its answer late", (const piece_t[]){ { 0, "0x1234a500: 55555555\r\n" READY }, { 60, ASKED ANSWER READY }, { 0, NULL } }, 0);

    check_read("no prompt", (const piece_t[]){ { 0, ASKED ANSWER }, { 0, NULL } }, -1);
    check_read("nothing at all", (const piece_t[]){ { 0, NULL } }, -1);
    check_read("another word", (const piece_t[]){ { 0, ASKED "0x1234a508: 1234abcd\r\n" READY }, { 0, NULL } }, -1);
    check_read("no word in the line", (const piece_t[]){ { 0, ASKED "0x1234a504: \r\n" READY }, { 0, NULL } }, -1);
    check_read("an error", (const piece_t[]){ { 0, ASKED "unknown command\r\n" READY }, { 0, NULL } }, -1);

    /* As many reads as an image has words: no wait of 20 ms after each, which would be 4 s here. */
    int tty;
    pid_t pid = console((const piece_t[]){ { 0, ASKED ANSWER READY }, { 0, NULL } }, 200, &tty);
    uint64_t t0 = now_us();
    for (int i = 0; i < 200; i++) {
        uint32_t v = 0;
        CHECK(tty_read_word(ADDR, &v, &tty) == 0 && v == WORD, "read %d: 0x%08x", i, v);
    }
    CHECK(now_us() - t0 < 2000000u, "200 words took %llu ms", (unsigned long long)((now_us() - t0) / 1000u));
    done(pid, tty);

    /* A command that only does something is over at its prompt too. */
    pid = console((const piece_t[]){ { 0, "mw 0x1234a504 0x1234abcd\r\n" }, { 60, READY }, { 0, NULL } }, 1, &tty);
    t0 = now_us();
    CHECK(tty_set_word(tty, ADDR, WORD) == 0, "a write failed");
    CHECK(now_us() - t0 >= 60000u, "a write was over before its prompt");
    done(pid, tty);

    check_before_reset(1, IQCAP_UNTOUCHED, 1, 0);
    check_before_reset(2, IQCAP_UNTOUCHED, 2, 1);
    check_before_reset(0, -1, 2, 1);

    if (g_failed) return 1;
    puts("test_radio_console: ok");
    return 0;
}
