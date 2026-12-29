/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_SESSION_H
#define OIPC_SESSION_H

/* Supervisor for oipc_usb and oipc_rx. Host tests override paths with:
 *   OIPC_USB_DEVICES, OIPC_USB_NODES, OIPC_SESSION_USB_BIN, OIPC_SESSION_RX_BIN
 *   OIPC_SESSION_POLL_MS, OIPC_SESSION_BACKOFF_BASE_MS, OIPC_SESSION_BACKOFF_MAX_MS
 *   OIPC_SESSION_LOG (else TG_RUN_DIR/openipc.log)
 * Data slot key: TG_DATA_DIR/gs.key (uploaded by the user; bytes are never logged). */

int oipc_session_main(int argc, char **argv);

#endif /* OIPC_SESSION_H */