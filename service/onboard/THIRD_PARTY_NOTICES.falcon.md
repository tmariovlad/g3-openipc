# Third-Party Notices

Falcon for Tinkerglass is licensed under the GNU Affero General Public License v3.0 or later
(see [LICENSE](LICENSE)). The project adapts or copies the components below; each remains
under its own license and copyright.

## Copied source

| Component | Source | License | Notes |
|---|---|---|---|
| falcon-link (`third_party/falcon-link/`) | https://github.com/djedenn/falcon-fpv (`libs/falcon-link`) | GPL-2.0 | Pure C11 wire library copied unmodified: `include/falcon_link.h`, `src/falcon_link.c`, `src/crc16.c`, `src/rs_gf256.c`. Pinned commit `098f9bc45fa6ae5b197331b1375a8c94c9531332`; commit date and per-file SHA-256 are in `third_party/falcon-link/FALCON_PIN.txt`. Copyright (C) 2026 Falcon Project Contributors. |

## Adapted patterns

| Component | Source | License | Notes |
|---|---|---|---|
| tinkerglass-mod-pcdisplay | tinkerglass (`mods/pcdisplay`) | AGPL-3.0-or-later | GUI-hide lease (`core.display` `gui_hide`/`gui_hidden`), VC8000D/VIDEO0 duss HAL call sequence and Back-key watcher are adapted from PC Display. Copyright (c) 2026 Zuim. |
| tinkerglass | tinkerglass platform and Schema 3 mod SDK | Platform terms apply | Manifest schema, generated contract header, dev tooling (`pnpm tg dev pack`, `push`, `open`, `logs`) and platform headers (`tg_contract.h`, `tg_status.h`) are provided by the tinkerglass platform. |

## Related projects not bundled here

The following projects are credited for the Falcon FPV ecosystem and wire-format design. They
are not vendored in this repository:

- **OpenIPC** and the Mario AIO / SSC338Q platform work.
- **analog mod** (`mods/analog/assets/radio_hook.bin`): unmodified AP-only I12 hook that
  `sparrow2_sdr` resolves at runtime from the installed analog mod; it is never bundled in
  this repository or its package, and Falcon never transmits through it on the mod's behalf.
- **waybeam** (OpenIPC, MIT): Star6E H.265 encoder whose 4-slice CBR output and `frame-shm`
  pipeline define the air stream.
- **devourer** (OpenIPC, GPL-2.0): userspace RTL8812AU driver planned for the `devourer_usb`
  transport phase.
- **libsalvage** (OpenIPC, MIT): partial-slice salvage used in the Falcon Studio ground
  pipeline; the Goggles 3 mod assembles complete access units in `falcon_core`.
- **SDL3** (zlib), **Dear ImGui** (MIT), **FFmpeg** (GPL/LGPL), **nlohmann/json** (MIT) and
  **libusb** (LGPL-2.1): used by Falcon Studio on the ground station, not by this mod.

## Trademarks

Not affiliated with, authorized, or endorsed by DJI. DJI, Goggles 3, and related product names
are trademarks of SZ DJI Technology Co., Ltd.
