# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

The hard rules, the directory layout and the test prerequisites are in [AGENTS.md](AGENTS.md), imported here:

@AGENTS.md

## What this is

A tinkerglass mod that receives OpenIPC (wfb-ng) video on DJI Goggles 3. Nothing has run on
goggles yet: every result in this repository comes from host tests or a simulator. Keep that distinction in code
comments and docs, which mark claims as verified or unverified.

## Commands

There is no build system. Each `test/lane-*.sh` compiles what it needs into a temporary directory and runs it.

```sh
bash test/host-tests.sh               # everything, as in CI
bash test/lane-o-rtp.sh               # one lane; run from the repository root
bash tools/check_build.sh --manifest  # mod.json checks only
bash tools/check_build.sh ELF...      # size budget (3 MiB) and allowed NEEDED of device binaries
```

- `host-tests.sh` picks up any new `test/lane-*.sh` by itself. It also compiles every `build.bins` program with only
  the flags and include directories `mod.json` declares, so a new source file must be added there too.
- The full run takes some 15 minutes. The slow lanes are `lane-o-panel-film.sh` (over 2 minutes, mostly
  waiting), `lane-o-rx.sh` (under 3 minutes), `lane-o-panel-guard.sh`, `lane-o-panel-strips.sh`, `lane-o-onb-port.sh`,
  `lane-o-onb-wfb.sh`, `lane-o-probe.sh` and `lane-o-vectors.sh` (each about a minute or less); the others take seconds.
- There is no separate linter: project sources compile with `-Wall -Wextra -Werror`.
- Tests need Linux (ELF, `/proc`, `prctl`, GNU `ld --wrap`). On Windows use WSL and a checkout with LF line endings
  (`git clone -c core.autocrlf=false`): there is no `.gitattributes`, and with CRLF the scripts stop at
  `set: pipefail: invalid option name`.
- Device binaries come from tinkerglass's `./tg dev pack`, which CI runs through a reusable workflow. It is not part
  of this repository.

## Architecture

Separate programs, joined only by loopback UDP and supervised by `oipc_session`:

```text
oipc_usb      (usb/, C++, devourer) --+
                                      +--> UDP 5602 --> oipc_rx --> UDP 5600 --> oipc_view --> screen
oipc_onboard  (service/onboard/)    --+    wrxfwd_t     decrypt,    RTP          depacketise,
                                           + wfb packet FEC                      hardware decode
```

- **Radio sources** take the same arguments (`--channel-id --wifi-channel --width --udp-port`; `oipc_usb` also needs
  `--device`, and `oipc_onboard` also takes `--antennas 1|4`) and send the same datagram, so everything after port
  5602 does not know which one is running.
  `channel_id` is `link_id << 8 | radio_port`.
- **`oipc_session`** (menu entry `toggle`) polls the config file, the USB adapter and the key `gs.key` in the mod's
  data directory, and restarts children with backoff. Changing `source` restarts all children; `channel`,
  `width_mhz`, `antennas` or `link_id` restart the radio and `oipc_rx`, only if they change what those programs get, and for
  `oipc_onboard` only once they stayed the same for 2 s; `codec`, `panel_lock` or `strip_form` restart only `oipc_view`. `oipc_onboard` failed if it ends within
  150 s; after five such failures in a row it is not started again until a setting, the key or the menu switch changes. Its exit
  code 3 (`OIPC_ONBOARD_EXIT_REFUSED`: the radio was not touched) does not count. The toggle's state file also has the
  text that the mod's page shows (`home` and `page` in `mod.json`). Without a valid key
  nothing runs. Paths, ports and child binaries can be overridden with the `OIPC_SESSION_*` and `TG_*` variables,
  which is how the tests drive it.
- **`oipc_rx`** is a C port of wfb-ng's aggregator (`rx.cpp`), with TweetNaCl and local ChaCha20-Poly1305 instead of
  libsodium. `lane-o-rx.sh` compares its output with the real `wfb_rx`.
- **`oipc_view`** goes `oipc_rtp` (RTP to Annex-B) -> `oipc_video` -> `video_out`, which `dlopen`s the DJI vendor
  libraries at run time. Host tests replace them through `test/oipc_video_hal_fake.c`, so the vendor ABI is untested.
  Pictures that come in strips (RTP header extension of `include/oipc_strip_ext.h`) go `oipc_rtp` -> `oipc_join`, which rewrites the
  headers of up to four H.265 streams into one for one decoder; strip k of picture n has the number count * n + k (`include/oipc_strips.h`),
  which is its pts. The joined VPS and SPS state the level of all strips together (`oipc_join_rate()`).
  `oipc_rx` hands packets with that extension on as they arrive, and all others in order, byte for byte as `wfb_rx`. `-E` does it for all
  packets and is not for whole pictures: `oipc_view` loses each repaired one. `oipc_session` does not set it. In `oipc_rtp` a strip waits for
  the one before it in its place while that can still be repaired, which depends on the air unit's k. `oipc_rx` tells it to `oipc_view` in a
  datagram of its own (`OIPCFEC` and one byte, on the video's port, only in streams with strips); `OIPC_VIEW_FEC_K` overrides it. The
  eight bytes are written out in both programs, because of their licences; `test/oipc_rx_view_test.py` runs the two together.
- **The panel's timing** (`service/panel_out.c`, setting `panel_lock`, off by default): `video_out.c` measures the camera's rate
  (`include/oipc_cadence.h`) and has the panel refresh with it (`include/fpvos_panel.h`). Before the first change it starts
  `oipc_view panel-guard`, which puts DJI's timing back however the viewer ends. Never change the timing without it, and never
  add a second place that does: a timing that stays behind ends in a restart of the goggles.
- **Pictures in strips** (`include/oipc_strips.h`, `fpvos_video_open_strips()`): one decoder gets all strips, the 2D unit copies each
  into a picture of our own. Either the picture is shown when it is complete, or (`strip_form` `direct`, off by default) strips are
  written into the picture on the panel while it reads other rows (`include/oipc_beam.h`). Nothing may assume four strips or that
  neighbours share equally many rows. `fpvos_video_submit_strip()` is fpvOS's older way with a decoder for each strip, which
  has stopped goggles: do not use it.
- **`oipc_play`** is started by hand only: it plays a film from a file through `oipc_view`, without key or radio; `-s` a film of strips.
- **`service/onboard/`** is an OFDM receiver for 10 and 20 MHz, copied from Tinkerglass-Mod-Falcon. Its capture code has safety
  guards (armed check, locks, temperature watchdog, a guardian process that restores the stock radio), decided in
  `radio_guard.c` and tested by `lane-o-onb-guard.sh`. Do not remove or bypass them. The radio is restored by the
  guardian, or by `oipc_radio_end()` once the guardian is certainly dead: never add another place that resets it. It needs the Analog mod installed (radio hook
  at 10 MHz, armed state) but not in use: while ANALOG is chosen in Select Aircraft that mod holds the radio. At 20 MHz it loads our own `openipc_radio_hook.bin` and checks its answer to a ping, and for
  four antennas `openipc_radio_cp.bin` for the radio's second core (`iqcap_load_second()`: the word that starts it is written
  last). If that program or its stream fails, one antenna goes on, with one line in the log; a firmware word that
  is not DJI's still refuses the whole start.

Test vectors are generated on every run and never stored: `tools/make_vectors.sh` runs the real `wfb_tx` in debug
mode behind `tools/run_wfb_tx_guard.sh`, and `tools/make_ofdm_vectors.py` turns those packets into radio samples.

## Things that are easy to break

- **Licence boundary.** `usb/` is GPL-2.0-or-later and must not include `include/oipc_wire.h` or link
  `service/oipc_wire.c` (GPL-3.0). `usb/oipc_usb_wire.*` duplicates the datagram layout on purpose;
  `test/oipc_usb_wire_layout_test.c` checks that the two match. Change both together.
- **Settings live in several places:** `config` in `mod.json`, `include/oipc_settings.h`, `service/oipc_settings.c`, and
  the expected values in `test/oipc_mod_manifest_test.py`, which checks `mod.json` against the header. A new one also
  goes into `service/oipc_session.c` (environment, child's arguments, the comparison that restarts the children).
- **`test/oipc_panel_fake.c` is a model**, written from what other projects report of the panel. If goggles show otherwise, correct
  the model first, see the tests fail, then the code. `lane-o-panel-lock.sh` and `lane-o-panel-strips.sh` run in virtual time
  (`test/oipc_virtual_clock.c`): a call that waits and is not wrapped there stops their clock, and the case is ended after 5 minutes.
- **`mod.json` is under test.** `tools/check_build.sh` and `test/mod_build_manifest.py` both require a fixed phrase in
  its `description` ("has never run on them", to be changed after the first run on goggles), require `oipc_onboard` with
  every source of `service/onboard/` in `build.bins`, and require that `oipc_usb` is absent. One `.cpp` entry there breaks
  the whole device build, because the tinkerglass builder compiles only C.
- **Only two lanes run `__ANDROID__` code:** `lane-o-onb-radio.sh` (`transport_sparrow2_sdr.c`, parking and tuning in
  `iq_cap_radio.c`) against the USB calls of `test/onboard/fake_radio.c`, and `lane-o-onb-guard.sh` the reads over the boot
  loader's console and what is asked before the reset. The rest of loading and restoring the radio is faked. Cross-compile
  with an NDK after every change. Decisions that can be tested belong in `radio_guard.c` or `iq_cap_safety.c`.
- **The 10 MHz requests are frozen** in `test/oipc_onboard_radio_test.py`: the Analog mod's program has to understand them.
- **`oipc_onboard` rejects channels below 94.** It accepts only 5470-5969 MHz; the setting allows 36 and up, for USB.
  The defaults, channel 161 and link ID 7669206, are OpenIPC's. The default width is 20, as OpenIPC's: onboard takes 10 or
  20 and turns 40 into 10, USB turns 10 into 20. `OIPC_ONBOARD_20MHZ` in `service/oipc_onboard.c` switches 20 MHz off.
- Nothing transmits yet: `host-tests.sh` fails if a transmit call name (such as `pcap_inject` or `AF_PACKET`) appears anywhere in `service/`,
  `usb/` or `include/`, comments included, or if any `*.key` file is in the tree.
- Copied code (`third_party/`, `service/onboard/`, `fw/hook/`, the `fpvos_*` files) has its origin and commit recorded in
  `THIRD-PARTY-NOTICES`. Keep that current when you add or change such files.

## Documentation

- [README.md](README.md): project status and the two receive paths, USB adapter and onboard radio.
- [docs/device-build.md](docs/device-build.md): NDK build limits, why `oipc_usb` cannot be built yet, devourer and
  libusb pins.
- [docs/picture-test.md](docs/picture-test.md): `oipc_play`, a test film on the goggles before any start of the radio: how to
  make one with ffmpeg, what has to be off, what each message means.
- [docs/panel-lock.md](docs/panel-lock.md): first run of the locked panel and of strips (quarters) written into the shown picture:
  order of steps, what each count in the log means, when to stop, how DJI's timing is put back by hand (`panel-guard`).
- [docs/strips.md](docs/strips.md): pictures in strips (quarters, slices, low latency): what the air unit has to send (rows, encoder
  settings, RTP header extension, marker bit; the extension is frozen, other receivers rely on it), and what the receiver does with a loss. `tools/make_strip_film.py` makes a test film.
- [docs/usb-probe.md](docs/usb-probe.md): `tools/usb_probe.sh`, which checks on the goggles whether the USB-C port can
  be a host (OTG) for the RTL8812EU adapter.
- [docs/onboard-radio.md](docs/onboard-radio.md): what an OpenIPC air unit transmits and what the onboard decoder
  takes (10 or 20 MHz, MCS 0-7, BCC or LDPC, STBC, short guard interval; not 40 MHz or two streams).
- [docs/air-unit-10mhz.md](docs/air-unit-10mhz.md): commands that set an OpenIPC air unit (RunCam WiFiLink, RTL8812EU) to
  10 MHz, MCS 2, no adaptive link, and back.
- [docs/air-unit-20mhz.md](docs/air-unit-20mhz.md): the same for 20 MHz: settings for the first test (channel 161,
  MCS 2, 4 Mb/s video, no adaptive link), and back.
- [docs/recordings.md](docs/recordings.md): record an air unit with a HackRF One or OpenOFDM's IQ recorder, then
  `tools/iq_recording.py analyse` (width, MCS, LDPC, STBC, guard interval, level, wrong settings) and `convert` to FIQ1
  for the decoder bench. When the decoder learns a mode, extend `DECODER` there; `lane-o-recordings.sh` checks it.
- [docs/onboard-dsp.md](docs/onboard-dsp.md): cost of moving the onboard receiver to the radio's CEVA DSP; the FFT
  kernel in `dsp/` runs only in the simulator.
- [fw/hook/README.md](fw/hook/README.md): the radio hook, our program for the radio chip that streams 20 MHz of I/Q samples:
  origin (OpenOFDM), commands, frame format, which registers it refuses to write, the combining of four antennas (MRC4)
  on two cores, what is unverified.
- [service/onboard/README.md](service/onboard/README.md): changes from Falcon and which frames are dropped.
  Its section "20 MHz" has the stream: request, sample format and level, frequency offset (500 kHz shift, NCO), and the
  choice of antennas and gain for a first recording; "Four antennas" has the loading of the second core's program, what
  happens when it fails, and what the restore of DJI's firmware takes back.
- [tools/VECTOR_FORMAT.md](tools/VECTOR_FORMAT.md) and [tools/OFDM_VECTOR_FORMAT.md](tools/OFDM_VECTOR_FORMAT.md):
  file formats of the wfb-ng packet vectors and the OFDM sample vectors.
- [third_party/ceva-sdk/README.md](third_party/ceva-sdk/README.md): origin of the CEVA-XC assembler and simulator.
