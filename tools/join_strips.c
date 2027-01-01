/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Runs service/oipc_join.c over access units from stdin, for the tests and tools/make_strip_film.py.
 *
 *   join_strips STRIPS HOLD [PICTURES_PER_SECOND] < records > records
 *
 * A record in: one byte 'F' (feed), 'N' (the decoder did not take the last one) or 'R' (reset); for 'F' then the strip (1
 * byte), the picture (8) and the length (4), high byte first, and the access unit. A record out, for each 'F': the result
 * (1 byte, signed) and the length (4) of what follows: the decoder's access unit, or the reason for a refusal.
 */
#include "oipc_join.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t number(const uint8_t *p, int n)
{
    uint64_t v = 0;

    while (n-- > 0) {
        v = v << 8 | *p++;
    }
    return v;
}

int main(int argc, char **argv)
{
    struct oipc_join *j = argc == 3 || argc == 4 ? oipc_join_create(atoi(argv[1]), atoi(argv[2])) : NULL;
    int op;

    if (j == NULL) {
        fprintf(stderr, "usage: join_strips STRIPS HOLD [PICTURES_PER_SECOND]\n");
        return 2;
    }
    if (argc == 4) {
        oipc_join_rate(j, atoi(argv[3]));
    }
    while ((op = getchar()) != EOF) {
        uint8_t head[13];
        uint8_t *au;
        const uint8_t *out = NULL;
        size_t out_len = 0;
        size_t len;
        int rc;

        if (op == 'N') {
            oipc_join_not_taken(j);
            continue;
        }
        if (op == 'R') {
            oipc_join_reset(j);
            continue;
        }
        if (op != 'F' || fread(head, 1, sizeof head, stdin) != sizeof head) {
            return 2;
        }
        len = (size_t)number(head + 9, 4);
        au = malloc(len != 0u ? len : 1u); /* of this size, so that the sanitizer sees a step beyond it */
        if (au == NULL || fread(au, 1, len, stdin) != len) {
            return 2;
        }
        rc = oipc_join_feed(j, head[0], number(head + 1, 8), au, len, &out, &out_len);
        if (rc == OIPC_JOIN_BAD) {
            out = (const uint8_t *)oipc_join_why(j);
            out_len = strlen(oipc_join_why(j));
        } else if (rc != OIPC_JOIN_GIVE) {
            out_len = 0;
        }
        (void)putchar(rc & 0xff);
        for (int shift = 24; shift >= 0; shift -= 8) {
            (void)putchar((int)(out_len >> shift & 0xffu));
        }
        (void)fwrite(out_len != 0u ? out : (const uint8_t *)"", 1, out_len, stdout);
        free(au);
    }
    oipc_join_destroy(j);
    return fflush(stdout) == 0 ? 0 : 1;
}
