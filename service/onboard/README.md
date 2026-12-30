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
  HT frames of 40 MHz or with more than one spatial stream (MCS 8 and above) cannot
  be received, and aggregates (A-MPDU) are refused, for wfb-ng does not send them: the
  decoder counts them (`ht_wide`, `ht_streams`, `ht_aggregate`), and the transport
  names each kind once on stderr when there are several and more of them than good
  frames. They may come from any station on the channel. Legacy 802.11a 10 MHz is demodulated only as 48-tone QPSK 3/4 (L-SIG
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
  on stderr. The header of a frame says where the next one begins: when it cannot be
  read, the rest of its burst is lost.
- **More kinds of frames.** Falcon decodes MCS 1 to 4 with BCC and the long guard
  interval, up to 2048 bytes. Added: MCS 0 and 5 to 7, LDPC (`ofdm_ldpc.c`), STBC, the
  short guard interval, 4096 bytes. `ht_stbc`, `ht_ldpc` and `ht_sgi` count the frames
  that have them.
- **Weak signals.** The squelch measures the power of all samples, in 1/256 of a step
  squared, and takes a burst from twice the noise when it begins with a preamble.
  Falcon's needed four times the noise plus 16 steps squared, and could not follow
  noise above that. The phase of the header comes from its 48 data tones and not from the
  four pilots alone.
- **Echoes.** Soft bits are scaled by the noise of the training symbols, so that the
  carriers in a notch still count when the signal is good. The slope of the pilots over
  the carriers is followed only as far as the difference of the clocks makes it grow.
- **Noise in the channel estimate.** A sender with two antennas gives one training symbol
  to learn the channel from, which costs about 3 dB. `smooth_channel()` describes the
  channel by the few short delays that echoes have and drops the rest, as far as the
  measured noise justifies it. It does so whatever the smoothing bit of HT-SIG says: the
  window of delays is wide enough for the 400 ns between the antennas of one sender.
- **Phase.** The phase of the data follows the pilots with a mean of five symbols in every
  mode. Falcon laid one straight line over a 16-QAM frame; the phase in recordings of a
  real unit strays 0.1 rad from any line, and four in ten of its MCS 3
  packets were lost.
- LDPC words get up to 20 iterations. A word that fits needs one or two; only one that is
  nearly lost needs all.
- The descrambler works on bytes, the FCS uses the CRC32 instructions where the CPU has them, and
  `atan2f` is a polynomial (`ofdm_atan2f`). `test_ofdm.c` compares each with a plain version.
- `ofdm_bench_main.c`: adapted from Falcon's host offline replay benchmark to call
  `on_mpdu` with full 802.11 PSDUs (not linked into the goggles service).
- `onboard_synth_payload.h`: shared payload verifier for synthetic replay tests and
  the bench (matches `tools/onboard_ofdm_forensics.py --synth`).
- Radio ownership and safety are ours now (`radio_guard.c`, tested by
  `test/lane-o-onb-guard.sh`; none of it has run on goggles):
  - The guardian process puts DJI's firmware back (the receiver does it only when
    the guardian itself was killed, and only once that is certainly dead), and keeps the locks
    until that firmware answers. A receiver started meanwhile waits. In Falcon's
    version the guardian gave up the lock first, so a channel change could load
    the radio in the middle of a restore.
  - The marker file that says "the radio is not DJI's" is deleted only after a
    successful restore. Otherwise the Analog mod's part in DJI's UI tries again.
  - The guardian also acts when it is told to stop itself (tinkerglass stops all
    programs and kills them 3 s later) and when the receiver hangs for 15 s.
  - The processor's temperature comes from its own monitor (`omc`), not from log
    lines, none of which gives it. No reading, or none that changes for a minute,
    stops the radio like 82 C does. A start needs less than 75 C, so that a stop
    for heat is not followed by the next start a degree lower. It is watched
    during the load too.
  - No start while it cannot be known whether an O4 aircraft is armed. The Analog
    mod writes that, also while it is off, so that mod must be installed. With ANALOG
    chosen in Select Aircraft it uses the radio, and we refuse. Looked at again right
    before the reset; if one was armed since, DJI's service starts again and the
    radio is not reset at all.
  - A start that was refused before the radio was touched ends with exit code 3. The session
    tries that again after up to 30 s; other failures only five times in a row, as each one costs a
    reset, until the user changes something.
  - No start while OpenOFDM, fpvOS, Walksnail or Raven has the radio.
  - DJI's 2.4 GHz module is left alone for the first minute after power-on.
  - A radio that cannot be moved off O4's channels counts as a failed load, and
    the reset pulse is 120 ms instead of 20.
- `test/lane-o-onb-radio.sh` runs the goggles build of the stream client against a
  radio behind faked USB calls: requests, faults, gain, stop, decoding.
- Host tests: `test/lane-o-onb-port.sh` (unit tests, `iq_cap_safety`, synthetic
  10 MHz replay for MCS1–MCS4 and 802.11a, noise/CFO/truncated/corrupt checks);
  `test/lane-o-onb-modes.sh` (all modes, weak and joined frames, echoes, work per burst,
  with `test/onboard_ht_modes.py` as the transmitter); `test/lane-o-onb-neon.sh` (the NEON code
  against the plain one under qemu, skipped without an aarch64 compiler).
- `test/onboard/test_ofdm.c`: Falcon MAC filter, salvage, and early-abort tests
  removed; added bad-FCS and synthetic replay cases wired through lane env vars.
- **Host e2e (`test/oipc_onboard_e2e.py`):** an early version reported
  `bursts=0` / zero payloads because `merge_fiq1` summed struct index 9
  (`gain_db`, value `20` from the generator) as if it were `total_samples`
  (index 10, the first `uint64_t` sample counter; index 7 is the antenna mask).
  The transport replayed too few IQ bytes and the squelch path never saw a burst.
  Fixing the index restored non-zero `bursts` and full payload recovery in
  `test/lane-o-onb-wfb.sh`.

## What each mode needs

**Computer results only.**

Signal: the signal-to-noise ratio in the channel from which on at least 46 of 48 artificial packets
arrive, with one receiving antenna, in steps of 1 dB. "Echoes": other echoes for every packet, two sending
antennas. Processor: millions of cycles for one packet of 1468 bytes, by a model of the
Cortex-A55, and the video rate that 3000 million cycles a second (2.5 cores of 1.2 GHz) can
decode with FEC 8/12. USB, decryption and the player are not in it, and neither is the limit of
the channel itself.

| MCS | BCC, dB | LDPC, dB | LDPC + STBC, echoes, dB | BCC, cycles (Mb/s) | LDPC, cycles (Mb/s) | LDPC + STBC, cycles (Mb/s) |
|---|---|---|---|---|---|---|
| 0 | 4 | 4 | 8 | 4.2 (5.4) | 3.5 (6.4) | 3.9 (5.8) |
| 1 | 5 | 5 | 8 | 2.8 (8.2) | 2.1 (10.9) | 2.3 (9.7) |
| 2 | 7 | 5 | 10 | 2.2 (10.3) | 1.5 (15.2) | 1.7 (13.4) |
| 3 | 10 | 9 | 14 | 2.4 (9.6) | 1.6 (13.8) | 1.9 (12.2) |
| 4 | 13 | 11 | 16 | 1.9 (11.7) | 1.2 (18.4) | 1.4 (16.4) |
| 5 | 18 | 16 | 19 | 2.3 (9.8) | 1.1 (20.4) | 1.3 (18.0) |
| 6 | 19 | 17 | 21 | 1.7 (13.1) | 1.0 (22.3) | 1.1 (21.4) |
| 7 | 21 | 18 | 24 | 2.2 (10.4) | 0.9 (26.5) | 1.0 (22.7) |

- MCS 7 with LDPC, STBC and packets of 2468 bytes: 1.6 million cycles, 24.8 Mb/s.
- MCS 2 with BCC: 2.4 million cycles with STBC, 2.2 with the short guard interval, 2.3 with four
  receiving antennas.
- LDPC costs less than BCC in every mode, as long as the signal is good enough for few
  iterations. A weak one costs more. There is no separate limit for that: when bursts wait in the
  queue, the second attempts are left out, whatever made the decoder slow.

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
  (`RADIO_FLAGS_IQ88`): int8 I and Q, 30.72 MS/s, 61.4 MB/s, frames of 31744
  bytes with 15864 samples (0.516 ms), 48 frames to a request. The samples are
  those of all four antennas, combined in the radio, or of one antenna
  ([below](#four-antennas)).
- **What the decoder gets.** `FIQ1_FMT_IQ8` samples in stream order, through
  `ofdm_squelch_feed_cb`. HT20 at 30.72 MS/s has the same samples as
  half-clocked HT10 at 15.36 MS/s, so one decoder serves both. It is told the sample
  rate only to name frequencies (`cfo_hz`) as they are. The longest burst
  (`OFDM_MAX_BURST_RAW` samples) lasts half as long and holds the same 4096 bytes.
- **Level.** With one antenna: the radio's samples are 12 bits, full scale 2047. Its program sends
  the top 8 (packing shift 4), the scale of the 10 MHz stream; the client passes
  them on as they are. Frames with another shift, as OpenOFDM's program sends
  them, are brought to that scale.
- **The next Wi-Fi channel.** Its station's signal begins 11 MHz from our middle, and
  the stream takes in 15. Such a station must not open a burst, or our frame's preamble
  is lost in the middle of it. So for one stream the squelch measures the power behind a
  low-pass filter of the channel's width (`channel_power()`); the samples that are
  decoded stay as they were. A real recording of 263 packets, with a station 20 MHz
  higher on the air for 27 % of the time, gave 212 of them without a filter.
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
  (`IQP_F_NCO_500K`, which OpenOFDM uses). The log has what was found, in Hz, as
  `cfo` in the `sdr:` line. The decoder must
  therefore tolerate 500 kHz to either side plus both crystals, about 730 kHz; it
  does in the tests. The shift is off by default: the decoder subtracts each
  packet's mean, which removes the tuner's own leak only while that is at 0 Hz.
  With the leak 15 dB under the signal, synthetic MCS 2 packets at 24 dB SNR gave
  79 of 80 good ones without the shift and none with it.
- **For the first recording**, environment variables of `oipc_onboard`:

  | Variable | Values | Default at 20 MHz |
  |---|---|---|
  | `OIPC_ONBOARD_NCO` | `1`: the radio shifts the samples by 500 kHz | off |
  | `FALCON_SDR_ANT` | antenna 0 to 3, when one antenna receives | 2 |
  | `FALCON_GAIN_DB` | -20 to 31 | 20 |
  | `FALCON_SDR_AGC` | `1`: the gain follows the signal, with one antenna only | off: fixed gain |

  `--antennas 1` records one antenna as the converter gave it. With four, a
  recording has the radio's weights and scale in it.

- **Not known:** whether the goggles' processor decodes 20 MHz in real time, how
  well one antenna receives compared with four, and the right gain. When it does not
  keep up, the queue of 48 bursts stays full: new bursts are dropped, and the waiting
  ones are still decoded, 16 decoding times late with three workers. Measure the time
  for a burst first; a limit on their age belongs there if it is needed.

The first start on goggles, step by step: [docs/air-unit-20mhz.md](../../docs/air-unit-20mhz.md#5-the-first-start-on-goggles).

### Four antennas

`--antennas 4`, the default, asks the radio to combine all four into the one
stream ([`fw/hook/README.md`](../../fw/hook/README.md), "Four antennas").
`--antennas 1` takes one, and neither loads nor writes anything for the second
core. At 10 MHz the option changes nothing: the Analog mod's program sends all
four side by side, and the decoder here combines them. **Tested against
`fake_radio.c` only; nothing has run on goggles.**

- **Loading** (`iqcap_load_second()`). The combining needs the radio's second
  core, and that core needs `openipc_radio_cp.bin`. After the check of DJI's
  ten firmware words and before any core is started: refuse an image that does
  not fit, look at the word of the second core's idle loop, copy the image,
  read back all of it, clear the word with which the second core says that it is
  ready (the program clears the rest of the page both share), look at the idle word
  again, and only then replace it with the jump to the image. Until that last
  word nothing can run the image, whatever fails or dies before it. The read-back takes a console
  command for each of 557 words. An answer counts as soon as its prompt is there,
  which should make that 1 to 3 s at each start; the time is not measured yet.
- **An idle word that is not DJI's.** The check of the ten firmware words, which
  is for one antenna too, then refuses the whole start and writes
  nothing. It does the same with our own word there: the second core could be
  running the place the image goes to. Every start resets the radio and loads
  all of DJI's images first, so a second start should find DJI's word.
- **When it fails.** An image that is missing, does not fit or arrived wrong, and
  a ready word that is not clear, leave the second core as DJI has it: the start goes on with one antenna.
  When a transfer broke off, or the idle word can be neither set nor put back,
  the radio is reset and loaded once more, without the second program. When the radio's program
  refuses the stream, or three streams failed without one of 5 s between them, one antenna takes over in
  the running program. Each case writes one line, "no four antennas (...): one
  antenna (2) instead", and there is no way back to four until the next start.
- **Level.** The radio scales the sum so that packets fill the 8 bits and noise is
  3 to 8 steps, so a sample's size says nothing of the receiver. Clipping is told by the
  frame header's `peak` alone, the highest of the four on the scale of one
  antenna. The gain control needs the sizes and stays off. The squelch compares
  with the noise it sees, and the scale is made for it.
- **Gain.** The +20 dB stay. Each antenna is rounded to 8 bits before the
  sum, at the same step as a single one, so rounding and noise are equal at the
  same gain, and each clips at the same level. The sum lowers both alike.
- **Going back.** The second core's program, its idle word and the calibration
  that a stream of four antennas changes (the receivers' delays) are in the radio's memory only.
  The guardian resets the chip and starts DJI's service, which has to load
  the firmware anew. Our own loader works that way: after the same reset the chip waits
  in its boot ROM and gets all images again, with those of both cores and of
  the receiver (`cp.img`, `ap.img`, `l1c.img`). The memory itself may keep its
  content over a reset. But the idle word lies inside the second core's firmware, so
  that image overwrites our jump; our program lies behind it, where without
  the jump nothing runs it.
  A radio start brings the calibration back; OpenOFDM's authors measured that
  on goggles (`pk_cal_align()` in `fw/hook/hook.c`). DJI's service is off
  while our program is in the radio, so it cannot save the changed one.
  **Not proven until goggles are here:** that DJI's service loads the same
  images, that the idle word is DJI's again after a restore and at a second
  start, and the calibration after our own restore. To check: read
  the idle word (`G3_CP_IDLE_AT` in `fw/hook/g3_fw.h`) and the calibration tables
  (`TG_CAL_MODE_G2`) before the first start and after a restore.

The 10 MHz stream still uses the installed Analog mod's `radio_hook.bin`, which
this tree does not ship.
