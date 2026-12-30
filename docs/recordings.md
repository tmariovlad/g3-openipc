# Does a real air unit decode? Record it and look

You record a second of what the air unit sends, and the computer tells you

1. **what is in the air**: channel width, kind of packet, and which setting of the air unit is wrong, if any;
2. **whether the goggles' decoder can read it**: the same decoder that is built into the mod, run on the computer.

You can record with a HackRF One, or later with the goggles themselves. Recording only listens.

Tried with a HackRF One and one real air unit (RTL8812EU, 20 MHz, MCS 0 to 7, with and without LDPC, STBC and the short
guard interval): the tool named each setting rightly, and the decoder read the packets on a computer. **Not tried yet: a
recording made with the goggles.**

You need this repository, [Python 3](https://www.python.org/downloads/) and numpy (`pip install numpy`). Run the
commands in the folder of the repository. On Windows, if `python3` is not found, write `python`.

## 1. Prepare the air unit

Set it as in [air-unit-20mhz.md](air-unit-20mhz.md) (or [air-unit-10mhz.md](air-unit-10mhz.md)). To see what it sends as
it is, record it before you change anything.

- Both antennas mounted, a fan on the unit.
- Switch off other 5.8 GHz senders near it: video transmitters, and a router on the same channel.
- Camera running and pointed at something that moves, so that there is video to send.

## 2a. Record with a HackRF One

**Protect the HackRF.** More than -5 dBm at its input can
[damage it for good](https://hackrf.readthedocs.io/en/latest/hackrf_one.html), and an air unit sends hundreds
of times that power. So:

- never connect the air unit to the HackRF with only a cable. If you must use a cable, put attenuators of at least 60 dB
  in total between them, made for 6 GHz and for the power of the unit;
- with antennas, keep them at least 3 metres apart, and start with the unit's lowest power:
  `wifibroadcast cli -s .wireless.txpower 1` on the air unit, then `reboot` (the first start of the firmware sets 40);
- leave the amplifier of the HackRF off (`-a 0`).

The 60 dB and the 3 metres are our estimates, with a wide margin.

Install the HackRF programs ([how to](https://hackrf.readthedocs.io/en/latest/installing_hackrf_software.html); on
Windows the easiest is radioconda). Then, for channel 161:

```sh
hackrf_transfer -r channel161.iq -f 5805000000 -s 20000000 -b 20000000 -a 0 -l 16 -g 16 -n 40000000
```

| Part | Meaning |
|---|---|
| `-r channel161.iq` | **receive** into this file. Always check that it says `-r` |
| `-f 5805000000` | the frequency in Hz: 5000 + 5 x channel, in MHz |
| `-s 20000000` | 20 million samples a second, the most the HackRF can do |
| `-b 20000000` | the width of its filter. Without it the edges of a 20 MHz signal are cut off |
| `-a 0 -l 16 -g 16` | amplifier off, first and second gain |
| `-n 40000000` | stop after 2 seconds. The file has 80 MB |

A disk that is too slow loses samples; use the internal SSD. Two seconds are enough.

**HackRF with a PortaPack.** The HackRF then takes its clock from the PortaPack, not from its own crystal. With the one we
tried, that clock was so unsteady (more than 80 kHz at 5.8 GHz) that the tool saw the packets but nothing decoded. Look at
the clock after a recording:

```sh
hackrf_debug --si5351c -n 29 -r
```

`0x0e` means the HackRF's own crystal, `0x26` the clock from outside. If it is `0x26` and nothing decodes, take the
PortaPack off, or switch its clock off in its firmware.

**Gain.** The next step says under `Level` whether it was right:

- `TOO STRONG`: go farther away, or lower `-l` (steps of 8), then `-g` (steps of 2);
- `WEAK`: raise `-l` to 24 or 32, then `-g`, or go closer. Do not switch the amplifier on.

## 2b. Record with the goggles

[OpenOFDM](https://github.com/OpenOFDM/openofdm) has a recorder for the Goggles 3
([its description](https://github.com/OpenOFDM/openofdm/blob/d744b938a81837fa7e9e687c7a36a53bb887ac36/docs/TESTING.md#iq-recorder)).
It shows what the goggles' own radio hears, so it is the better proof.

1. Unplug the USB cable: the goggles cannot write to a card that a computer is using.
2. Settings, switch on Advanced settings, then More, IQ, **IQ recorder**. Choose the channel nearest to the air unit's:
   **R5** (5806 MHz) for channel 161 (5805 MHz). Press OK.
3. Set a fixed gain if you can; the tool tells you if the gain changed during the recording.
4. OK or Record starts. Stop after 2 or 3 seconds with the same button: every second takes 61 MB. BACK leaves.
5. Copy both files from the folder `OpenOFDM` of the card: `IQ_0001.iqp` and `IQ_0001.json`. Keep them side by side.

## 3. See what is in the air

```sh
python3 tools/iq_recording.py analyse channel161.iq
```

(or `IQ_0001.iqp`). For a unit with the settings of the first start it looks like this:

```text
Recording: stock.iq (HackRF, 8-bit samples), 20.00 MS/s, 0.016 s
Level: bursts at -14.5 dBFS, noise at -39.7 dBFS, 0.00 % clipped: good
Bursts: 20 bursts, shortest 632 us, middle 632 us, longest 632 us, 80 % of the time
Centre: the signal is +60 kHz from the centre of the recording
Spectrum: about 17.9 MHz wide

What is in the air, by time (one line for each kind of packet):
    20 x 20 MHz, HT, MCS 2 (QPSK 3/4), LDPC, STBC, long guard interval, 1450 bytes; 25 dB above the noise

RESULT: The goggles can receive this kind of packet, with the channel width 20 in the mod.
Whether the data in them are good, only the decoder shows: convert the recording and decode it.
```

| Line | What to look for |
|---|---|
| Level | `good`. Otherwise change the gain or the distance and record again |
| Bursts | Many, if video is being sent. `No bursts`: wrong channel, unit not sending, or much too weak |
| Centre | Up to 250 kHz is normal. If it is more, use `--offset-khz` in the next step |
| Spectrum | About 18 MHz for a 20 MHz channel, 9 MHz for a 10 MHz one |
| What is in the air | Packets of the air unit are `HT`. Lines with `legacy 802.11a` are mostly from routers and phones nearby |
| RESULT | What the goggles can do with it, and the command for each setting that is in the way. Only a 40 MHz channel, MCS 8 and above and a packet too long for its MCS are |

The signal has to be at least about 6 dB above the noise to be read, and more for a higher MCS: about 14 dB for MCS 4 and
21 dB for MCS 7 without echoes ([table](../service/onboard/README.md#what-each-mode-needs)).

## 4. Convert it

```sh
python3 tools/iq_recording.py convert channel161.iq channel161.fiq1
```

It finds the channel width by itself. Add these when they are needed:

- `--offset-khz 500` when `Centre` said `+500 kHz`: write the number as it was shown, with its sign. A recording of the
  goggles on R5 should show about -1000 kHz for channel 161, because its centre is 1 MHz higher. That is calculated, not
  measured: the radio may add 500 kHz of its own. Use the number that is shown;
- `--start 1 --seconds 2` to take only a part of a long recording.

## 5. Decode it

This step needs Linux, or [WSL](https://learn.microsoft.com/windows/wsl/install) on Windows, with a C compiler
(`sudo apt install gcc`). Build the decoder once, in a `bash` window in the folder of the repository:

```sh
cc -std=gnu11 -O2 -Iservice/onboard \
  service/onboard/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx,bench_main}.c -lm -lpthread -o /tmp/ofdm_bench
```

Then:

```sh
/tmp/ofdm_bench channel161.fiq1 --phy auto
```

Look at the line that begins with `PHY:`.

| Number | Meaning |
|---|---|
| `fcs_ok` | packets decoded without an error. **This is the answer: more than 0 means that a real signal decodes** |
| `fcs_bad` | packets found but damaged. A few are normal, also from other senders |
| `bursts` | everything that looked like the start of a packet |
| `sync_fail` | bursts that were not Wi-Fi, or too weak |
| `htsig_ok` | packets of the air unit's kind whose header the decoder read and accepts |
| `mcs0_meta` to `mcs7_meta` (line `META:`) | good packets of each MCS |
| `ht_stbc`, `ht_ldpc`, `ht_sgi` (line `OIPC:`) | how many of them have STBC, LDPC or a short guard interval; all of these are decoded |

`payload_bad` means nothing here: it compares with the artificial packets of our tests.

| Result | What it says |
|---|---|
| `fcs_ok` nearly as high as the number of packets in step 3 | The decoder works with this air unit |
| Step 3 says that the goggles can receive it, but `fcs_ok` is 0 | Our mistake, or a bad recording. Record again at another gain; if it stays, keep the file |
| Step 3 names a wrong setting | Change it on the air unit, restart it, record again |
| Good with the HackRF, bad with the goggles | The decoder is good; the goggles' radio, its gain or its frequency are not |

The decoder checks each packet, but it does not decrypt the video. A recording holds your encrypted video and whatever
else was on the channel, so do not publish it without a thought.
