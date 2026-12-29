// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Which addresses the hook does not write, whoever asks. The only ones that come from outside, those of a batch write, pass
 * here.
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
    return (addr >= G3_PADS_FIRST     && addr < G3_PADS_END) ||
           (addr >= G3_AFE_FIRST      && addr < G3_AFE_END) ||
           (addr >= G3_CORE_REL_FIRST && addr < G3_CORE_REL_END) ||
           (addr >= G3_MODEM_FIRST    && addr < G3_MODEM_END);
}

#endif /* OIPC_WRITE_RULE_H */
