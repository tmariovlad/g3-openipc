/*
 * test_transport_sparrow2.c — Host test for sparrow2_sdr offline replay open/read/close path.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "falcon_rx_transport.h"
#include "onboard_synth_payload.h"

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    uint64_t pkts;
    uint64_t bytes;
    uint64_t snr_nonzero;
    uint64_t payload_bad;
    uint8_t ant_mask;
} sink_t;

static void on_frame(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    sink_t *s = (sink_t *)user;
    s->pkts++;
    s->bytes += len;
    if (!onboard_synth_payload_ok(psdu, len)) s->payload_bad++;
    if (meta) {
        if (meta->snr_db_x10 != 0) s->snr_nonzero++;
        if (meta->ant_used <= 3u) s->ant_mask |= (uint8_t)(1u << meta->ant_used);
    }
}

int main(void)
{
    alarm(600);
    const char *iq = getenv("OIPC_ONBOARD_TRANSPORT_IQ");
    if (!iq) iq = "build/synth_ht10_mcs2.iq";

    falcon_rx_transport_t t;
    memset(&t, 0, sizeof(t));
    t.ops = &falcon_transport_sparrow2_sdr;

    sink_t sink;
    memset(&sink, 0, sizeof(sink));

    falcon_rx_transport_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.source = iq;
    opts.onboard_frame_cb = on_frame;
    opts.onboard_frame_user = &sink;
    assert(falcon_transport_sparrow2_sdr.open(&t, &opts) == 0);

    uint8_t buf[FALCON_RX_MAX_PACKET];
    uint64_t read_pkts = 0;
    uint64_t read_bytes = 0;
    uint64_t read_payload_bad = 0;
    for (;;) {
        size_t len = 0;
        uint32_t ts_ms = 0;
        int rc = falcon_transport_sparrow2_sdr.read(&t, buf, sizeof(buf), &len, &ts_ms, 100);
        (void)ts_ms;
        if (rc > 0) {
            read_pkts++;
            read_bytes += len;
            if (!onboard_synth_payload_ok(buf, len)) read_payload_bad++;
            continue;
        }
        if (rc == 0) continue;
        if (errno == 0) break;
        fprintf(stderr, "transport read error: %d\n", errno);
        assert(0);
    }

    falcon_transport_sparrow2_sdr.close(&t);

    assert(read_pkts > 0);
    assert(read_pkts == sink.pkts);
    assert(read_bytes == sink.bytes);
    assert(sink.snr_nonzero == sink.pkts);
    assert(sink.ant_mask != 0u);
    assert(sink.payload_bad == 0);
    assert(read_payload_bad == 0);
    printf("[PASS] sparrow2_sdr replay open/read/close delivers metadata (pkts=%llu bytes=%llu ant_mask=0x%02x)\n",
           (unsigned long long)sink.pkts,
           (unsigned long long)sink.bytes,
           sink.ant_mask);
    return 0;
}