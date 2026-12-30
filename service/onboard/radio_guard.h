/*
 * radio_guard.h -- who may use the goggles' own radio, when it has to stop, and how DJI's firmware gets back.
 *
 * One process at a time has the radio. It holds two locks: ours (radio.lock in the mod's run directory) and the Analog
 * mod's service.lock. Before the radio is touched a second process is started, the guardian. It has the same locks and
 * is the one that puts DJI's firmware back, whatever ended the first process: a normal stop, a crash, SIGKILL or a
 * hang. The locks are free only after that, so the next receiver cannot load the radio in the middle of a restore.
 * If the guardian itself was killed, the first process does it, with the locks still taken, once the guardian is
 * certainly dead: never both at the same time.
 *
 * The file "radio" in the Analog mod's directory (this boot's id) says that the radio is not DJI's. It goes away only
 * when DJI's firmware answered again. If both processes are killed, Analog's part in DJI's UI sees the file without a
 * lock and does the restore.
 *
 * Nothing here touches hardware: what does is passed in, so all of it runs in the host tests.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef OIPC_RADIO_GUARD_H
#define OIPC_RADIO_GUARD_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* ---- the temperature of the goggles' processor ---- */

#define OIPC_SOC_MONITOR   "/sys/devices/platform/soc/f8100000.apb/f8046000.omc"
#define OIPC_SOC_SENSORS   8
#define OIPC_HEAT_BLIND_MS 15000 /* no reading for this long: stop */
#define OIPC_HEAT_STUCK_MS 60000 /* every sensor unchanged for this long: it does not measure */

typedef enum { OIPC_HEAT_OK = 0, OIPC_HEAT_WARM, OIPC_HEAT_HOT, OIPC_HEAT_UNKNOWN } oipc_heat;

typedef struct {
    const char *dir;
    int warm_c, hot_c;
    int c;                          /* the hottest sensor of the last good reading */
    int milli[OIPC_SOC_SENSORS], n;
    int hot_seen;
    int64_t good_ms, changed_ms;
} oipc_heat_watch;

/* Millidegrees of each sensor. Returns how many there are; 0 when the monitor is missing or stopped (it then keeps
 * showing its last values). */
int oipc_soc_read(const char *dir, int milli[OIPC_SOC_SENSORS]);
void oipc_heat_init(oipc_heat_watch *w, const char *dir, int warm_c, int hot_c, int64_t now_ms);
/* HOT only from the second hot reading in a row, UNKNOWN only after the times above. */
oipc_heat oipc_heat_step(oipc_heat_watch *w, int64_t now_ms);

/* ---- an armed O4 aircraft ---- */

/* Analog's part in DJI's UI writes "flying" while an O4 aircraft is armed. Without that part running nobody would write
 * it, so its absence means nothing then. */
typedef enum { OIPC_AIRCRAFT_NONE = 0, OIPC_AIRCRAFT_ARMED, OIPC_AIRCRAFT_UNKNOWN } oipc_aircraft;
oipc_aircraft oipc_aircraft_state(const char *analog_dir, const char *run_root);

/* DJI's updater asks the 2.4 GHz module for its version about 16 s after power-on: leave it alone for a minute. */
#define OIPC_GFSK_UP_MS 60000
static inline int oipc_gfsk_may_stop(int64_t uptime_ms) { return uptime_ms >= OIPC_GFSK_UP_MS; }

/* ---- the radio ---- */

typedef struct {
    /* Reset the radio and start DJI's service, 0 when both went well. attempt 0 must be quick (about 1 s): tinkerglass
     * kills everything 3 s after it asked to stop. */
    int (*put_back)(void *ctx, int attempt);
    /* 1 once DJI's firmware answers, 0 when it did not in time. */
    int (*is_back)(void *ctx);
    /* After oipc_radio_untouched(): only start DJI's service again, which was stopped for a reset that never came. */
    void (*resume)(void *ctx);
    void *ctx;
    int load_ms, alive_ms;          /* limits below; 0: the defaults */
} oipc_radio_ops;

#define OIPC_RADIO_LOAD_MS  120000  /* from oipc_radio_begin to the first oipc_radio_alive */
#define OIPC_RADIO_ALIVE_MS 15000   /* between two of them */
#define OIPC_RADIO_CLAIM_MS 70000   /* longer than a restore with its second try */

typedef struct {
    int own_fd, analog_fd, pipe_fd;
    pid_t guardian;
    const oipc_radio_ops *ops;
    int untouched;
    char marker[512];
} oipc_radio;

void oipc_radio_init(oipc_radio *r);

/* Take our lock, waiting for a restore that still runs, and look whether another mod has the radio. */
int oipc_radio_claim(oipc_radio *r, const char *run_dir, const char *run_root, int wait_ms,
                     const volatile sig_atomic_t *stop, char *err, size_t errlen);
/* Before the radio is touched and before any thread is started. Takes over analog_fd (Analog's lock). */
int oipc_radio_begin(oipc_radio *r, const char *analog_dir, int analog_fd, const oipc_radio_ops *ops, char *err,
                     size_t errlen);
/* 0, or -1 when the guardian is gone: then stop. The caller ignores SIGPIPE. */
int oipc_radio_alive(oipc_radio *r);
/* The same question without a sign of life: the time limit stays the one of the load. */
int oipc_radio_guarded(const oipc_radio *r);
/* The radio was not reset after all, and will not be: it must not be reset at the end either, as an aircraft may use it. */
void oipc_radio_untouched(oipc_radio *r);
/* The radio goes back to DJI. Returns at once: the guardian does it and then frees the locks. If the guardian is gone,
 * this process does it before it returns. Without a guardian (the radio was not touched) only the locks are freed. */
void oipc_radio_end(oipc_radio *r);

#endif
