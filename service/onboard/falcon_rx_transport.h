/*
 * falcon_rx_transport.h — pluggable 802.11 receive source for the onboard service.
 *
 * The only transport implemented in this tree is sparrow2_sdr: live onboard Goggles 3
 * Sparrow2 10 MHz OFDM (and host FIQ1 IQ replay via FALCON_SPARROW2_IQ_FILE).
 *
 * read() delivers complete 802.11 PSDUs (MAC header and FCS included) with a
 * millisecond timestamp. Each buffer is one frame, length in *len (not padded;
 * synthetic replay frames are typically 1308 bytes). Cap must be at least OFDM_MAX_PSDU_BYTES.
 * A burst may give several frames; they come in the order they were sent.
 * Optional onboard_frame_cb runs in the same order as read(), but may also see
 * frames that read() never returns when the 64-slot output queue is full.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef FALCON_RX_TRANSPORT_H
#define FALCON_RX_TRANSPORT_H

#include "oipc_onboard.h"

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FALCON_RX_MAX_PACKET        65536u
#define FALCON_RX_DEFAULT_TCP_PORT  47800
/* Wire framing shared by usb_bulk and tcp_bridge: u32be payload_len, u32be timestamp_ms, payload */
#define FALCON_TCP_FRAME_HEADER     8u

typedef struct falcon_rx_transport falcon_rx_transport_t;

typedef struct {
    const char *source;    /* flc_replay / host sparrow2_sdr: path of .flc or .iq capture */
    int port;              /* tcp_bridge: <0 default, 0 ephemeral (bound_port reports it) */
    int bind_all;          /* tcp_bridge: bind 0.0.0.0 instead of 127.0.0.1 */
    int loop;              /* flc_replay: start over after the last record */
    int bound_port;        /* out: tcp_bridge port actually bound */
    int channel;           /* sparrow2_sdr: 5 GHz UNII channel (default 149 -> 5745 MHz) */
    int bw_mhz;            /* sparrow2_sdr: 10 (bw=4) or 20 (bw=5), default 10 */
    int gain_db;           /* sparrow2_sdr: initial gain (-40..40, default 0) */
    int gain_set;          /* sparrow2_sdr: 1 if gain_db explicitly provided */
    int agc_en;            /* sparrow2_sdr: 1 = host-paced gapless AGC (-20..+31 dB) */
    int agc_set;           /* sparrow2_sdr: 1 if agc_en explicitly provided */
    int ant_sel;           /* sparrow2_sdr: -1 = auto, 0..3 = manual antenna lock */
    int ant_set;           /* sparrow2_sdr: 1 if ant_sel explicitly provided */
    int antennas;          /* sparrow2_sdr at 20 MHz: 1 = one antenna, else all four combined in the radio */
    oipc_onboard_frame_cb onboard_frame_cb;   /* optional; serial in-order with read() */
    void *onboard_frame_user;                 /* user pointer for onboard_frame_cb */
    const volatile sig_atomic_t *stop;        /* optional; non-zero ends a running open() */
} falcon_rx_transport_opts_t;

typedef struct {
    double   p95_ms;         /* p95 end-to-end burst latency (SDR transport; 0 if n/a) */
    double   fcs_ok_pct;     /* 0..100, or -1 when no FCS measurements exist yet */
    double   cpu_pct;        /* sparrow2_sdr worker CPU vs wall */
    uint64_t bursts;
    uint64_t fcs_ok;
    uint64_t fcs_bad;
    uint64_t fcs_bad_salvaged; /* always 0 (Falcon salvage removed) */
    uint64_t mrc_retries;
    uint64_t mrc_recovered;
    uint64_t hdd_skipped;    /* H_dd 2nd passes skipped by the CPU-load guard */
    uint64_t ring_drop;
    uint64_t reorder_drop;
    int      gain_db;        /* live Sparrow2 gain (dB) */
    int      agc_en;         /* 1 when host-paced gapless AGC is enabled */
    int      clip;           /* 1 when near-full-scale I/Q was observed in the last 2 s */
    int      valid;
} falcon_rx_transport_diag_t;

typedef struct falcon_rx_transport_ops {
    const char *name;
    /* 0 on success; -1 with errno set (ENOTSUP for unimplemented transports). */
    int (*open)(falcon_rx_transport_t *t, falcon_rx_transport_opts_t *opts);
    /* 1 = packet read (*len, *ts_ms); 0 = idle/timeout (call again);
     * -1 = end or error (errno 0 = clean EOF / client disconnect, else errno set). */
    int (*read)(falcon_rx_transport_t *t, uint8_t *buf, size_t cap, size_t *len,
                uint32_t *ts_ms, int timeout_ms);
    void (*close)(falcon_rx_transport_t *t);
    /* Optional: format live transport stats into out (returns bytes written, or 0 if none). */
    int (*format_stats)(falcon_rx_transport_t *t, char *out, size_t cap);
    /* Optional: structured live diagnostics for the on-goggles HUD (NULL = unsupported). */
    void (*get_diag)(falcon_rx_transport_t *t, falcon_rx_transport_diag_t *out);
} falcon_rx_transport_ops_t;

struct falcon_rx_transport {
    const falcon_rx_transport_ops_t *ops;
    void *priv;
    char status[192];
    int refused;           /* sparrow2_sdr: open failed before anything was done to the radio */
    int bound_port;
    uint64_t session_id;   /* bumped when a new stream/client session connects */
};

const falcon_rx_transport_ops_t *falcon_rx_transport_find(const char *name);
/* config rx_source -> transport name (1:1 mapping; legacy usb_bridge -> usb_bulk). */
const char *falcon_rx_transport_name_for_source(const char *rx_source);

int falcon_rx_transport_open(falcon_rx_transport_t *t, const falcon_rx_transport_ops_t *ops,
                             falcon_rx_transport_opts_t *opts);
void falcon_rx_transport_close(falcon_rx_transport_t *t);
int falcon_rx_transport_read(falcon_rx_transport_t *t, uint8_t *buf, size_t cap, size_t *len,
                             uint32_t *ts_ms, int timeout_ms);
int falcon_rx_transport_format_stats(falcon_rx_transport_t *t, char *out, size_t cap);
/* Structured diagnostics (zeroed with fcs_ok_pct=-1 when the transport has none). */
void falcon_rx_transport_get_diag(falcon_rx_transport_t *t, falcon_rx_transport_diag_t *out);

extern const falcon_rx_transport_ops_t falcon_transport_sparrow2_sdr;

#ifdef __cplusplus
}
#endif
#endif /* FALCON_RX_TRANSPORT_H */
