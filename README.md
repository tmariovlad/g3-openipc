# g3-openipc

A [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) mod to receive
[OpenIPC](https://openipc.org) video ([wfb-ng](https://github.com/svpcom/wfb-ng))
on DJI Goggles 3 (`zv902`, firmware `01.00.1600`).

**Status: skeleton. It receives nothing yet and nothing has been run on goggles.**

## Plan

```text
RTL8812EU on USB-C -> openipc_usb (C++, devourer, receive only) -> UDP localhost
                   -> openipc_rx  (C: decrypt, FEC, reorder, RTP) -> hardware decoder -> screen
```

- No kernel module and no change to the goggles' own radio.
- [devourer](https://github.com/OpenIPC/devourer) is GPL-2.0, so it runs as a
  separate program and is never linked with the AGPL or GPL-3.0 code. The two
  talk over a socket using wfb-ng's forwarder header.
- Receive only: the mod has no transmit path. Chip start-up calibration may
  still emit RF, so keep antennas fitted.
- The receive key is uploaded by the user. No key is stored in this repository.

Open and unproven: that the goggles' USB port runs as a host with this adapter
in a tinkerglass session, and powers it.

## Tests

```sh
bash test/host-tests.sh
```

## Licence

AGPL-3.0-or-later; see [LICENSE](LICENSE), [NOTICE](NOTICE) and
[THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES).
