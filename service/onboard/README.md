# Onboard radio source

The files here were copied from
[Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon) at
commit `6511e516c225375950d3e0d9d5ceb6f2df4fd497`
(AGPL-3.0-or-later, Copyright (c) 2026 Falcon Project Contributors), with
`test/onboard/test_ofdm.c`, `test/onboard/test_iq_cap.c`, and
`tools/onboard_ofdm_forensics.py`. See `NOTICE.falcon` and
`THIRD_PARTY_NOTICES.falcon.md`.

## Changes for g3-openipc

- Removed any dependency on Falcon's `falcon-link` wire library (GPL-2.0). The
  OFDM stack delivers complete 802.11 MPDUs with a valid FCS to `on_mpdu` (see
  `ofdm_types.h` and `oipc_onboard.h`). No MAC-address or Falcon sub-block
  filtering remains.
- Disabled early Viterbi MAC abort and Falcon SBI salvage on `fcs_bad` frames.
- `transport_sparrow2_sdr.c` now preserves MPDU metadata through the optional
  `falcon_rx_transport_opts_t::onboard_frame_cb` callback and queues every
  good-FCS PSDU for `read()`. Host FIQ1 replay via `FALCON_SPARROW2_IQ_FILE`
  is covered by `test/onboard/test_transport_sparrow2.c`.
- Safety guards, temperature watchdog, flying/service.lock preflight, guardian
  restore of stock radio, and receive-only hook usage are unchanged.
- Host tests: `test/lane-o-onb-port.sh` (unit tests, `iq_cap_safety`, synthetic
  10 MHz replay for MCS1–MCS4 and 802.11a, noise/CFO/truncated/corrupt checks).

Radio hook loading still comes from the installed analog mod at runtime; this
tree does not ship `radio_hook.bin`.