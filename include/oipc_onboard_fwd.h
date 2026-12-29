/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_ONBOARD_FWD_H
#define OIPC_ONBOARD_FWD_H

#include "oipc_wire.h"
#include "ofdm_types.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oipc_onboard_fwd oipc_onboard_fwd;

/* UDP forwarder to oipc_rx on loopback (wrxfwd header + wfb air payload). */
oipc_onboard_fwd *oipc_onboard_fwd_open(uint32_t channel_id, uint16_t udp_port);
void oipc_onboard_fwd_close(oipc_onboard_fwd *fwd);

/*
 * mpdu is a full 802.11 PSDU including 4-byte FCS. Returns 1 if forwarded,
 * 0 if filtered (wrong channel etc.), -1 on error.
 */
int oipc_onboard_fwd_mpdu(oipc_onboard_fwd *fwd, uint32_t channel_id, uint8_t wifi_channel,
                          unsigned width_mhz, const uint8_t *mpdu, size_t mpdu_len,
                          const ofdm_pkt_meta_t *meta);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_ONBOARD_FWD_H */