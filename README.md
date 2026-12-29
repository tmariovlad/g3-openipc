# g3-openipc

A [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) mod to receive
[OpenIPC](https://openipc.org) video ([wfb-ng](https://github.com/svpcom/wfb-ng))
on DJI Goggles 3 (`zv902`, firmware `01.00.1600`).

**Status: in progress. Parts are tested on a PC only; nothing has been built for
or run on goggles, and the mod does not yet show video.**

## Two receive paths

A radio source is a program that sends wfb-ng forwarder datagrams (the
`wrxfwd_t` header followed by the wfb packet) over loopback UDP. A mod setting
chooses the source. Decoding and video output are shared.

```text
A: RTL8812EU on USB-C -> openipc_usb (C++, devourer) ---+
                                                        +-> openipc_rx (decrypt, FEC) -> RTP -> decoder -> screen
B: onboard radio      -> capture and OFDM decode -------+
```

### A: USB adapter (first)

- No kernel module and no change to the goggles' own radio.
- [devourer](https://github.com/OpenIPC/devourer) is GPL-2.0, so it runs as a
  separate program and is never linked with AGPL or GPL-3.0 code.
- **Unproven:** that the goggles' USB port runs as a host with this adapter in a
  tinkerglass session, and powers it. `tools/usb_probe.sh` checks that on the
  goggles; see [docs/usb-probe.md](docs/usb-probe.md).

### B: onboard radio (in parallel)

- Reuses the capture and OFDM decoder of
  [Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon)
  (AGPL-3.0-or-later), copied into `service/onboard/` and ported for host tests.
- What moving it onto the radio's DSP would take: [docs/onboard-dsp.md](docs/onboard-dsp.md).
- Falcon's receiver handles 10 MHz channels. **Unverified:** that a stock
  OpenIPC air unit can transmit them.

Both paths are receive only: the mod has no transmit path. Radio start-up
calibration may still emit RF, so keep antennas fitted. The receive key is
uploaded by the user; no key is stored in this repository.

## Tests

```sh
bash test/host-tests.sh
```

## Licence

AGPL-3.0-or-later; see [LICENSE](LICENSE), [NOTICE](NOTICE) and
[THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES).
