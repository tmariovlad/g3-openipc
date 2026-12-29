// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Which addresses the hook does not write, whoever asks. Every address that comes from outside passes here: those of a
 * batch write (is_write_forbidden), and the capture engine's register base, which the hook reads from memory that a batch
 * write can change (is_dump_base).
 *
 * It keeps a wrong address away from the transmitter. It does not stop a program that puts its own code into a core's
 * instruction memory, which has to stay writable: the search is held there.
 */
#ifndef OIPC_WRITE_RULE_H
#define OIPC_WRITE_RULE_H

#include <stdint.h>
#include "g3_fw.h"

static inline int is_write_forbidden(uint32_t addr)
{
    addr &= ~3u;        /* the word that would be written */
    return (addr >= G3_PADS_FIRST     && addr < G3_PADS_END) ||
           (addr >= G3_AFE_FIRST      && addr < G3_AFE_END) ||
           (addr >= G3_CORE_REL_FIRST && addr < G3_CORE_REL_END) ||
           (addr >= G3_MODEM_FIRST    && addr < G3_MODEM_END);
}

static inline int is_dump_base(uint32_t base)
{
    const uint32_t window = base & G3_DUMP_MASK;
    return window == G3_DUMP_A || window == G3_DUMP_B;
}

#endif /* OIPC_WRITE_RULE_H */
