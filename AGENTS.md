# Working in g3-openipc

## Hard rules

1. Never write `/system` or `/vendor` on the goggles.
2. Transmitting is allowed, but nothing in the mod transmits yet. The checks in
   `test/host-tests.sh` and `test/lane-o-usb.sh` keep it that way until a
   transmit feature lands; that change updates them. It must also limit the
   power and stop when the amplifier temperature is unknown or does not change:
   with radio firmware of our own nothing measures it.
3. Never commit keys, vendor firmware, DJI dumps, device serials or decompiled code.
   Register addresses and code words needed to run on firmware 01.00.1600 are
   allowed when their origin is written next to them; firmware binaries, dumps
   and decompiled code are still not.
4. This repository is public: no host names, IP addresses other than loopback,
   local paths, user names or credentials in files or commit messages.
5. Keep GPL-2.0 code (devourer) in its own program; never link it with AGPL or
   GPL-3.0 code.
6. Never weaken or delete a test to make a run pass.
7. Never copy code from Falcon-FPV, including the `third_party/falcon-link`
   directory inside Tinkerglass-Mod-Falcon: it is GPL-2.0.
8. Never commit firmware. devourer and its firmware are fetched at build time.
9. Never push a `v*` tag or add the `tinkerglass-mod` repository topic.

## Layout

| Path | Role |
|---|---|
| `mod.json` | Schema 3 tinkerglass manifest |
| `service/` | Programs that run on the goggles |
| `fw/hook/` | Program for the goggles' radio chip that streams its samples (20 MHz) |
| `usb/` | USB adapter radio source, GPL-2.0-or-later, separate program |
| `tools/` | Test vector generator, the goggles USB probe, `build_hook.sh` for the radio hook |
| `test/` | Host tests; `host-tests.sh` runs every `test/lane-*.sh` |
| `third_party/wfb-ng/` | Part of wfb-ng at commit 1e7f0bd, unmodified, GPL-3.0 |

## Tests

```sh
bash test/host-tests.sh
```

Needs `cc`, `g++`, `python3` with numpy, `libsodium` and `libpcap` headers. With clang and lld the radio hook's
image is built and checked too; without them the test says that it was skipped, and fails if `CI` is set.
