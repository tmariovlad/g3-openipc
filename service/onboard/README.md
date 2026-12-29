# Onboard radio source

The files here were copied from
[Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon) at
commit `6511e516c225375950d3e0d9d5ceb6f2df4fd497`
(AGPL-3.0-or-later, Copyright (c) 2026 Falcon Project Contributors), except
`oipc_onboard.h` and `onboard_synth_payload.h`, with
`test/onboard/test_ofdm.c`, `test/onboard/test_iq_cap.c`,
`service/onboard/ofdm_bench_main.c`, and
`tools/onboard_ofdm_forensics.py`. See `NOTICE.falcon` and
`THIRD_PARTY_NOTICES.falcon.md`.

## Changes for g3-openipc

- Removed any dependency on Falcon's `falcon-link` wire library (GPL-2.0). The
  OFDM stack delivers complete 802.11 MPDUs with a valid FCS to `on_mpdu` (see
  `ofdm_types.h` and `oipc_onboard.h`). No MAC-address or Falcon sub-block
  filtering remains.
- Disabled early Viterbi MAC abort and Falcon SBI salvage on `fcs_bad` frames.
- `transport_sparrow2_sdr.c` preserves MPDU metadata through
  `falcon_rx_transport_opts_t::onboard_frame_cb` and queues good-FCS PSDUs for
  `read()`. The optional callback runs serially, in the same burst sequence
  order as `read()` (and may see frames the output queue drops if `read()`
  stalls); calls are serialized under `o_mu` but may run on any OFDM worker
  thread or on the `read()` caller's thread (do not rely on thread affinity). Host
  FIQ1 IQ replay through `falcon_rx_transport_opts_t::source` is covered by
  `test/onboard/test_transport_sparrow2.c`, which sets `opts.source` from
  `OIPC_ONBOARD_TRANSPORT_IQ` in `test/lane-o-onb-port.sh`. When `source` is unset,
  the transport falls back to the `FALCON_SPARROW2_IQ_FILE` environment variable; that
  path is not exercised by host tests.
- **Delivery limits:** not every decoded frame reaches `read()` or the callback.
  HT MCS outside 1–4 and PSDUs longer than 2048 bytes are rejected in the OFDM
  decoder. Legacy 802.11a 10 MHz is demodulated only as 48-tone QPSK 3/4 (L-SIG
  rate `0x0E`, 9 Mbps at 10 MHz; the same rate code is 18 Mbps at 20 MHz);
  other legacy L-SIG rates are rejected before data
  demodulation (BPSK, QPSK 1/2, 16-QAM, and 64-QAM will not deliver). On the
  goggles, bursts are dropped when the 48-slot burst queue is
  full (real-time path). After decode, bursts that arrive too late for the
  48-slot reorder window or after a hold timeout are discarded; the 64-slot
  output queue drops the oldest entry when full (`o_drops`).
- `ofdm_bench_main.c`: adapted from Falcon's host offline replay benchmark to call
  `on_mpdu` with full 802.11 PSDUs (not linked into the goggles service).
- `onboard_synth_payload.h`: shared payload verifier for synthetic replay tests and
  the bench (matches `tools/onboard_ofdm_forensics.py --synth`).
- Safety guards, temperature watchdog, flying/service.lock preflight, guardian
  restore of stock radio, and receive-only hook usage are unchanged.
- Host tests: `test/lane-o-onb-port.sh` (unit tests, `iq_cap_safety`, synthetic
  10 MHz replay for MCS1–MCS4 and 802.11a, noise/CFO/truncated/corrupt checks).
- `test/onboard/test_ofdm.c`: Falcon MAC filter, salvage, and early-abort tests
  removed; added bad-FCS and synthetic replay cases wired through lane env vars.
- **Host e2e (`test/oipc_onboard_e2e.py`):** an early version reported
  `bursts=0` / zero payloads because `merge_fiq1` summed struct index 9
  (`gain_db`, value `20` from the generator) as if it were `total_samples`
  (index 10, the first `uint64_t` sample counter; index 7 is the antenna mask).
  The transport replayed too few IQ bytes and the squelch path never saw a burst.
  Fixing the index restored non-zero `bursts` and full payload recovery in
  `test/lane-o-onb-wfb.sh`.

Radio hook loading still comes from the installed analog mod at runtime; this
tree does not ship `radio_hook.bin`.