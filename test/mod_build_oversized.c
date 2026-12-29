/* ELF larger than the 3 MiB mod code budget. SPDX-License-Identifier: AGPL-3.0-or-later */
#include <unistd.h>

static volatile unsigned char blob[4u * 1024u * 1024u] = {1};

int main(void)
{
    alarm(60);
    blob[0] = 1;
    blob[sizeof blob - 1u] = 2;
    return 0;
}