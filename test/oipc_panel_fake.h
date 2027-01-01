/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * A made-up Goggles 3 panel, decoder and 2D unit behind the names of DJI's libraries (see oipc_panel_fake.c).
 */
#ifndef OIPC_PANEL_FAKE_H
#define OIPC_PANEL_FAKE_H

#include <stdint.h>

/* What is asked of the panel, by name, for the record and for dying at one of them */
enum { FAKE_OPEN = 1, FAKE_OFF, FAKE_ON, FAKE_TIMING, FAKE_MODE, FAKE_SYNC, FAKE_PUSH, FAKE_DRAW };

#define FAKE_LOG 4096u
#define FAKE_OWN_H 2135u
#define FAKE_OWN_V 1112u

/* The panel outlives the programs: with OIPC_FAKE_PANEL set this is a file that all of them map */
struct fake_panel {
    uint32_t said[13];       /* the timing as the driver tells it */
    uint32_t h, v;           /* the one it really runs with; 0: it stands still */
    uint32_t mode;           /* 0: DJI's, 1000: a timing of one's own */
    uint32_t on;
    double sync;             /* one vertical sync, us of CLOCK_MONOTONIC */
    double off_at;           /* when the output went off */
    uint32_t deaf;           /* so many new timings are not taken, though the driver says so */
    uint32_t refuse;         /* so many new timings are refused */
    uint32_t refuse_mode;    /* the same for DJI's own */
    uint32_t refuse_init;    /* so many times the library does not start */
    uint32_t refuse_display; /* and so many times the display does not open, though its device did */
    uint32_t kill_op, kill_nth, kill_after; /* the program dies with SIGKILL at the n-th call of this; 0: of any */
    uint32_t left;           /* it was not DJI's timing, or the output was off, when the program died */
    uint32_t calls;
    struct { int pid; uint32_t op; double t; } log[FAKE_LOG];
};

extern struct fake_panel *fake_panel_state;
void fake_panel_boot(void);  /* DJI's own timing, output on, nothing recorded */

/* How the made-up hardware behaves; set before the first call */
struct fake_conf {
    unsigned decode_us;      /* a picture in the decoder: at least, */
    unsigned decode_more_us; /* up to so much more, */
    unsigned decode_late_us; /* and one in ten up to so much on top */
    unsigned copy_us;        /* a call of the 2D unit: fixed, */
    double copy_row_us;      /* and for each row; */
    unsigned copy_late_us;   /* one in 100 up to so much more */
    unsigned wake_us;        /* a thread that waits for the sync wakes up to so much later, */
    unsigned wake_late_us;   /* and one time in 20 up to so much */
    unsigned latch_us;       /* a picture handed over later than this before the sync waits for the next */
    int scan_rows;           /* look at every n-th row as the panel reads it; 0: not at all */
    int no_sync;             /* the library has no call to wait for the sync */
    unsigned sync_lasts;     /* that call works so many times, then it fails for good */
    int no_2d;
    int no_2d_shown;         /* the 2D unit refuses to write into the picture that is on the panel */
};
extern struct fake_conf fake_conf;

struct fake_seen {
    unsigned decoded;
    unsigned starved;        /* the decoder had no free buffer */
    unsigned draws;
    unsigned raced;          /* the 2D unit wrote rows of the shown picture while the panel read them */
    unsigned torn;           /* refreshes that showed rows of two pictures within one strip */
    unsigned refreshes;
    unsigned overrun;        /* the 2D unit was asked for rows that are not there */
    unsigned pushes;
};
extern struct fake_seen fake_seen;

/* What the panel shows, as it reads it: called for the rows looked at, with the number of the decoded picture (UINT32_MAX:
 * nothing was written there yet) and the row it came from */
extern void (*fake_on_row)(unsigned refresh, int row, uint32_t number, int from_row, double t);
/* Rows that the 2D unit writes: from which picture (its first row's number and row, and how many it has), and where to */
extern void (*fake_on_copy)(uint32_t number, int from_row, int from_rows, int to_row, int rows);
/* The strips of a picture, to tell a torn strip: rows of the panel where each begins, and the end. n 0: none */
extern int fake_strip_n, fake_strip_row[9];

double fake_now(void);
void fake_sleep_to(double t);
int fake_panel_own(void);     /* DJI's timing, and the output is on */
int fake_panel_touched(void); /* was it ever asked to change? */
double fake_panel_hz(void);
/* When the panel last began a refresh before t, and its period (0: it stands still) */
double fake_sync_before(double t, double *period);

#endif
