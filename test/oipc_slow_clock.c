/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Time that passes OIPC_SLOW times slower (default 4) for what is linked with --wrap of the calls below: a thread that the
 * busy computer wakes 2 ms late is then only 0.5 ms late for the test. All processes see the same time.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

extern int __real_clock_gettime(clockid_t, struct timespec *);
extern int __real_clock_nanosleep(clockid_t, int, const struct timespec *, struct timespec *);
extern int __real_pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);

static int64_t slow(void)
{
    static int64_t by;

    if (!by) {
        const char *const s = getenv("OIPC_SLOW");

        by = s ? atoi(s) : 4;
    }
    return by;
}

static struct timespec times(const struct timespec *t, int64_t mul, int64_t div)
{
    const int64_t ns = ((int64_t)t->tv_sec * 1000000000 + t->tv_nsec) / div * mul;

    return (struct timespec){ .tv_sec = (time_t)(ns / 1000000000), .tv_nsec = (long)(ns % 1000000000) };
}

int __wrap_clock_gettime(clockid_t id, struct timespec *t)
{
    const int r = __real_clock_gettime(id, t);

    *t = times(t, 1, slow());
    return r;
}

int __wrap_clock_nanosleep(clockid_t id, int flags, const struct timespec *t, struct timespec *left)
{
    const struct timespec real = times(t, slow(), 1);

    (void)left;
    return __real_clock_nanosleep(id, flags, &real, NULL);
}

int __wrap_usleep(useconds_t us)
{
    const struct timespec t = { .tv_sec = us / 1000000u, .tv_nsec = (long)(us % 1000000u) * 1000 }, real = times(&t, slow(), 1);

    return nanosleep(&real, NULL);
}

int __wrap_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t)
{
    const struct timespec real = times(t, slow(), 1);

    return __real_pthread_cond_timedwait(c, m, &real);
}
