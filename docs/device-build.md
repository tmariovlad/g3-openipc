# Device build (tinkerglass NDK)

This mod’s `mod.json` declares the C NDK programs (`openipc_info`, `oipc_session`, `oipc_rx`,
`oipc_view`). `oipc_usb` (USB adapter source under `usb/`) and `oipc_onboard` (onboard radio,
`service/oipc_onboard.c`) are deliberately not in `build.bins` yet (below). Host tests compile, link,
and exercise the C stack and manifest on the build host; goggles binaries need the Android NDK via
`./tg dev pack` (tinkerglass SDK pinned in CI).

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

The C binaries (`oipc_session`, `oipc_rx`, `oipc_view`, `openipc_info`) match what the builder
already supports; they still need an NDK build to verify size, `NEEDED`, and on-device behaviour.
Sources for the future USB program live under `usb/` only (never link GPL-3.0 `service/oipc_wire.c`
into devourer).

## `build.fetch` (not implemented in the builder)

| Dependency | Pin | Role |
|------------|-----|------|
| [devourer](https://github.com/OpenIPC/devourer) | `8bb97044b9d59fd167ec3f3cd0c84fd76f72b816` | RTL8812EU receive path (8822E); firmware in tree as C arrays |
| [libusb](https://github.com/libusb/libusb) | `d52e355daa09f17ce64819122cb067b8a2ee0d4b` (v1.0.27) | `libusb_wrap_sys_device` on the goggles’ USB fd |

Sources are **not** committed here; see `THIRD-PARTY-NOTICES`.

## `oipc_onboard`

`service/oipc_onboard.c` is C and is built and tested on the host by `test/lane-o-onb-wfb.sh`. It is
**not declared** in `build.bins` because its goggles build has not been checked: the host tests do not
compile the `__ANDROID__` parts of `service/onboard/`.

## Checking a release

```sh
bash tools/check_build.sh --manifest
# after ./tg dev pack:
bash tools/check_build.sh out/mod-pack/openipc/files/mods/openipc/bin/*
```

## Not verified without the NDK

- AArch64 PIE link of `oipc_rx`, `oipc_view`, and `oipc_session` (NEEDS, no `TEXTREL`, strip size).
- Whether the mod fits the 3 MiB code budget together on goggles.
- `oipc_view` / `video_out` against real `libvdec` / `libgui` on device (host tests use fakes).
- Full `oipc_usb` link with devourer + libusb and USB host mode on hardware.
- `oipc_onboard`, including the `__ANDROID__` capture code in `service/onboard/` (not declared).

No release or publishing workflow is added; CI runs host tests and reusable `mod-build` only.