/* Minimal main for host link checks when the real main is ifdef'd out.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include <unistd.h>

int main(void)
{
    alarm(120);
    return 0;
}