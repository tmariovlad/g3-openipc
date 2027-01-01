/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Time that only passes while all threads wait: then it jumps to when the first of them wants to go on. How fast or busy the
 * computer is does not matter to a test that runs so, and it does not wait for anything.
 *
 * For what is linked with --wrap of the calls below. Work takes no time, unless it sleeps for it. Whoever waits in another way, for a
 * mutex or for another process, holds the time up, so nobody may sleep with a mutex that others want. Each process has its
 * own time.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

extern int __real_pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
extern int __real_pthread_cond_signal(pthread_cond_t *);
extern int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
extern int __real_pthread_join(pthread_t, void **);

#define NEVER INT64_MAX

struct waiter {
    int64_t at;              /* ns, NEVER: only when somebody says so */
    const pthread_cond_t *c; /* and what it waits for, NULL: nothing else */
    pthread_cond_t cv;
    int woken, in_time;
    struct waiter *next;
};

static pthread_mutex_t g = PTHREAD_MUTEX_INITIALIZER;
static int64_t now = 1000000000000;
static int running = 1;
static struct waiter *first; /* in the order in which they came */

static void wake(struct waiter **w, int in_time)
{
    struct waiter *const x = *w;

    *w = x->next;
    x->woken = 1;
    x->in_time = in_time;
    running++;
    (void)__real_pthread_cond_signal(&x->cv);
}

/* One thread less runs. If that was the last one, time goes on. */
static void stops(void)
{
    struct waiter **next = &first;

    if (--running > 0) {
        return;
    }
    for (struct waiter **w = &first; *w; w = &(*w)->next) {
        if ((*w)->at < (*next)->at) {
            next = w;
        }
    }
    if (*next && (*next)->at != NEVER) {
        now = (*next)->at > now ? (*next)->at : now;
        wake(next, 0);
    }
}

static int wait_for(int64_t at, const pthread_cond_t *c, pthread_mutex_t *m)
{
    struct waiter w = { .at = at, .c = c, .cv = PTHREAD_COND_INITIALIZER };
    struct waiter **last = &first;

    (void)pthread_mutex_lock(&g);
    while (*last) {
        last = &(*last)->next;
    }
    *last = &w;
    if (m) {
        (void)pthread_mutex_unlock(m);
    }
    stops();
    while (!w.woken) {
        (void)__real_pthread_cond_wait(&w.cv, &g);
    }
    (void)pthread_mutex_unlock(&g);
    if (m) {
        (void)pthread_mutex_lock(m);
    }
    return w.in_time ? 0 : ETIMEDOUT;
}

static int64_t ns_of(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000 + t->tv_nsec; }

static int64_t clock_now(void)
{
    int64_t t;

    (void)pthread_mutex_lock(&g);
    t = now += 10; /* somebody who looks at the clock until it is time gets there */
    (void)pthread_mutex_unlock(&g);
    return t;
}

int __wrap_clock_gettime(clockid_t id, struct timespec *t)
{
    const int64_t at = clock_now();

    (void)id;
    *t = (struct timespec){ .tv_sec = (time_t)(at / 1000000000), .tv_nsec = (long)(at % 1000000000) };
    return 0;
}

int __wrap_clock_nanosleep(clockid_t id, int flags, const struct timespec *t, struct timespec *left)
{
    (void)id, (void)left;
    (void)wait_for(ns_of(t) + (flags & TIMER_ABSTIME ? 0 : clock_now()), NULL, NULL);
    return 0;
}

int __wrap_usleep(useconds_t us)
{
    (void)wait_for(clock_now() + (int64_t)us * 1000, NULL, NULL);
    return 0;
}

int __wrap_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return wait_for(NEVER, c, m); }

int __wrap_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t) { return wait_for(ns_of(t), c, m); }

static int tell(const pthread_cond_t *c, int all)
{
    struct waiter **w = &first;

    (void)pthread_mutex_lock(&g);
    while (*w) {
        if ((*w)->c != c) {
            w = &(*w)->next;
            continue;
        }
        wake(w, 1);
        if (!all) {
            break;
        }
    }
    (void)pthread_mutex_unlock(&g);
    return 0;
}

int __wrap_pthread_cond_signal(pthread_cond_t *c) { return tell(c, 0); }
int __wrap_pthread_cond_broadcast(pthread_cond_t *c) { return tell(c, 1); }

struct start {
    void *(*run)(void *);
    void *arg;
};

static void one_less(void)
{
    (void)pthread_mutex_lock(&g);
    stops();
    (void)pthread_mutex_unlock(&g);
}

static void one_more(void)
{
    (void)pthread_mutex_lock(&g);
    running++;
    (void)pthread_mutex_unlock(&g);
}

static void *runs(void *p)
{
    const struct start s = *(struct start *)p;
    void *r;

    free(p);
    r = s.run(s.arg);
    one_less();
    return r;
}

int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*run)(void *), void *arg)
{
    struct start *const s = malloc(sizeof *s);
    int r;

    if (!s) {
        return EAGAIN;
    }
    *s = (struct start){ run, arg };
    one_more();
    r = __real_pthread_create(t, a, runs, s);
    if (r != 0) {
        one_less();
        free(s);
    }
    return r;
}

int __wrap_pthread_join(pthread_t t, void **value)
{
    int r;

    one_less();
    r = __real_pthread_join(t, value);
    one_more();
    return r;
}
