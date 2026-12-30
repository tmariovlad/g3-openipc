/*
 * iq_cap_radio.c — Android-only I12 Sparrow2 capture transport (verbatim mods/analog patterns).
 *
 * Uses existing, UNMODIFIED mods/analog radio_hook.bin (AP-only, zero custom firmware, zero TX).
 * Forces IQP_FMT_IQ8X4 with fixed manual gain (IQP_F_FAST_GAIN OFF, IQP_F_CP_OFFLOAD OFF).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "iq_cap_safety.h"
#include "fiq1.h"

#include <stdint.h>
#include <stdio.h>

typedef struct {
    const char *hook_path;
    const char *out_path;
    uint32_t    dur_ms;
    uint32_t    freq_mhz;
    uint8_t     bw_code;
    int         gain_db;
} iqcap_run_cfg_t;

#ifdef __ANDROID__

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* Verbatim Goggles 3 paths from Tinkerglass contract.json / tg_contract.h */
#define PATH_RADIO_RESET    "/sys/class/gpio/gpio0/value"
#define PATH_RADIO_POWER_1  "/sys/class/gpio/gpio96/value"
#define PATH_RADIO_POWER_2  "/sys/class/gpio/gpio99/value"
#define PATH_RADIO_CONSOLE  "/dev/ttyS1"
#define PATH_RADIO_FW       "/vendor/modem_firmware/sparrow2/"
#define PATH_RADIO_FW_SET   "/vendor/modem_firmware/sparrow2/za530_pro/"
#define PATH_RADIO_CALI     "/cali/sdr/nvram/"
#define PATH_USB_SYSFS      "/sys/bus/usb/devices"
#define PATH_USB_NODES      "/dev/bus/usb"
#define PATH_GFSK_RESET     "/sys/class/gpio/gpio56/value"
#define PATH_GFSK_AMP       "/sys/class/gpio/gpio91/value"
#define PATH_GFSK_SYNC      "/sys/class/gpio/gpio83/value"

#define SDRS_AGENT          "dji.sdrs_agent_service"
#define SDRS_AGENT_SVC      "init.svc.dji_sdrs_agent"
#define GFSK_AGENT          "dji.gfsk_agent_service"
#define GFSK_AGENT_SVC      "init.svc.dji_gfsk_agent"
#define AGENT_TIMEOUT_MS    3000

#define IFACE               10u
#define HOOK_MAGIC          0x494a444fu
#define PARK_CH             IQCAP_PARK_CH
#define RADIO_FRAME_MAX     32768u
#define URBS                128
#define CHUNK_FRAMES        64u

#define IQP_MAGIC           0x31505149u
#define IQP_STATS_MAGIC     0x53505149u
#define IQP_FMT_IQ8X4       4u
#define IQP_FMT_MASK        0x0fu
#define IQP_F_CONTINUE      0x0002u
#define IQP_F_KEEP          0x0004u
#define IQP_F_CACHED        0x0008u
#define IQP_F_HOLD          0x0020u
#define IQP_F_FOUR          0x0080u
#define IQP_F_BW(c)         (((uint32_t)(c) & 15u) << 8)
#define IQP_F_STRIDE(w)     (((uint32_t)(w) & 15u) << 12)
#define IQP_STATUS_N(st)    ((st) & 0xffffu)
#define IQP_STATUS_FMT(st)  (((st) >> 16) & 0xffu)

enum {
    CMD_PING = 1,
    CMD_READ = 4,
    CMD_WRITE = 8,
    CMD_TUNE = 9,
    CMD_IQ_STREAM_PACKED = 15,
};

typedef struct { uint32_t magic, cmd, a[4]; } req_t;
typedef struct { uint32_t magic, cmd, status, len; } rsp_t;

struct iqp_frame_hdr {
    uint32_t magic;
    uint16_t seq;
    uint8_t  fmt;
    uint8_t  shift;
    uint16_t n;
    uint16_t peak;
    uint32_t lost;
};

struct iqp_stats {
    uint32_t magic, frames, samples, lost, ticks;
    uint32_t pack_cycles_lo, pack_cycles_hi, cycles_per_tick, ccr, max_backlog;
    uint32_t usb_cycles_lo, usb_cycles_hi, paused, pauses;
};

static const struct { const char *part, *file; } STAGES[] = {
    { "modem-pub_key",         PATH_RADIO_FW     "bootarea.img"   },
    { "modem-sparrow-scp",     PATH_RADIO_FW_SET "scp.img"        },
    { "modem-sparrow-info",    PATH_RADIO_FW_SET "share_info.bin" },
    { "modem-sparrow-amt",     PATH_RADIO_CALI   "amt.bin"        },
    { "modem-sparrow-pwr",     PATH_RADIO_FW_SET "pwr.bin"        },
    { "modem-sparrow-cpnvram", PATH_RADIO_FW_SET "cp_nvram.bin"   },
    { "modem-sparrow-rfnvram", PATH_RADIO_CALI   "rf_nvram.bin"   },
    { "modem-sparrow-ipc",     PATH_RADIO_FW_SET "ipc.bin"        },
    { "modem-sparrow-dsp",     PATH_RADIO_FW_SET "dsp.img"        },
    { "modem-sparrow-l1c",     PATH_RADIO_FW_SET "l1c.img"        },
    { "modem-sparrow-cp",      PATH_RADIO_FW_SET "cp.img"         },
    { "modem-sparrow-ap",      PATH_RADIO_FW_SET "ap.img"         },
};

static const uint32_t LK_AFTER_DATA[] = {
    0x6110bccau, 0x6110bccbu, 0x6110bcccu, 0x6110bccdu, 0x6110bcceu, 0x6110bcd0u, 0x6110bcd1u
};

/* Verbatim gain & DC tables from mods/analog/view/radio.c (01.00.1600) */
#define SEARCH_WORD   0x7302a690u
#define SEARCH_STOCK  0xe027e146u
#define SEARCH_STATE  0x71248f40u
static const struct { uint32_t addr, a, b; } GAIN_TBL[5] = {
    { 0x71277468u, 0x0aec1900u, 0x06121e2du },
    { 0x712775a4u, 0x0aec1900u, 0x06121e2du },
    { 0x712776e0u, 0x0aec1900u, 0x06121e2du },
    { 0x7127781cu, 0x0aec1900u, 0x06121e28u },
    { 0x71277958u, 0x0aec1900u, 0x06121e2du },
};
#define DC_STOCK 0x01000100u
#define DC_TRACK 0x00000100u
static const uint32_t DC_TBL[8] = {
    0x7120ebd4u, 0x7120ebf0u, 0x7120ec0cu, 0x7120ec28u,
    0x7120ec44u, 0x7120ec60u, 0x7120ec7cu, 0x7120ec98u
};
#define SCAN_CH    0x71286ab0u
#define TUNED      0x71248f7cu

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)t.tv_nsec / 1000ULL;
}

static int gpio_write(const char *path, const char *v)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    int ok = fd >= 0 && write(fd, v, 1) == 1;
    if (fd >= 0) close(fd);
    return ok ? 0 : -1;
}

static int power_on(const char *pin)
{
    char v = '1';
    int fd = open(pin, O_RDWR | O_CLOEXEC);
    if (fd < 0) return 0;
    int off = pread(fd, &v, 1, 0) == 1 && v == '0';
    if (off) (void)pwrite(fd, "1", 1, 0);
    close(fd);
    return off;
}

static int agent_set(const char *prop, const char *svc, int on, int ms)
{
    char v[PROP_VALUE_MAX];
    if (__system_property_set(prop, on ? "1" : "0") != 0) return -1;
    for (int t = 0;; t += 50) {
        if (__system_property_get(svc, v) > 0 && strcmp(v, on ? "running" : "stopped") == 0) return 0;
        if (t >= ms) return -1;
        usleep(50000);
    }
}

void iqcap_gfsk_back(void)
{
    (void)__system_property_set(GFSK_AGENT, "1");
}

int iqcap_gfsk_quiet(void)
{
    if (agent_set(GFSK_AGENT, GFSK_AGENT_SVC, 0, 500) == 0 &&
        gpio_write(PATH_GFSK_RESET, "0") == 0 &&
        gpio_write(PATH_GFSK_AMP, "1") == 0 &&
        gpio_write(PATH_GFSK_SYNC, "0") == 0) {
        return 0;
    }
    iqcap_gfsk_back();
    return -1;
}

static int usb_find(int vendor, int product, char path[64])
{
    DIR *d = opendir(PATH_USB_SYSFS);
    path[0] = 0;
    for (struct dirent *e; d && !path[0] && (e = readdir(d));) {
        long v[4];
        static const char *const F[4] = { "idVendor", "idProduct", "busnum", "devnum" };
        if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
        for (int i = 0; i < 4; i++) {
            char p[300], b[16] = "";
            snprintf(p, sizeof(p), PATH_USB_SYSFS "/%s/%s", e->d_name, F[i]);
            int fd = open(p, O_RDONLY | O_CLOEXEC);
            ssize_t n = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
            if (fd >= 0) close(fd);
            v[i] = n > 0 ? strtol(b, NULL, i < 2 ? 16 : 10) : -1;
        }
        if (v[0] == vendor && v[1] == product) {
            snprintf(path, 64, PATH_USB_NODES "/%03ld/%03ld", v[2], v[3]);
        }
    }
    if (d) closedir(d);
    return path[0] != 0;
}

static int usb_wait(int vendor, int product, int ms, const volatile sig_atomic_t *stop)
{
    uint64_t end = now_us() + (uint64_t)ms * 1000ULL;
    do {
        char path[64];
        if (usb_find(vendor, product, path)) {
            int fd = open(path, O_RDWR | O_CLOEXEC);
            unsigned iface = 0;
            if (fd >= 0 && (product == 0x1020 || ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) == 0)) {
                return fd;
            }
            if (fd >= 0) close(fd);
        }
        usleep(50000);
    } while (now_us() < end && !(stop && *stop));
    return -1;
}

static int usb_bulk(int fd, int ep, const void *data, unsigned len, unsigned ms)
{
    struct usbdevfs_bulktransfer b = { .ep = (unsigned)ep, .len = len, .timeout = ms, .data = (void *)data };
    return ioctl(fd, USBDEVFS_BULK, &b);
}

static uint8_t *slurp(const char *path, size_t max, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    uint8_t *b = fd >= 0 ? (uint8_t *)calloc(1, max + 4) : NULL;
    ssize_t n = 0;
    *len = 0;
    while (b && *len <= max && (n = read(fd, b + *len, max + 1 - *len)) > 0) *len += (size_t)n;
    if (fd >= 0) close(fd);
    if (b && n >= 0 && *len && *len <= max) return b;
    free(b);
    return NULL;
}

#define RESET_MS 120                /* long enough for the supply to fall; 20 ms was not always (OpenOFDM) */

static int radio_reset(int ms)
{
    int fd = open(PATH_RADIO_RESET, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int ok = write(fd, "0", 1) == 1;
    (void)power_on(PATH_RADIO_POWER_1);
    (void)power_on(PATH_RADIO_POWER_2);
    iqcap_hold_ms(RESET_MS);
    ok &= write(fd, "1", 1) == 1;
    close(fd);
    char path[64];
    int there = 1;
    for (int i = 0; i <= ms / 20 && (there = usb_find(0x2ca3, 0x1020, path)); i++) usleep(20000);
    return ok && !there ? 0 : -1;       /* still there: it was not reset */
}

int iqcap_radio_put_back(void *ctx, int attempt)
{
    (void)ctx;
    iqcap_gfsk_back();
    (void)agent_set(SDRS_AGENT, SDRS_AGENT_SVC, 0, attempt ? AGENT_TIMEOUT_MS : 500);
    /* DJI's service never beside a hooked radio: it would save the blank pairing we loaded over the real one. */
    /* The first try is short, as there may be 3 s for all, but gives the radio time to leave USB: a second one costs more. */
    if (radio_reset(attempt ? 2000 : 600) < 0) return -1;
    (void)agent_set(SDRS_AGENT, SDRS_AGENT_SVC, 1, 0);
    return 0;
}

void iqcap_radio_resume(void *ctx)
{
    (void)ctx;
    (void)agent_set(SDRS_AGENT, SDRS_AGENT_SVC, 1, 0);
}

int iqcap_radio_is_back(void *ctx)
{
    (void)ctx;
    char v[PROP_VALUE_MAX] = "";
    const int fd = usb_wait(0x2ca3, 0x1020, 25000, NULL);
    if (fd < 0) return 0;
    close(fd);
    return __system_property_get(SDRS_AGENT_SVC, v) > 0 && strcmp(v, "running") == 0;
}

static int send_bootloader(int fd)
{
    size_t n = 0;
    uint8_t *b = slurp(PATH_RADIO_FW "bootarea.img", 0x38000, &n), r[512];
    if (!b) return -1;
    uint32_t sum = 0, hello = 0x7c2a5260u, h[4] = { 0x7c2a5242u, (uint32_t)n };
    for (size_t i = 0; i + 3 < n; i += 4) { uint32_t w; memcpy(&w, b + i, 4); sum += w; }
    h[2] = sum; h[3] = h[0] + h[1] + sum;
    int ok = usb_bulk(fd, 0x01, &hello, 4, 2000) == 4 && usb_bulk(fd, 0x81, r, sizeof(r), 3000) > 0 && r[0] == 'D' &&
             usb_bulk(fd, 0x01, h, 16, 3000) == 16 && usb_bulk(fd, 0x81, r, sizeof(r), 3000) > 0 && r[0] == 'J' &&
             usb_bulk(fd, 0x01, b, (unsigned)n, 8000) == (int)n && usb_bulk(fd, 0x81, r, sizeof(r), 5000) > 0 && r[0] == 'I';
    free(b);
    return ok ? 0 : -1;
}

static int fastboot_wait(int fd, const char *want, unsigned ms)
{
    char r[513];
    for (int i = 0; i < 64; i++) {
        int n = usb_bulk(fd, 0x81, r, sizeof(r) - 1, ms);
        if (n < 4) return -1;
        r[n] = 0;
        if (strncmp(r, want, 4) == 0) return 0;
        if (strncmp(r, "INFO", 4) != 0) return -1;
    }
    return -1;
}

static int fb_send(int fd, const char *part, const uint8_t *b, size_t n)
{
    char c[80];
    snprintf(c, sizeof(c), "download:%08x", (unsigned)n);
    if (usb_bulk(fd, 0x01, c, (unsigned)strlen(c), 3000) < 0 || fastboot_wait(fd, "DATA", 5000) < 0) return -1;
    for (size_t o = 0; o < n;) {
        int k = usb_bulk(fd, 0x01, b + o, n - o > 16384 ? 16384 : (unsigned)(n - o), 10000);
        if (k <= 0) return -1;
        o += (size_t)k;
    }
    if (fastboot_wait(fd, "OKAY", 10000) < 0) return -1;
    if (!part) return 0;
    snprintf(c, sizeof(c), "flash:%s", part);
    return usb_bulk(fd, 0x01, c, (unsigned)strlen(c), 3000) < 0 ? -1 : fastboot_wait(fd, "OKAY", 15000);
}

static int console_open(void)
{
    int fd = open(PATH_RADIO_CONSOLE, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    struct termios t;
    if (fd < 0 || tcgetattr(fd, &t) < 0) { if (fd >= 0) close(fd); return -1; }
    cfmakeraw(&t);
    cfsetspeed(&t, B921600);
    t.c_cflag |= CLOCAL | CREAD;
    tcsetattr(fd, TCSANOW, &t);
    return fd;
}

/* 1 once the prompt is there. After a command that only does something the prompt counts after 20 ms of silence: its echo may
 * hold one too. word is the address of a read: its answer is known by its own line, so nothing is waited for after the prompt.
 * More than 550 words are read at every start. */
static int console_read_prompt(int fd, char *o, size_t n, int ms, const uint32_t *word)
{
    size_t k = 0;
    uint32_t v;
    uint64_t end = now_us() + (uint64_t)ms * 1000ULL;
    if (n > 0) o[0] = 0;
    while (now_us() < end) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 20) <= 0) {
            if (!word && k >= 2 && memcmp(o + k - 2, "] ", 2) == 0) return 1;
            continue;
        }
        ssize_t r = read(fd, o + k, n - 1 - k);
        if (r > 0) k += (size_t)r;
        if (k > n - 256) {
            memmove(o, o + k - 256, 256);
            k = 256;
        }
        o[k] = 0;
        if (word && iqcap_word_answer(o, *word, &v)) return 1;
    }
    return 0;
}

static int console_ask(int fd, char *o, size_t n, const char *cmd, const uint32_t *word)
{
    char line[256];
    int m = snprintf(line, sizeof(line), "%s\r", cmd);
    if (m <= 0 || (size_t)m >= sizeof(line)) return -1;
    tcflush(fd, TCIFLUSH);
    if (n > 0) o[0] = 0;
    if (write(fd, line, (size_t)m) != m) return -1;
    return console_read_prompt(fd, o, n, 600, word) ? 0 : -1;
}

static int console_cmd(int fd, char *o, size_t n, const char *cmd)
{
    return console_ask(fd, o, n, cmd, NULL);
}

static int tty_read_word(uint32_t addr, uint32_t *out_val, void *ctx)
{
    int tty = *(int *)ctx;
    char cmd[64], o[1024];
    snprintf(cmd, sizeof(cmd), "dw 0x%x 4", addr);
    if (console_ask(tty, o, sizeof(o), cmd, &addr) < 0) return -1;
    return iqcap_word_answer(o, addr, out_val) ? 0 : -1;
}

static int tty_set_word(int tty, uint32_t addr, uint32_t v)
{
    char cmd[64], o[512];
    snprintf(cmd, sizeof(cmd), "mw 0x%x 0x%08x", addr, v);
    return console_cmd(tty, o, sizeof(o), cmd);
}

typedef struct { int usb, tty; } boot_t;

static int boot_read_word(uint32_t addr, uint32_t *out, void *ctx) { return tty_read_word(addr, out, &((boot_t *)ctx)->tty); }
static int boot_set_word(uint32_t addr, uint32_t v, void *ctx) { return tty_set_word(((boot_t *)ctx)->tty, addr, v); }

static int boot_put(uint32_t at, const uint8_t *b, size_t n, void *ctx)
{
    const boot_t *boot = (const boot_t *)ctx;
    char cmd[96], o[1024];
    snprintf(cmd, sizeof(cmd), "mc 0x%x 0x%x 0x%x", IQCAP_DOWNLOAD, at, (unsigned)n);
    return fb_send(boot->usb, NULL, b, n) < 0 ? -1 : console_cmd(boot->tty, o, sizeof(o), cmd);
}

int iqcap_radio_load_unmodified(const char *hook_path, iqcap_second_t *second, iqcap_may_cb may, void *ctx,
                                const volatile sig_atomic_t *stop, char *errbuf, size_t errlen)
{
    if (errbuf && errlen) errbuf[0] = '\0';

    size_t n = 0;
    uint8_t *hook = slurp(hook_path, IQCAP_HOOK_MAX_BYTES, &n);
    if (!hook || n < IQCAP_HOOK_MIN_BYTES) {
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "cannot load hook %s", hook_path);
        return IQCAP_UNTOUCHED;
    }
    n = (n + 3u) & ~(size_t)3u;

    if (may(ctx, 1, errbuf, errlen) != 0) {
        free(hook);
        return IQCAP_UNTOUCHED;
    }
    if (agent_set(SDRS_AGENT, SDRS_AGENT_SVC, 0, AGENT_TIMEOUT_MS) < 0) {
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "failed stopping stock service (%s)", SDRS_AGENT);
        return IQCAP_UNTOUCHED;
    }
    /* Again: the service may have taken seconds to stop, and an aircraft armed since then loses its picture for good. */
    if (may(ctx, 1, errbuf, errlen) != 0) {
        free(hook);
        return IQCAP_UNTOUCHED;
    }
    if (radio_reset(2000) < 0) {
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "failed resetting Sparrow2 (%s)", PATH_RADIO_RESET);
        return -1;
    }
    int fd = usb_wait(0x2ca3, 0x0040, 8000, stop);
    if (fd < 0) {
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "Sparrow2 bootrom USB (2ca3:0040) did not appear");
        return -1;
    }
    if (send_bootloader(fd) < 0) {
        close(fd);
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "Sparrow2 bootloader handshake failed (%sbootarea.img)", PATH_RADIO_FW);
        return -1;
    }
    close(fd);
    fd = usb_wait(0x18d1, 0xd00d, 8000, stop);
    if (fd < 0) {
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "Sparrow2 fastboot USB (18d1:d00d) did not appear");
        return -1;
    }
    int tty = console_open();
    if (tty < 0) {
        int saved_errno = errno;
        close(fd);
        free(hook);
        if (errbuf && errlen) snprintf(errbuf, errlen, "failed opening console %s: %s", PATH_RADIO_CONSOLE, strerror(saved_errno));
        return -1;
    }

    char o[1024];
    int ok = 0, again = 0;
    for (int i = 0; i < 8 && !ok; i++) {
        if (write(tty, "\r", 1) != 1) break;
        ok = console_read_prompt(tty, o, sizeof(o), 300, NULL);
    }
    if (!ok) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "no bootloader prompt on %s", PATH_RADIO_CONSOLE);
        goto fail;
    }
    if (console_cmd(tty, o, sizeof(o), "mb 0x6110bcc9 0x57") < 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "console cmd failed: mb 0x6110bcc9 0x57");
        goto fail;
    }
    for (size_t i = 0; i < sizeof(STAGES) / sizeof(STAGES[0]); i++) {
        if (stop && *stop) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "aborted by signal before stage %s", STAGES[i].part);
            goto fail;
        }
        if (may(ctx, 0, errbuf, errlen) != 0) goto fail;
        size_t sn = 0;
        uint8_t *sb = slurp(STAGES[i].file, 0xfffffu, &sn);
        if (!sb) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "stage %s: slurp(%s) failed", STAGES[i].part, STAGES[i].file);
            goto fail;
        }
        int sr = fb_send(fd, STAGES[i].part, sb, sn);
        free(sb);
        if (sr < 0) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "stage %s (%s, %zu B): fb_send failed", STAGES[i].part, STAGES[i].file, sn);
            goto fail;
        }
    }

    /* VERBATIM I12 01.00.1600 GUARD: stock STAGES load volatile Sparrow2 RAM first;
     * verify ALL 10 AP+CP words BEFORE ANY PATCH/HOOK WRITE! */
    if (iqcap_verify_fw_words(tty_read_word, &tty, errbuf, errlen) != 0) goto fail;

    /* Load unmodified mods/analog radio_hook.bin (AP-only, zero custom firmware). */
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "mc 0x%x 0x%x 0x%x", IQCAP_DOWNLOAD, IQCAP_HOOK_AT,
             (unsigned)(n + 0xfffu) & ~0xfffu);
    if (fb_send(fd, NULL, hook, n) < 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "hook fb_send failed (%s, %zu B)", hook_path, n);
        goto fail;
    }
    if (console_cmd(tty, o, sizeof(o), cmd) < 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "console cmd failed: %s", cmd);
        goto fail;
    }

    for (size_t i = 0; i + 4 <= n && !(stop && *stop); i += (n / 8u) & ~3u) {
        uint32_t addr = IQCAP_HOOK_AT + (uint32_t)i;
        uint32_t w = 0, got = 0;
        memcpy(&w, hook + i, 4);
        if (tty_read_word(addr, &got, &tty) != 0) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "hook verify read failed at 0x%08x", addr);
            goto fail;
        }
        if (got != w) {
            if (errbuf && errlen) {
                snprintf(errbuf, errlen, "hook verify mismatch at 0x%08x: got 0x%08x, expected 0x%08x", addr, got, w);
            }
            goto fail;
        }
    }
    if (stop && *stop) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "aborted by signal during hook verify");
        goto fail;
    }
    if (second) {
        size_t sn = 0;
        uint8_t *image = slurp(second->path, 0xffffu, &sn);
        boot_t boot = { fd, tty };
        const iqcap_second_io_t io = { boot_read_word, boot_set_word, boot_put, stop, &boot };
        again = iqcap_load_second(&io, image, sn, second);
        free(image);
        if (again || (stop && *stop)) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "%s", again ? second->why : "aborted by signal at the second core");
            goto fail;
        }
    }
    for (size_t i = 0; i < IQCAP_BAND_COUNT; i++) {
        if (tty_set_word(tty, g_iqcap_band_words[i].addr, g_iqcap_band_words[i].ours) < 0) {
            if (errbuf && errlen) {
                snprintf(errbuf, errlen, "band[%zu] write failed at 0x%08x", i, g_iqcap_band_words[i].addr);
            }
            goto fail;
        }
    }
    uint32_t slot_v = 0;
    if (tty_set_word(tty, IQCAP_START_SLOT, IQCAP_HOOK_AT | 1u) < 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "START_SLOT write failed at 0x%08x", IQCAP_START_SLOT);
        goto fail;
    }
    if (tty_read_word(IQCAP_START_SLOT, &slot_v, &tty) != 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "START_SLOT verify read failed at 0x%08x", IQCAP_START_SLOT);
        goto fail;
    }
    if (slot_v != (IQCAP_HOOK_AT | 1u)) {
        if (errbuf && errlen) {
            snprintf(errbuf, errlen, "START_SLOT verify mismatch at 0x%08x: got 0x%08x, expected 0x%08x",
                     IQCAP_START_SLOT, slot_v, IQCAP_HOOK_AT | 1u);
        }
        goto fail;
    }
    for (size_t i = 0; i < sizeof(LK_AFTER_DATA) / sizeof(LK_AFTER_DATA[0]); i++) {
        snprintf(cmd, sizeof(cmd), "mb 0x%x 0x06", LK_AFTER_DATA[i]);
        if (console_cmd(tty, o, sizeof(o), cmd) < 0) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "console cmd failed: %s", cmd);
            goto fail;
        }
    }
    {
        size_t dn = 0;
        uint8_t *db = slurp(PATH_RADIO_FW_SET "dsp.img", 0xfffffu, &dn);
        if (!db) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "final trigger slurp(%sdsp.img) failed", PATH_RADIO_FW_SET);
            goto fail;
        }
        int dr = fb_send(fd, "modem-sparrow-dsp", db, dn);
        free(db);
        if (dr < 0) {
            if (errbuf && errlen) snprintf(errbuf, errlen, "final trigger fb_send(modem-sparrow-dsp, %zu B) failed", dn);
            goto fail;
        }
    }
    close(tty);
    close(fd);
    free(hook);

    fd = usb_wait(0x2ca3, 0x1020, 10000, stop);
    if (fd < 0) {
        if (errbuf && errlen) snprintf(errbuf, errlen, "Sparrow2 hooked USB (2ca3:1020) did not enumerate");
        return -1;
    }
    close(fd);
    return 0;

fail:
    if (tty >= 0) close(tty);
    if (fd >= 0) close(fd);
    free(hook);
    if (errbuf && errlen && errbuf[0] == '\0') {
        snprintf(errbuf, errlen, "Sparrow2 hook load aborted before start");
    }
    return again && !(stop && *stop) ? IQCAP_LOAD_AGAIN : -1;
}

static int find_endpoints(int fd, int *ep_in, int *ep_out)
{
    uint8_t d[4096];
    ssize_t n = pread(fd, d, sizeof(d), 0);
    int ours = 0;
    *ep_in = *ep_out = 0;
    for (ssize_t i = 0; i + 2 <= n && d[i] >= 2 && i + d[i] <= n; i += d[i]) {
        if (d[i + 1] == 4 && d[i] >= 9) ours = d[i + 2] == IFACE && d[i + 3] == 0;
        if (d[i + 1] == 5 && d[i] >= 7 && ours && (d[i + 3] & 3) == 2) {
            if (d[i + 2] & 0x80) *ep_in = d[i + 2]; else *ep_out = d[i + 2];
        }
    }
    return (*ep_in && *ep_out) ? 0 : -1;
}

static int hook_read_word(int fd, int ep_in, int ep_out, uint32_t addr, uint32_t *out)
{
    req_t q = { HOOK_MAGIC, CMD_READ, { addr, 4, 0, 0 } };
    uint8_t b[1024];
    if (usb_bulk(fd, ep_out, &q, sizeof(q), 1000) != (int)sizeof(q)) return -1;
    if (usb_bulk(fd, ep_in, b, sizeof(b), 3000) != (int)sizeof(rsp_t)) return -1;
    if (usb_bulk(fd, ep_in, b, sizeof(b), 3000) != 4) return -1;
    memcpy(out, b, 4);
    return 0;
}

static int hook_cmd(int fd, int ep_in, int ep_out, uint32_t cmd, uint32_t a0, uint32_t *st)
{
    req_t q = { HOOK_MAGIC, cmd, { a0, 0, 0, 0 } };
    rsp_t r;
    uint8_t b[1024];
    if (usb_bulk(fd, ep_out, &q, sizeof(q), 1000) != (int)sizeof(q)) return -1;
    if (usb_bulk(fd, ep_in, b, sizeof(b), 3000) != (int)sizeof(r)) return -1;
    memcpy(&r, b, sizeof(r));
    if (r.magic != HOOK_MAGIC || r.cmd != cmd || r.len > sizeof(b)) return -1;
    for (uint32_t g = 0; g < r.len;) {
        int n = usb_bulk(fd, ep_in, b, sizeof(b), 3000);
        if (n <= 0) return -1;
        g += (uint32_t)n;
    }
    if (st) *st = r.status;
    return 0;
}

static int gain_known_usb(int fd, int ep_in, int ep_out)
{
    uint32_t v = 0;
    for (int i = 0; i < 5; i++) {
        if (hook_read_word(fd, ep_in, ep_out, GAIN_TBL[i].addr, &v) < 0 ||
            (v & 0xffffu) != (GAIN_TBL[i].a & 0xffffu)) return 0;
        if (hook_read_word(fd, ep_in, ep_out, GAIN_TBL[i].addr + 4u, &v) < 0 ||
            (v & ~0xffu) != (GAIN_TBL[i].b & ~0xffu)) return 0;
    }
    for (int i = 0; i < 8; i++) {
        if (hook_read_word(fd, ep_in, ep_out, DC_TBL[i], &v) < 0 ||
            (v & ~(DC_STOCK | 1u))) return 0;
    }
    return 1;
}

static int set_fixed_gain_idle(int fd, int ep_in, int ep_out, int db)
{
    struct { req_t q; uint32_t w[19][2]; } m;
    rsp_t r;
    uint32_t g = (uint8_t)(int8_t)db;
    unsigned n = 0;
    for (int i = 0; i < 5; i++) {
        m.w[n][0] = GAIN_TBL[i].addr;      m.w[n++][1] = (GAIN_TBL[i].a & 0xffffu) | (g << 16) | (g << 24);
        m.w[n][0] = GAIN_TBL[i].addr + 4u; m.w[n++][1] = (GAIN_TBL[i].b & ~0xffu) | g;
    }
    for (int i = 0; i < 8; i++) {
        m.w[n][0] = DC_TBL[i]; m.w[n++][1] = DC_TRACK;
    }
    m.w[n][0] = SEARCH_WORD; m.w[n++][1] = SEARCH_STOCK;
    m.q = (req_t){ HOOK_MAGIC, CMD_WRITE, { n, 0, 0, 0 } };
    if (usb_bulk(fd, ep_out, &m, sizeof(m), 1000) != (int)sizeof(m)) return -1;
    if (usb_bulk(fd, ep_in, &r, sizeof(r), 3000) != (int)sizeof(r)) return -1;
    return (r.magic == HOOK_MAGIC && r.cmd == CMD_WRITE && r.status == n) ? 0 : -1;
}

/* 0 when the radio listens away from O4's channels. *seen: the search list's first word as last read. */
static int park_search(int fd, int ep_in, int ep_out, int wait_ms, uint32_t ours, uint32_t *seen,
                       const volatile sig_atomic_t *stop)
{
    static const struct { req_t q; uint32_t w[4][2]; } m = {
        { HOOK_MAGIC, CMD_WRITE, { 4, 0, 0, 0 } },
        { { SCAN_CH, 0x00040000u | PARK_CH }, { 0x71286ab8u, (PARK_CH << 16) | 1u },
          { 0x71286ac4u, 0x00040000u | PARK_CH }, { 0x71286ac8u, 0x00050000u | PARK_CH } }
    };
    uint64_t end = now_us() + (uint64_t)wait_ms * 1000ULL;
    while (now_us() < end && !(stop && *stop)) {
        uint32_t v = 0;
        if (hook_read_word(fd, ep_in, ep_out, SCAN_CH, &v) == 0) {
            rsp_t r;
            *seen = v;
            switch (iqcap_park_next(v)) {
            case IQCAP_PARK_WRITE:
                (void)usb_bulk(fd, ep_out, &m, sizeof(m), 1000);
                (void)usb_bulk(fd, ep_in, &r, sizeof(r), 3000);
                break;
            case IQCAP_PARK_CHECK:
                if (hook_read_word(fd, ep_in, ep_out, TUNED, &v) == 0 && iqcap_park_tuned(v, ours)) return 0;
                break;
            case IQCAP_PARK_WAIT:
                break;
            }
        }
        usleep(500);
    }
    return -1;
}

static struct usbdevfs_urb g_in_urbs[URBS];
static struct usbdevfs_urb g_out_urb;

typedef struct {
    int fd;
    int ep_in;
    int ep_out;
    req_t out_req;
    uint8_t *buf;      /* URBS * RADIO_FRAME_MAX */
    unsigned head;     /* next IN URB index to complete */
    unsigned pos;
    unsigned len;
    int have;
    int queued;
    int out_busy;
    uint64_t urbs_reaped;
} iq_stream_t;

static int urb_submit(int fd, struct usbdevfs_urb *u, int ep, void *data, int len)
{
    memset(u, 0, sizeof(*u));
    u->type = USBDEVFS_URB_TYPE_BULK;
    u->endpoint = (unsigned char)ep;
    u->buffer = data;
    u->buffer_length = len;
    return ioctl(fd, USBDEVFS_SUBMITURB, u);
}

static int submit_in(iq_stream_t *s, unsigned i)
{
    if (urb_submit(s->fd, &g_in_urbs[i], s->ep_in,
                   s->buf + (size_t)i * RADIO_FRAME_MAX, (int)RADIO_FRAME_MAX) < 0) {
        return -1;
    }
    s->queued++;
    return 0;
}

static struct usbdevfs_urb *reap_urb(iq_stream_t *s, int ms, const volatile sig_atomic_t *stop)
{
    for (;;) {
        struct usbdevfs_urb *u = NULL;
        if (ioctl(s->fd, USBDEVFS_REAPURBNDELAY, &u) == 0) {
            if (u == &g_out_urb) {
                s->out_busy = 0;
            } else {
                s->queued--;
                s->urbs_reaped++;
            }
            return u;
        }
        if (errno != EAGAIN) return NULL;
        if (stop && *stop) return NULL;
        struct pollfd p = { .fd = s->fd, .events = POLLOUT };
        int pr = poll(&p, 1, ms);
        if (pr <= 0 || (p.revents & ~POLLOUT)) return NULL;
    }
}

static void queue_stop(iq_stream_t *s)
{
    for (int i = 0; i < URBS; i++) (void)ioctl(s->fd, USBDEVFS_DISCARDURB, &g_in_urbs[i]);
    if (s->out_busy) (void)ioctl(s->fd, USBDEVFS_DISCARDURB, &g_out_urb);
    while ((s->queued > 0 || s->out_busy) && reap_urb(s, 500, NULL)) { }
}

static int ask_req(iq_stream_t *s, const req_t *q)
{
    if (s->out_busy) return -1;
    s->out_req = *q;
    if (urb_submit(s->fd, &g_out_urb, s->ep_out, &s->out_req, (int)sizeof(s->out_req)) < 0) {
        return -1;
    }
    s->out_busy = 1;
    return 0;
}

static int read_exact(iq_stream_t *s, void *dst, unsigned n, const volatile sig_atomic_t *stop)
{
    uint8_t *o = (uint8_t *)dst;
    while (n > 0) {
        if (s->have && s->pos < s->len) {
            unsigned c = s->len - s->pos < n ? s->len - s->pos : n;
            memcpy(o, s->buf + (size_t)((s->head + URBS - 1u) % URBS) * RADIO_FRAME_MAX + s->pos, c);
            o += c;
            n -= c;
            s->pos += c;
            continue;
        }
        if (s->have) {
            s->have = 0;
            if (submit_in(s, (s->head + URBS - 1u) % URBS) < 0) return -1;
        }
        struct usbdevfs_urb *u = reap_urb(s, 1000, stop);
        if (!u || u->status != 0) return -1;
        if (u == &g_out_urb) continue;
        if (u != &g_in_urbs[s->head]) return -1;
        s->len = (unsigned)u->actual_length;
        s->pos = 0;
        s->have = 1;
        s->head = (s->head + 1u) % URBS;
    }
    return 0;
}

static int capture_chunk(iq_stream_t *s, const req_t *q, const req_t *next,
                         uint8_t *fbuf, FILE *out, uint64_t target_samples,
                         uint64_t *got_samples, uint64_t *lost_samples,
                         uint64_t *paused_samples, const volatile sig_atomic_t *stop)
{
    rsp_t r;
    if (read_exact(s, &r, (unsigned)sizeof(r), stop) < 0 ||
        r.magic != HOOK_MAGIC || r.cmd != CMD_IQ_STREAM_PACKED) {
        return -1;
    }
    uint32_t nf = IQP_STATUS_N(r.status);
    uint32_t fmt = IQP_STATUS_FMT(r.status);
    uint32_t fbytes = nf * 8u + (uint32_t)sizeof(struct iqp_frame_hdr);
    if (fmt != IQP_FMT_IQ8X4 || fbytes > RADIO_FRAME_MAX) return -1;
    if (next && ask_req(s, next) < 0) return -1;

    int want_stats = (*got_samples < target_samples);
    for (uint32_t i = 0; i < q->a[0]; i++) {
        if (read_exact(s, fbuf, fbytes, stop) < 0) return -1;
        struct iqp_frame_hdr fh;
        memcpy(&fh, fbuf, sizeof(fh));
        if (fh.magic != IQP_MAGIC || (fh.fmt & IQP_FMT_MASK) != IQP_FMT_IQ8X4 ||
            (uint32_t)fh.n * 8u + (uint32_t)sizeof(fh) > fbytes) {
            return -1;
        }
        if (*got_samples < target_samples) {
            uint32_t ns = fh.n;
            if (*got_samples + ns > target_samples) ns = (uint32_t)(target_samples - *got_samples);
            if (ns > 0) {
                size_t wr = fwrite(fbuf + sizeof(fh), 8u, ns, out);
                *got_samples += (uint64_t)wr;
                if (wr != ns) return -1;
            }
        }
    }

    struct iqp_stats st;
    if (read_exact(s, &st, (unsigned)sizeof(st), stop) < 0 || st.magic != IQP_STATS_MAGIC) {
        return -1;
    }
    if (want_stats) {
        *lost_samples += st.lost;
        *paused_samples += st.paused;
    }
    return 0;
}

int iqcap_radio_open_hooked(int *ep_in, int *ep_out, const volatile sig_atomic_t *stop)
{
    int fd = usb_wait(0x2ca3, 0x1020, 5000, stop);
    if (fd < 0) return -1;
    int ein = 0, eout = 0;
    unsigned iface = IFACE;
    if (find_endpoints(fd, &ein, &eout) < 0 ||
        ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0 ||
        hook_cmd(fd, ein, eout, CMD_PING, 0, NULL) < 0) {
        close(fd);
        return -1;
    }
    if (ep_in) *ep_in = ein;
    if (ep_out) *ep_out = eout;
    return fd;
}

/* A request whose answer brings data, `cap` bytes at most. The data's length, or -1. */
static int hook_data(int fd, int ep_in, int ep_out, const req_t *q, uint32_t *st, void *dst, unsigned cap)
{
    rsp_t r;
    uint8_t b[1024];
    if (usb_bulk(fd, ep_out, q, sizeof(*q), 1000) != (int)sizeof(*q) ||
        usb_bulk(fd, ep_in, b, sizeof(b), 3000) != (int)sizeof(r)) return -1;
    memcpy(&r, b, sizeof(r));
    if (r.magic != HOOK_MAGIC || r.cmd != q->cmd || r.len > cap || r.len >= sizeof(b)) return -1;
    if (r.len > 0 && usb_bulk(fd, ep_in, b, sizeof(b), 3000) != (int)r.len) return -1;
    memcpy(dst, b, r.len);
    if (st) *st = r.status;
    return (int)r.len;
}

int iqcap_radio_ping(int fd, int ep_in, int ep_out, uint32_t *proto, uint32_t *words, unsigned cap)
{
    const req_t q = { HOOK_MAGIC, CMD_PING, { 0, 0, 0, 0 } };
    const int n = hook_data(fd, ep_in, ep_out, &q, proto, words, cap * 4u);
    return n < 0 ? -1 : n / 4;
}

int iqcap_radio_check_image(int fd, int ep_in, int ep_out, const char *path, char *errbuf, size_t errlen)
{
    /* Less than a USB packet: the end of each part is the end of its transfer. */
    enum { PART = 1000 };
    size_t n = 0, at = 0;
    uint8_t *want = slurp(path, IQCAP_HOOK_MAX_BYTES, &n);
    int ok = want != NULL;
    if (!ok) snprintf(errbuf, errlen, "cannot read " IQCAP_OWN_HOOK_NAME " again -- restoring O4");
    while (ok && at < n) {
        uint8_t got[PART];
        const unsigned len = n - at < PART ? (unsigned)(n - at) : PART;
        const req_t q = { HOOK_MAGIC, CMD_READ, { IQCAP_HOOK_AT + (uint32_t)at, len, 0, 0 } };
        if (hook_data(fd, ep_in, ep_out, &q, NULL, got, len) != (int)len) {
            snprintf(errbuf, errlen, "the program in the radio cannot be read back -- restoring O4");
            ok = 0;
            break;
        }
        for (unsigned i = 0; ok && i < len; i++) {
            if (got[i] == want[at + i]) continue;
            snprintf(errbuf, errlen, "the program in the radio differs from " IQCAP_OWN_HOOK_NAME " at byte %zu "
                     "-- restoring O4", at + i);
            ok = 0;
        }
        at += len;
    }
    free(want);
    return ok ? 0 : -1;
}

int iqcap_radio_park_and_tune(int fd, int ep_in, int ep_out, uint32_t freq_mhz, int gain_db,
                              const volatile sig_atomic_t *stop, char *errbuf, size_t errlen)
{
    if (freq_mhz < 5470u || freq_mhz > 5969u) {
        snprintf(errbuf, errlen, "%u MHz is outside the radio's band", freq_mhz);
        return -1;
    }
    uint32_t tune_st = 1, seen = 0;
    uint32_t ch_code = 2284u + (freq_mhz - 5470u);
    if (park_search(fd, ep_in, ep_out, 4000, ch_code, &seen, stop) < 0) {
        snprintf(errbuf, errlen, "the radio still searches for O4 aircraft (search word 0x%08x)", seen);
        return -1;
    }
    int ready = 0;
    for (int i = 0; i < 50 && !(stop && *stop); i++) {
        if (gain_known_usb(fd, ep_in, ep_out)) { ready = 1; break; }
        usleep(100000);
    }
    if (!ready || set_fixed_gain_idle(fd, ep_in, ep_out, gain_db) < 0) {
        snprintf(errbuf, errlen, "%s", ready ? "the gain could not be set" : "unknown gain table");
        return -1;
    }
    for (int i = 0; i < 5; i++) {
        if (hook_cmd(fd, ep_in, ep_out, CMD_TUNE, ch_code, &tune_st) == 0 && tune_st == 0) break;
    }
    if (tune_st != 0) snprintf(errbuf, errlen, "tuning to %u MHz failed", freq_mhz);
    return tune_st == 0 ? 0 : -1;
}

int iqcap_child_capture(const iqcap_run_cfg_t *cfg, const volatile sig_atomic_t *stop)
{
    int ep_in = 0, ep_out = 0;
    int fd = iqcap_radio_open_hooked(&ep_in, &ep_out, stop);
    if (fd < 0) return 1;
    char err[160] = "";
    if (iqcap_radio_park_and_tune(fd, ep_in, ep_out, cfg->freq_mhz, cfg->gain_db, stop, err, sizeof(err)) < 0) {
        fprintf(stderr, "%s\n", err);
        close(fd);
        return 1;
    }

    /* Raw IQP_FMT_IQ8X4: IQP_F_FAST_GAIN explicitly OFF, IQP_F_CP_OFFLOAD explicitly OFF! */
    uint32_t flags = IQP_F_CACHED | IQP_F_HOLD | IQP_F_FOUR | IQP_F_BW(cfg->bw_code) | IQP_F_KEEP;
    if (cfg->bw_code == 5u) flags |= IQP_F_STRIDE(4u);
    uint32_t samps_per_frame = (RADIO_FRAME_MAX - 1024u - (unsigned)sizeof(struct iqp_frame_hdr)) / 8u;
    uint64_t target_samples = (uint64_t)cfg->dur_ms * 15360ULL;

    FILE *out = fopen(cfg->out_path, "wb");
    if (!out) { close(fd); return 1; }
    void *iobuf = malloc(1024u * 1024u);
    if (iobuf) setvbuf(out, (char *)iobuf, _IOFBF, 1024u * 1024u);

    fiq1_hdr_t hdr;
    fiq1_hdr_init(&hdr, FIQ1_RATE_SPARROW2, cfg->freq_mhz, cfg->bw_code,
                  FIQ1_FMT_IQ8X4, 0x0Fu, cfg->gain_db);
    hdr.capture_unix_s = (uint64_t)time(NULL);
    if (fwrite(&hdr, 1, sizeof(hdr), out) != sizeof(hdr)) {
        fclose(out);
        free(iobuf);
        close(fd);
        return 1;
    }

    iq_stream_t *s = (iq_stream_t *)calloc(1, sizeof(*s));
    uint8_t *fbuf = (uint8_t *)malloc(RADIO_FRAME_MAX);
    if (!s || !fbuf) {
        fclose(out);
        free(iobuf);
        free(fbuf);
        free(s);
        close(fd);
        return 1;
    }
    s->fd = fd;
    s->ep_in = ep_in;
    s->ep_out = ep_out;
    s->buf = (uint8_t *)malloc((size_t)URBS * RADIO_FRAME_MAX);
    if (!s->buf) {
        fclose(out);
        free(iobuf);
        free(fbuf);
        free(s);
        close(fd);
        return 1;
    }

    uint64_t got_samples = 0, lost_samples = 0, paused_samples = 0;
    int ok = 1;
    int disarmed = 0;

    for (unsigned i = 0; i < URBS; i++) {
        if (submit_in(s, i) < 0) { ok = 0; break; }
    }

    req_t first = { HOOK_MAGIC, CMD_IQ_STREAM_PACKED, { CHUNK_FRAMES, 0x0fu, samps_per_frame, flags } };
    req_t more = first;
    more.a[3] |= IQP_F_CONTINUE;
    req_t last = first;
    last.a[0] = 1u;
    last.a[3] = (last.a[3] | IQP_F_CONTINUE) & ~IQP_F_KEEP;
    req_t q = first;

    if (ok && ask_req(s, &q) < 0) ok = 0;

    while (ok && got_samples < target_samples && !(stop && *stop)) {
        uint64_t after_q = got_samples + (uint64_t)q.a[0] * samps_per_frame;
        if (after_q < target_samples) {
            if (capture_chunk(s, &q, &more, fbuf, out, target_samples,
                              &got_samples, &lost_samples, &paused_samples, stop) < 0) {
                ok = 0;
            } else {
                q = more;
            }
        } else {
            if (capture_chunk(s, &q, &last, fbuf, out, target_samples,
                              &got_samples, &lost_samples, &paused_samples, stop) < 0 ||
                capture_chunk(s, &last, NULL, fbuf, out, target_samples,
                              &got_samples, &lost_samples, &paused_samples, stop) < 0) {
                ok = 0;
            }
            disarmed = 1;
            break;
        }
    }

    if (ok && !disarmed) {
        (void)capture_chunk(s, &q, &last, fbuf, out, target_samples,
                            &got_samples, &lost_samples, &paused_samples, NULL);
        (void)capture_chunk(s, &last, NULL, fbuf, out, target_samples,
                            &got_samples, &lost_samples, &paused_samples, NULL);
    }

    queue_stop(s);

    hdr.total_samples = got_samples;
    hdr.lost_samples = lost_samples;
    hdr.paused_samples = paused_samples;
    fseek(out, 0, SEEK_SET);
    (void)fwrite(&hdr, 1, sizeof(hdr), out);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    free(iobuf);
    free(fbuf);

    printf("captured=%llu B (%llu samples, %.2f ms, urbs=%llu, lost=%llu)\n",
           (unsigned long long)(got_samples * 8ULL),
           (unsigned long long)got_samples,
           (double)got_samples / 15360.0,
           (unsigned long long)s->urbs_reaped,
           (unsigned long long)lost_samples);
    fflush(stdout);

    (void)hook_cmd(fd, ep_in, ep_out, CMD_TUNE, PARK_CH, NULL);
    close(fd);
    /* Free URB buffer only after close(fd) so kernel cannot DMA into freed memory. */
    free(s->buf);
    free(s);
    return got_samples > 0 ? 0 : 1;
}

#else /* !__ANDROID__ host build stub */

#include <signal.h>

void iqcap_gfsk_back(void) {}
int  iqcap_gfsk_quiet(void) { return 0; }
int  iqcap_radio_put_back(void *ctx, int attempt) { (void)ctx; (void)attempt; return -1; }
int  iqcap_radio_is_back(void *ctx) { (void)ctx; return 0; }
void iqcap_radio_resume(void *ctx) { (void)ctx; }
int  iqcap_radio_load_unmodified(const char *hook_path, iqcap_second_t *second, iqcap_may_cb may, void *ctx,
                                 const volatile sig_atomic_t *stop, char *errbuf, size_t errlen)
{
    (void)hook_path; (void)second; (void)may; (void)ctx; (void)stop;
    if (errbuf && errlen) snprintf(errbuf, errlen, "hardware capture unavailable on host build");
    return -1;
}
int  iqcap_radio_open_hooked(int *ep_in, int *ep_out, const volatile sig_atomic_t *stop)
{
    (void)ep_in; (void)ep_out; (void)stop;
    return -1;
}
int  iqcap_radio_ping(int fd, int ep_in, int ep_out, uint32_t *proto, uint32_t *words, unsigned cap)
{
    (void)fd; (void)ep_in; (void)ep_out; (void)proto; (void)words; (void)cap;
    return -1;
}
int  iqcap_radio_check_image(int fd, int ep_in, int ep_out, const char *path, char *errbuf, size_t errlen)
{
    (void)fd; (void)ep_in; (void)ep_out; (void)path; (void)errbuf; (void)errlen;
    return -1;
}
int  iqcap_radio_park_and_tune(int fd, int ep_in, int ep_out, uint32_t freq_mhz, int gain_db,
                               const volatile sig_atomic_t *stop, char *errbuf, size_t errlen)
{
    (void)fd; (void)ep_in; (void)ep_out; (void)freq_mhz; (void)gain_db; (void)stop; (void)errbuf; (void)errlen;
    return -1;
}
int  iqcap_child_capture(const iqcap_run_cfg_t *cfg, const volatile sig_atomic_t *stop)
{
    (void)cfg; (void)stop;
    return 1;
}

#endif
