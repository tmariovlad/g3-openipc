/* The loader's side of the boot loader's console, over a pseudo terminal that answers in pieces, late, or with a prompt in
 * its echo. */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include "iq_cap_radio.c"

#include <sys/wait.h>

#define ADDR 0x7006e504u
#define WORD 0x1234abcdu
#define ASKED "dw 0x7006e504 4\r\n"
#define ANSWER "0x7006e504: 1234abcd\r\n"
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

int main(void)
{
    setvbuf(stderr, NULL, _IONBF, 0);
    check_read("in one piece", (const piece_t[]){ { 0, ASKED ANSWER READY }, { 0, NULL } }, 0);
    check_read("the prompt in pieces", (const piece_t[]){ { 0, ASKED ANSWER "[12" }, { 40, "07]" }, { 40, " " }, { 0, NULL } }, 0);
    check_read("the word in pieces", (const piece_t[]){ { 0, ASKED "0x7006e504: 12" }, { 40, "34abcd\r\n" READY }, { 0, NULL } }, 0);
    check_read("the address in pieces", (const piece_t[]){ { 0, ASKED "0x7006" }, { 40, "e504: 1234abcd\r\n" READY }, { 0, NULL } }, 0);
    check_read("a prompt in the echo", (const piece_t[]){ { 0, READY }, { 60, ASKED }, { 60, ANSWER READY }, { 0, NULL } }, 0);
    check_read("a prompt in the echo's end", (const piece_t[]){ { 0, "dw 0x7006e504 4 [x] " }, { 60, "\r\n" ANSWER READY }, { 0, NULL } }, 0);
    check_read("a late prompt", (const piece_t[]){ { 0, ASKED ANSWER }, { 300, READY }, { 0, NULL } }, 0);
    check_read("a late answer", (const piece_t[]){ { 0, ASKED }, { 300, ANSWER READY }, { 0, NULL } }, 0);
    check_read("capital letters", (const piece_t[]){ { 0, ASKED "0x7006E504: 1234ABCD\r\n" READY }, { 0, NULL } }, 0);
    check_read("the word before gave its answer late", (const piece_t[]){ { 0, "0x7006e500: 55555555\r\n" READY }, { 60, ASKED ANSWER READY }, { 0, NULL } }, 0);

    check_read("no prompt", (const piece_t[]){ { 0, ASKED ANSWER }, { 0, NULL } }, -1);
    check_read("nothing at all", (const piece_t[]){ { 0, NULL } }, -1);
    check_read("another word", (const piece_t[]){ { 0, ASKED "0x7006e508: 1234abcd\r\n" READY }, { 0, NULL } }, -1);
    check_read("no word in the line", (const piece_t[]){ { 0, ASKED "0x7006e504: \r\n" READY }, { 0, NULL } }, -1);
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
    pid = console((const piece_t[]){ { 0, "mw 0x7006e504 0x1234abcd\r\n" }, { 60, READY }, { 0, NULL } }, 1, &tty);
    t0 = now_us();
    CHECK(tty_set_word(tty, ADDR, WORD) == 0, "a write failed");
    CHECK(now_us() - t0 >= 60000u, "a write was over before its prompt");
    done(pid, tty);

    if (g_failed) return 1;
    puts("test_radio_console: ok");
    return 0;
}
