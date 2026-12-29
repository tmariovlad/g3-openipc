/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Copyright (C) 2017 - 2026 Vasily Evseenko <svpcom@p2ptech.org>
 *
 * Loopback aggregator API (wfb_rx -a compatible). Derived from
 * third_party/wfb-ng/src/rx.cpp.
 */
#ifndef OIPC_RX_H
#define OIPC_RX_H

#include "oipc_wire.h"

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct oipc_rx oipc_rx;

oipc_rx *oipc_rx_create(const char *keypair_path, uint64_t epoch, uint32_t channel_id,
                        const char *client_addr, int client_port);

void oipc_rx_destroy(oipc_rx *rx);

void oipc_rx_set_block_timeout(oipc_rx *rx, int timeout_ms);

void oipc_rx_process_packet(oipc_rx *rx, const uint8_t *payload, size_t payload_len,
                            const oipc_wrxfwd *fwd, const struct sockaddr_in *sender);

void oipc_rx_flush(oipc_rx *rx);

#ifdef __cplusplus
}
#endif

#endif /* OIPC_RX_H */