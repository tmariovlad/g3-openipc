# Device build (tinkerglass NDK)

This mod’s `mod.json` declares the C NDK programs (`openipc_info`, `oipc_session`, `oipc_onboard`,
`oipc_rx`, `oipc_view`, `oipc_play`). `oipc_usb` (USB adapter source under `usb/`) is deliberately not in
`build.bins` yet (below). Host tests compile, link,
and exercise the C stack and manifest on the build host; goggles binaries need the Android NDK via
`./tg dev pack` (tinkerglass SDK pinned in CI).

`build.images` declares two programs for the radio's own cores ([fw/hook](../fw/hook/README.md)), each one C file,
bare-metal Cortex-M7, no include directories or flags of its own. With NDK 26.1: `openipc_radio_hook.bin`, 12626 of 24576
bytes, and `openipc_radio_cp.bin` for the second core, 2228 of 6912, which only the stream of four antennas needs.

## What tinkerglass eb2565f9 can do today

The builder in upstream tinkerglass at commit `eb2565f9` (`host/cli/src/build.ts`):

- Compiles **C only** (`-std=gnu11`) with the NDK clang wrapper.
- Links each `build.bins` executable with `-l` entries from `libs` (bionic: `dl`, `m`, …).
- Rejects ELF `DT_NEEDED` outside `libc.so`, `libdl.so`, `libm.so`, `liblog.so`.
- Warns when total mod code size exceeds **3 MiB** (same budget `tools/check_build.sh` enforces).
- Has **no** `build.fetch`, **no** C++ driver, and **no** `libc++_static` link mode.

So **`oipc_usb` cannot be produced by stock tinkerglass yet**: it is C++17, links devourer (GPL-2.0,
to be fetched at the pinned commit in `mod.json`, embedding Realtek firmware), and needs **static libc++**
plus a **static libusb** built from the pinned libusb commit. That stays a separate program from
AGPL/GPL-3.0 code (`AGENTS.md`).

**Do not list `oipc_usb` in `build.bins` until the builder grows C++/fetch support.** With eb2565f9,
`tg dev pack` compiles every bin as C (`-std=gnu11`); a `.cpp` entry fails the whole mod build,
including the C binaries CI expects to compile.

The C binaries build with NDK 26.1 and pack into one zip of 172 KB with tinkerglass `eb2565f9` and with `f47b7cd8`
(2026-12-29, on a PC): 26,912 bytes for `oipc_session`, 169,512 for `oipc_onboard`, 37,600 for `oipc_rx`, 62,840 for
`oipc_view`. The packer checks `NEEDED` and `TEXTREL`. With LDPC and MCS 5 to 7 the decoder is larger: `oipc_onboard` compiled
with NDK 26.1 alone, not packed, has about 248,000 bytes. tinkerglass itself uses `getentropy`, which NDK 26.1 does not
declare with these flags, so an unmodified checkout needs NDK 27 or newer.
Sources for the future USB program live under `usb/` only (never link GPL-3.0 `service/oipc_wire.c`
into devourer).

## `build.fetch` (not implemented in the builder)

| Dependency | Pin | Role |
|------------|-----|------|
| [devourer](https://github.com/OpenIPC/devourer) | `8bb97044b9d59fd167ec3f3cd0c84fd76f72b816` | RTL8812EU receive path (8822E); firmware in tree as C arrays |
| [libusb](https://github.com/libusb/libusb) | `d52e355daa09f17ce64819122cb067b8a2ee0d4b` (v1.0.27) | `libusb_wrap_sys_device` on the goggles’ USB fd |

Sources are **not** committed here; see `THIRD-PARTY-NOTICES`.

## `oipc_onboard`

`service/oipc_onboard.c` with `service/onboard/` is C and is declared in `build.bins`. The host tests compile its
`__ANDROID__` parts only in `test/lane-o-onb-radio.sh`, with a faked radio; the code that loads and restores the radio
runs in no host test. It is built for the goggles' processor (`-march=armv8.2-a+dotprod+fp16`); the host checks leave
that flag out.

It needs the Analog FPV mod installed, with an O4 entry and not ANALOG chosen in Select Aircraft: that mod says whether an O4 aircraft is armed, and for 10 MHz its
`radio_hook.bin` is loaded. For 20 MHz `openipc_radio_hook.bin` from this mod's `assets` directory is loaded. Without
the Analog mod, or without the file for the chosen width, the program ends before it touches the radio, so a first
test of the picture alone with `oipc_play` ([picture-test.md](picture-test.md)) is safe with this package.

## Checking a release

```sh
bash tools/check_build.sh --manifest
# after ./tg dev pack, with tinkerglass-mod.zip unpacked in a directory:
bash tools/check_build.sh files/mods/openipc/bin/*
```

## Speed of the decoder on goggles

The benchmark needs no radio. Build it, copy it with a capture made by `tools/onboard_ofdm_forensics.py --synth`
to `/data/local/tmp`, and run it there with `--phy auto --ant best --threads 1`:

```sh
clang --target=aarch64-linux-android30 -std=gnu11 -O3 -march=armv8.2-a+dotprod+fp16 -fPIE -pie \
  -Iservice/onboard service/onboard/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx,bench_main}.c -lm -o ofdm_bench
```

It compiles with NDK 26.1; how fast it is on goggles is not known.

## Not verified

- `oipc_view` / `video_out` against real `libvdec` / `libgui` on device (host tests use fakes).
- Full `oipc_usb` link with devourer + libusb and USB host mode on hardware.
- The `__ANDROID__` capture code of `oipc_onboard` on a real radio.

No release or publishing workflow is added; CI runs host tests and reusable `mod-build` only.