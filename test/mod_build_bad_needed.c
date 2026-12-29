/* Links libpthread so check_build.sh NEEDED check fails (device mode). SPDX-License-Identifier: AGPL-3.0-or-later */
#include <pthread.h>
#include <unistd.h>

static void *nop(void *arg)
{
    (void)arg;
    return NULL;
}

int main(void)
{
    alarm(60);
    pthread_t t;
    if (pthread_create(&t, NULL, nop, NULL) != 0)
        return 1;
    pthread_join(t, NULL);
    return 0;
}