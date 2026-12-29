/*
 * oipc_onboard.h — 802.11 MPDU delivery from the onboard Sparrow2 OFDM decoder.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef OIPC_ONBOARD_H
#define OIPC_ONBOARD_H

#include "ofdm_types.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Invoked serially in burst sequence order (same as transport read()), from the
 * reorder/output path under the transport output mutex; not from parallel OFDM
 * worker threads. Do not call back into the transport or block for long — the
 * callback may see frames the 64-slot output queue later drops if read() stalls. */
typedef void (*oipc_onboard_frame_cb)(const uint8_t *psdu, size_t len,
                                      const ofdm_pkt_meta_t *meta, void *user);

#ifdef __cplusplus
}
#endif
#endif /* OIPC_ONBOARD_H */