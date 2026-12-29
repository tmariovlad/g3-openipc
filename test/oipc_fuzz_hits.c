/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_fuzz.h"

#include <string.h>

#ifdef OIPC_FUZZ_COUNTERS

static oipc_wire_fuzz_hit g_wire_hit;
static oipc_rx_fuzz_hit g_rx_hit;
static oipc_rtp_fuzz_hit g_rtp_hit;

void oipc_fuzz_hit_reset(void)
{
    memset(&g_wire_hit, 0, sizeof g_wire_hit);
    memset(&g_rx_hit, 0, sizeof g_rx_hit);
    memset(&g_rtp_hit, 0, sizeof g_rtp_hit);
}

const oipc_wire_fuzz_hit *oipc_wire_fuzz_hits(void) { return &g_wire_hit; }
const oipc_rx_fuzz_hit *oipc_rx_fuzz_hits(void) { return &g_rx_hit; }
const oipc_rtp_fuzz_hit *oipc_rtp_fuzz_hits(void) { return &g_rtp_hit; }

oipc_wire_fuzz_hit *oipc_wire_fuzz_mut(void) { return &g_wire_hit; }
oipc_rx_fuzz_hit *oipc_rx_fuzz_mut(void) { return &g_rx_hit; }
oipc_rtp_fuzz_hit *oipc_rtp_fuzz_mut(void) { return &g_rtp_hit; }

#endif