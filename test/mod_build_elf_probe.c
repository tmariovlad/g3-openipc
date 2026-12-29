/* Host ELF probe for tools/check_build.sh. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    alarm(60);
    fputs("ok\n", stdout);
    return 0;
}