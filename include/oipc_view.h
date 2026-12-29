/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_VIEW_H
#define OIPC_VIEW_H

#include "oipc_rtp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* RTP gap before depacketiser state is cleared (milliseconds). */
#define OIPC_VIEW_SILENCE_MS_DEFAULT 3000

/* Process exit code for oipc_view (also used from host tests). */
int oipc_view_main_entry(int argc, char **argv);

/* Host tests: end the poll loop (same as SIGTERM). */
void oipc_view_stop(void);

#ifdef OIPC_VIEW_TEST
/* Host-test hooks for fatal runtime paths. */
void oipc_view_test_force_poll_error(void);
void oipc_view_test_force_recv_error(void);
#endif

#ifdef __cplusplus
}
#endif

#endif