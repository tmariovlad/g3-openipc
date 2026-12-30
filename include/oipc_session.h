/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_SESSION_H
#define OIPC_SESSION_H

#include <sys/types.h>
#include <unistd.h>

/* Supervisor for oipc_usb or oipc_onboard, oipc_rx, and oipc_view. Host tests override paths:
 *   OIPC_USB_DEVICES, OIPC_USB_NODES
 *   OIPC_SESSION_{USB,ONBOARD,RX,VIEW}_BIN (else the program of that name next to oipc_session)
 *   TG_CONFIG_FILE (else config/<mod>.conf); settings keys source, channel, width_mhz, antennas, link_id, codec
 *   OIPC_SESSION_SOURCE, OIPC_SESSION_CODEC, OIPC_SESSION_WIFI_CHANNEL, OIPC_SESSION_WIDTH_MHZ, OIPC_SESSION_ANTENNAS,
 *   OIPC_SESSION_LINK_ID
 *   OIPC_SESSION_POLL_MS, OIPC_SESSION_BACKOFF_* , OIPC_SESSION_LOG, OIPC_SESSION_LOG_MAX (bytes)
 *   OIPC_SESSION_MIN_UPTIME_MS, OIPC_SESSION_RADIO_MIN_UPTIME_MS (oipc_onboard): a child that ends sooner failed
 *   OIPC_SESSION_SETTLE_MS: how long oipc_onboard's settings must stay the same before it is restarted with them
 * Data slot key: TG_DATA_DIR/gs.key (uploaded by the user; bytes are never logged). */

/* oipc_onboard's exit code when it did not touch the radio: an O4 aircraft is armed, the goggles are too warm, Analog is off,
 * the radio is in use, or a file is missing. Trying again later is harmless. */
#define OIPC_ONBOARD_EXIT_REFUSED 3

int oipc_session_main(int argc, char **argv);

#ifdef OIPC_SESSION_TEST_BUILD
/* True only for a running oipc_session supervisor (comm / cmdline identity check). */
int oipc_session_pid_is_supervisor(pid_t pid);
#endif

#endif /* OIPC_SESSION_H */