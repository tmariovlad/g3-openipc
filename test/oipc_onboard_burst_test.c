// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * oipc_onboard_burst_test.c — a capture given to the decoder as one burst: which packets come out, in which order, and how
 * much work that took. The linker puts the wrappers below in front of the decoder's expensive stages.
 *
 * usage: burst_test CAPTURE.iq [tier]   (FIQ1, format 1 = one antenna or 4 = four; tier: the load guard after the first frame)
 */
#include "ofdm_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_samples, g_bits, g_syncs;
static int g_frames, g_in_order = 1, g_last = -1, g_tier_asked, g_cfo_hz;

/* The rest of a burst is zero-padded by the decoder's callers, so n is what counts. */
size_t __real_ofdm_resample_1536_to_1000(const int8_t *, const int8_t *, size_t, int16_t *, int16_t *, size_t);
size_t __wrap_ofdm_resample_1536_to_1000(const int8_t *i, const int8_t *q, size_t n, int16_t *re, int16_t *im, size_t cap);
size_t __wrap_ofdm_resample_1536_to_1000(const int8_t *i, const int8_t *q, size_t n, int16_t *re, int16_t *im, size_t cap)
{
    g_samples += n;
    return __real_ofdm_resample_1536_to_1000(i, q, n, re, im, cap);
}

int __real_ofdm_viterbi_decode_r12_ex(const int8_t *, size_t, uint64_t *, uint8_t *, int);
int __wrap_ofdm_viterbi_decode_r12_ex(const int8_t *llrs, size_t n, uint64_t *dec, uint8_t *out, int terminated);
int __wrap_ofdm_viterbi_decode_r12_ex(const int8_t *llrs, size_t n, uint64_t *dec, uint8_t *out, int terminated)
{
    g_bits += n;
    return __real_ofdm_viterbi_decode_r12_ex(llrs, n, dec, out, terminated);
}

int __real_ofdm_viterbi_decode_r34_ex(const int8_t *, size_t, size_t, uint64_t *, uint8_t *);
int __wrap_ofdm_viterbi_decode_r34_ex(const int8_t *llrs, size_t coded, size_t n, uint64_t *dec, uint8_t *out);
int __wrap_ofdm_viterbi_decode_r34_ex(const int8_t *llrs, size_t coded, size_t n, uint64_t *dec, uint8_t *out)
{
    g_bits += n;
    return __real_ofdm_viterbi_decode_r34_ex(llrs, coded, n, dec, out);
}

int __real_ofdm_sync_and_demod(ofdm_rx_t *, size_t, ofdm_pkt_meta_t *);
int __wrap_ofdm_sync_and_demod(ofdm_rx_t *rx, size_t n, ofdm_pkt_meta_t *meta);
int __wrap_ofdm_sync_and_demod(ofdm_rx_t *rx, size_t n, ofdm_pkt_meta_t *meta)
{
    if (!rx->sync_hint) g_syncs++;
    return __real_ofdm_sync_and_demod(rx, n, meta);
}

static void on_mpdu(const uint8_t *psdu, size_t len, const ofdm_pkt_meta_t *meta, void *user)
{
    (void)len; (void)user;
    g_cfo_hz = meta->cfo_hz;
    const int seq = (psdu[22] | psdu[23] << 8) >> 4;
    if (seq <= g_last) g_in_order = 0;
    g_last = seq;
    g_frames++;
}

static int load_tier(void *user)
{
    g_tier_asked++;
    return *(const int *)user;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    int tier = argc > 2 ? atoi(argv[2]) : 0;
    FILE *f = fopen(argv[1], "rb");
    uint8_t head[64];
    if (!f || fread(head, 1, sizeof(head), f) != sizeof(head)) return 2;
    const unsigned fmt = head[0x11], bytes = fmt == 4 ? 8u : 2u;
    uint32_t rate;
    memcpy(&rate, head + 8, sizeof(rate));
    int8_t *raw = calloc(OFDM_MAX_BURST_RAW + 32u, bytes), *i1 = calloc(OFDM_MAX_BURST_RAW + 32u, 1), *q1 = calloc(OFDM_MAX_BURST_RAW + 32u, 1);
    if (!raw || !i1 || !q1 || (fmt != 4 && fmt != 1)) return 2;
    /* The generator puts 3000 samples of noise before the first frame, of which the squelch would keep 160, and 2000 after the last. */
    if (fseek(f, (long)sizeof(head) + 2840L * (long)bytes, SEEK_SET) != 0) return 2;
    size_t n = fread(raw, bytes, OFDM_MAX_BURST_RAW, f);
    if (n < OFDM_MAX_BURST_RAW && n > 2000u) n -= 1900u;
    fclose(f);
    for (size_t k = 0; k < n; k++) {
        i1[k] = raw[k * bytes];
        q1[k] = raw[k * bytes + 1u];
    }
    const ofdm_cfg_t cfg = {.ant_sel = fmt == 4 ? OFDM_ANT_AUTO : OFDM_ANT_BEST, .on_mpdu = on_mpdu, .user = &tier, .load_tier = load_tier, .sample_rate = rate};
    ofdm_rx_t *rx = ofdm_rx_create(&cfg);
    if (!rx) return 2;
    if (fmt == 4) (void)ofdm_rx_decode_burst_div4(rx, i1, q1, raw, n, 0, 1);
    else (void)ofdm_rx_decode_burst(rx, i1, q1, n, 0);
    /* Cycles of a Cortex-A55 model for a sample resampled, a bit through the Viterbi decoder and a preamble search */
    const uint64_t cost = 14u * g_samples + 67u * g_bits + 450000u * g_syncs;
    printf("samples=%zu frames=%d in_order=%d bad=%llu tier_asked=%d mrc=%llu hdd=%llu cost_k=%llu cfo_hz=%d\n", n, g_frames, g_in_order,
           (unsigned long long)ofdm_rx_stats(rx)->fcs_bad, g_tier_asked, (unsigned long long)ofdm_rx_stats(rx)->mrc_retries, (unsigned long long)ofdm_rx_stats(rx)->hdd_retries,
           (unsigned long long)(cost / 1000u), g_cfo_hz);
    ofdm_rx_destroy(rx);
    free(raw); free(i1); free(q1);
    return 0;
}
