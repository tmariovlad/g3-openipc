# Onboard radio source

The files here were copied from
[Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon) at
commit `6511e516c225375950d3e0d9d5ceb6f2df4fd497`
(AGPL-3.0-or-later, Copyright (c) 2026 Falcon Project Contributors), except
`oipc_onboard.h`, `radio_guard.c`, `radio_guard.h` and `onboard_synth_payload.h`, with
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
- **Several frames in a burst.** The decoder may call `on_mpdu` more than once for
  a burst. All its frames are handed on in the order they were sent, in the
  burst's place in the reorder window (Falcon kept only the last). A slot is as
  large as the longest burst can fill, in frames of one symbol and in bytes at
  the fastest rate; what does not fit is counted (`frame_drop`) and named once
  on stderr.
- Frames whose HT-SIG announces STBC, LDPC or a short guard interval are refused and counted
  (`ht_stbc`, `ht_ldpc`, `ht_sgi`); Falcon decoded them to a bad FCS. When there are several and more
  of them than good frames, the transport names the setting once on stderr.
- The descrambler works on bytes, the FCS uses the CRC32 instructions where the CPU has them, and
  `atan2f` is a polynomial (`ofdm_atan2f`). `test_ofdm.c` compares each with a plain version.
- `ofdm_bench_main.c`: adapted from Falcon's host offline replay benchmark to call
  `on_mpdu` with full 802.11 PSDUs (not linked into the goggles service).
- `onboard_synth_payload.h`: shared payload verifier for synthetic replay tests and
  the bench (matches `tools/onboard_ofdm_forensics.py --synth`).
- Radio ownership and safety are ours now (`radio_guard.c`, tested by
  `test/lane-o-onb-guard.sh`; none of it has run on goggles):
  - Only the guardian process puts DJI's firmware back, and it keeps the locks
    until that firmware answers. A receiver started meanwhile waits. In Falcon's
    version the guardian gave up the lock first, so a channel change could load
    the radio in the middle of a restore.
  - The marker file that says "the radio is not DJI's" is deleted only after a
    successful restore. Otherwise the Analog mod's part in DJI's UI tries again.
  - The guardian also acts when it is told to stop itself (tinkerglass stops all
    programs and kills them 3 s later) and when the receiver hangs for 15 s.
  - The processor's temperature comes from its own monitor (`omc`), not from log
    lines, none of which gives it. No reading, or none that changes for a minute,
    stops the radio like 82 C does.
  - No start while it cannot be known whether an O4 aircraft is armed. The Analog
    mod writes that, so that mod must be installed and on.
  - No start while OpenOFDM, fpvOS, Walksnail or Raven has the radio.
  - DJI's 2.4 GHz module is left alone for the first minute after power-on.
  - A radio that cannot be moved off O4's channels counts as a failed load, and
    the reset pulse is 120 ms instead of 20.
- `test/lane-o-onb-radio.sh` runs the goggles build of the stream client against a
  radio behind faked USB calls: requests, faults, gain, stop, decoding.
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

## 20 MHz

`oipc_onboard --width 20` receives HT20. **Host results only: the radio in these
tests is `test/onboard/fake_radio.c`; nothing has run on goggles.**

- **Radio program.** `openipc_radio_hook.bin`, looked for in `../assets` next to
  the program's own directory, then where the mod is installed. It has to answer
  a ping with `OIPC_HOOK_PROTO` (`include/oipc_radio_hook.h`), and all of it is
  read back from the radio and compared with the file; any other answer or a
  wrong byte ends the start before the radio is tuned, and the guardian puts DJI's firmware
  back. A refused stream ends the program as well. The program refuses to write
  to the pads, the converters and the modem; a test checks that nothing sent to it
  while parking, tuning and changing the gain needs that. All checks of the 10 MHz start apply, also the Analog mod's armed state.
- **Stream.** The request, frames and flags are those of OpenOFDM's IQ recorder
  (`RADIO_FLAGS_IQ88`): one antenna, int8 I and Q, 30.72 MS/s, 61.4 MB/s, frames
  of 31744 bytes with 15864 samples (0.516 ms), 48 frames to a request.
- **What the decoder gets.** `FIQ1_FMT_IQ8` samples in stream order, through
  `ofdm_squelch_feed_cb`. HT20 at 30.72 MS/s has the same samples as
  half-clocked HT10 at 15.36 MS/s, so the decoder is unchanged: every
  frequency it names (`cfo_hz`) is half the real one, every time twice the real
  one. The longest burst (`OFDM_MAX_BURST_RAW` samples) lasts half as long, so the
  PSDU limits per MCS are those of 10 MHz.
- **Level.** The radio's samples are 12 bits, full scale 2047. Its program sends
  the top 8 (packing shift 4), the scale of the 10 MHz stream; the client passes
  them on as they are. Frames with another shift, as OpenOFDM's program sends
  them, are brought to that scale.
- **Gain.** Fixed at +20 dB. By OpenOFDM's figures (`view/gain.h`, measured at half
  this bandwidth) rounding to 8 bits is 4.6 steps of 2047 and the receiver's noise
  0.33 at 0 dB, 3 dB more here: they are equal at +20 dB, which costs the weakest
  signals about 3 dB, and +26 dB would cost 1 dB. At -5 dB, the start of the 10 MHz
  gain control, the rounding is about 15 dB above the radio's own noise. The price:
  by the level formula of OpenOFDM's recorder (`view/iq_capture.c`), peaks clip
  above about -29 dBm less the gain, so -49 dBm. **An air unit in the same room is
  stronger: set `FALCON_GAIN_DB=-5` or less for it.** While samples come
  near full scale the log says "the signal clips". None of this was measured with
  Wi-Fi.
- **Frequency offset.** The radio's tuning steps are 500 kHz above the channels,
  so the signal should come at -500 kHz; its oscillator can move it back
  (`IQP_F_NCO_500K`, which OpenOFDM uses). Others measured the opposite once: the
  samples centred without the shift, 481 kHz off with it. The decoder must
  therefore tolerate 500 kHz to either side plus both crystals, about 730 kHz; it
  does in the tests. The shift is off by default: the decoder subtracts each
  packet's mean, which removes the tuner's own leak only while that is at 0 Hz.
  With the leak 15 dB under the signal, synthetic MCS 2 packets at 24 dB SNR gave
  79 of 80 good ones without the shift and none with it.
- **For the first recording**, environment variables of `oipc_onboard`:

  | Variable | Values | Default at 20 MHz |
  |---|---|---|
  | `OIPC_ONBOARD_NCO` | `1`: the radio shifts the samples by 500 kHz | off |
  | `FALCON_SDR_ANT` | antenna 0 to 3 | 2 |
  | `FALCON_GAIN_DB` | -20 to 31 | 20 |
  | `FALCON_SDR_AGC` | `1`: the gain follows the signal | off: fixed gain |

- **Not known:** whether the goggles' processor decodes 20 MHz in real time, how
  well one antenna receives compared with four, and the right gain.

The 10 MHz stream still uses the installed Analog mod's `radio_hook.bin`, which
this tree does not ship.
