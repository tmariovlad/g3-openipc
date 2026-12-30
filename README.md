# g3-openipc

A [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) mod to receive
[OpenIPC](https://openipc.org) video ([wfb-ng](https://github.com/svpcom/wfb-ng))
on DJI Goggles 3 (`zv902`, firmware `01.00.1600`).

**Status: in progress. Parts are tested on a PC only; nothing has run on
goggles, and nobody has seen a picture with it yet.**

## Two receive paths

A radio source is a program that sends wfb-ng forwarder datagrams (the
`wrxfwd_t` header followed by the wfb packet) over loopback UDP. A mod setting
chooses the source. Decoding and video output are shared.

```text
A: onboard radio      -> oipc_onboard (capture, OFDM decode) -+
                                                              +-> oipc_rx (decrypt, FEC) -> RTP -> oipc_view -> screen
B: RTL8812EU on USB-C -> oipc_usb (C++, devourer) ------------+
```

### A: onboard radio (first, the default)

- No adapter: the goggles' own radio receives. While it does, there is no O4
  link; DJI's firmware is put back afterwards.
- Reuses the capture and OFDM decoder of
  [Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon)
  (AGPL-3.0-or-later), copied into `service/onboard/`.
- Needs the Analog FPV mod of tinkerglass installed: its radio program is loaded
  for 10 MHz, and it knows whether an O4 aircraft is armed. Choose an O4 entry in
  DJI's Select Aircraft, not ANALOG: with ANALOG that mod uses the radio itself.
- Channel width 20 MHz (the default, as OpenIPC sends) or 10 MHz, as set on the
  air unit. For 20 MHz two radio programs of this mod are loaded, one for each
  of the radio's two processor cores; together they combine all four antennas.
  If that fails, or with the setting `antennas` at 1, one antenna receives.
- Decodes all an air unit can send on these widths: MCS 0 to 7, BCC or LDPC, with
  or without STBC, long or short guard interval, packets of any length:
  [docs/onboard-radio.md](docs/onboard-radio.md). How to set one up:
  [docs/air-unit-20mhz.md](docs/air-unit-20mhz.md), or for 10 MHz
  [docs/air-unit-10mhz.md](docs/air-unit-10mhz.md). Recordings of a real unit at
  20 MHz were decoded on a computer; **unverified** on goggles.
- What moving it onto the radio's DSP would take: [docs/onboard-dsp.md](docs/onboard-dsp.md).

### B: USB adapter (optional, not built yet)

- No kernel module and no change to the goggles' own radio.
- [devourer](https://github.com/OpenIPC/devourer) is GPL-2.0, so it runs as a
  separate program and is never linked with AGPL or GPL-3.0 code.
- stock tinkerglass cannot build C++: [docs/device-build.md](docs/device-build.md).
- **Unproven:** that the goggles' USB port runs as a host with this adapter in a
  tinkerglass session, and powers it. `tools/usb_probe.sh` checks that on the
  goggles; see [docs/usb-probe.md](docs/usb-probe.md).

Neither path transmits: the mod has no transmit code yet. Radio start-up
calibration may still emit RF, so keep antennas fitted. The receive key is
uploaded by the user; no key is stored in this repository.

## Tests

```sh
bash test/host-tests.sh
```

## Licence

AGPL-3.0-or-later; see [LICENSE](LICENSE), [NOTICE](NOTICE) and
[THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES).
