/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* TweetNaCl expects randombytes(); receive-only paths never call it. */
#include <stdlib.h>

void randombytes(unsigned char *buf, unsigned long long buflen)
{
    (void)buf;
    (void)buflen;
    abort();
}