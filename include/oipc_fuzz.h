/*
 * oipc_fuzz.h: coverage counters for deterministic ASan/UBSan fuzz builds.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef OIPC_FUZZ_H
#define OIPC_FUZZ_H

#ifdef OIPC_FUZZ_COUNTERS

typedef struct {
    unsigned ieee_ok;
    unsigned ieee_truncated;
    unsigned ieee_bad_frame;
    unsigned ieee_bad_mac;
    unsigned ieee_bad_channel;
    unsigned ieee_payload_ok;
    unsigned ieee_payload_bad;
    unsigned ieee_read_ch;
    unsigned wrxfwd_ok;
    unsigned wrxfwd_trunc;
    unsigned fwd_datagram;
    unsigned wsession_hdr_ok;
    unsigned wsession_hdr_trunc;
    unsigned wsession_data_ok;
    unsigned wsession_data_trunc;
    unsigned wblock_ok;
    unsigned wblock_trunc;
    unsigned wpacket_ok;
    unsigned wpacket_trunc;
} oipc_wire_fuzz_hit;

typedef struct {
    unsigned entry;
    unsigned reject_size;
    unsigned reject_short_data;
    unsigned data_no_fec;
    unsigned data_bad_hdr;
    unsigned data_decrypt_fail;
    unsigned data_bad_plain;
    unsigned data_bad_frag;
    unsigned data_dup_frag;
    unsigned data_ring;
    unsigned data_ring_gap;
    unsigned data_ring_overflow;
    unsigned data_ring_evict;
    unsigned data_emit;
    unsigned data_fec_apply;
    unsigned data_block_done;
    unsigned session_reject;
    unsigned session_decrypt_fail;
    unsigned session_data_bad;
    unsigned session_ok;
    unsigned session_fec_init;
    unsigned flush_timeout;
    unsigned flush_ring;
} oipc_rx_fuzz_hit;

typedef struct {
    unsigned input_malformed;
    unsigned input_ok;
    unsigned h264_single;
    unsigned h264_stap;
    unsigned h264_fu;
    unsigned h265_single;
    unsigned h265_ap;
    unsigned h265_fu;
    unsigned reorder_hold;
    unsigned reorder_drain;
    unsigned seq_gap;
    unsigned restart_probe;
    unsigned restart_resync;
    unsigned emit_au;
    unsigned emit_damaged;
    unsigned flush_path;
    unsigned reset_path;
} oipc_rtp_fuzz_hit;

void oipc_fuzz_hit_reset(void);
const oipc_wire_fuzz_hit *oipc_wire_fuzz_hits(void);
const oipc_rx_fuzz_hit *oipc_rx_fuzz_hits(void);
const oipc_rtp_fuzz_hit *oipc_rtp_fuzz_hits(void);

/* Service translation units bump these (fuzz builds only). */
oipc_wire_fuzz_hit *oipc_wire_fuzz_mut(void);
oipc_rx_fuzz_hit *oipc_rx_fuzz_mut(void);
oipc_rtp_fuzz_hit *oipc_rtp_fuzz_mut(void);

#else

typedef struct {
    unsigned _unused;
} oipc_wire_fuzz_hit;
typedef struct {
    unsigned _unused;
} oipc_rx_fuzz_hit;
typedef struct {
    unsigned _unused;
} oipc_rtp_fuzz_hit;

static inline void oipc_fuzz_hit_reset(void) {}
static inline const oipc_wire_fuzz_hit *oipc_wire_fuzz_hits(void) { return NULL; }
static inline const oipc_rx_fuzz_hit *oipc_rx_fuzz_hits(void) { return NULL; }
static inline const oipc_rtp_fuzz_hit *oipc_rtp_fuzz_hits(void) { return NULL; }

#endif

#endif /* OIPC_FUZZ_H */