# Working in g3-openipc

## Hard rules

1. Never write `/system` or `/vendor` on the goggles.
2. Receive only. No transmit call anywhere in the mod.
3. Never commit keys, vendor firmware, DJI dumps, device serials or decompiled code.
4. This repository is public: no host names, IP addresses other than loopback,
   local paths, user names or credentials in files or commit messages.
5. Keep GPL-2.0 code (devourer) in its own program; never link it with AGPL or
   GPL-3.0 code.
6. Never weaken or delete a test to make a run pass.

## Layout

| Path | Role |
|---|---|
| `mod.json` | Schema 3 tinkerglass manifest |
| `service/` | Programs that run on the goggles |
| `test/` | Host tests; `host-tests.sh` runs every `test/lane-*.sh` |
| `third_party/wfb-ng/` | Part of wfb-ng at commit 1e7f0bd, unmodified, GPL-3.0 |

## Tests

```sh
bash test/host-tests.sh
```

Needs `cc`, `g++`, `python3` with numpy, `libsodium` and `libpcap` headers.
