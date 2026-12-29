/* Links libsodium so check_build.sh --host rejects DT_NEEDED. SPDX-License-Identifier: AGPL-3.0-or-later */
#include <sodium.h>
#include <unistd.h>

int main(void)
{
    alarm(60);
    if (sodium_init() < 0) {
        return 1;
    }
    return 0;
}
