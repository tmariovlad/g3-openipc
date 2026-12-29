# The radio hook

A program for the goggles' radio chip that sends the receiver's samples over USB: 20 MHz of spectrum around the tuned
channel, one antenna, 30.72 million samples a second. `oipc_onboard` loads it for 20 MHz reception. The 10 MHz path does
not use it: that one still takes the Analog FPV mod's program.

**It has never run on goggles.** Everything below was tested on a computer, against a simulated radio
(`test/hook/radio_sim.h`), which is as good as our understanding of the real one.

Goggles 3 with radio firmware 01.00.1600 only. Every address in [g3_fw.h](g3_fw.h) is wrong on any other.

## Origin

`fw/hook/hook.c`, `fw/hook/hook.ld` and `view/iq_pack.h` of [OpenOFDM](https://github.com/OpenOFDM/openofdm) at commit
d744b93 (v0.2.4), which come from LAP87's [OpenDJI](https://github.com/LAP87/OpenDJI); MIT License. OpenOFDM uses this
stream in its I/Q recorder. The addresses are from its `contract.json` and, for the transmitter's registers, also from
[tinkerglass-mod-fpvos](https://github.com/bkleiner/tinkerglass-mod-fpvos). They are values, written down with their
origin; there is no DJI code here.

What was cut, in two steps that can be looked up in the history of this directory:

1. Preprocessor branches that are off on the Goggles 3. The image stayed the same byte for byte (24464 bytes).
2. Everything but the one stream: the other sample formats, the choice of an antenna, the combining of all four (MRC4),
   the second core, the signal processor's commands. 5606 bytes are left of 24576 that fit.

The combining would be the next step for range. It is whole in the state after step 1; an image with it and this stream
together was 17904 bytes, so there is room. It also needs a program for the second core, which was never copied here, and
its weights and level change every 0.8 to 1.6 ms, which can be in the middle of a Wi-Fi packet.

## Files

| File | What |
|---|---|
| `hook.c` | the task: commands, tuning, the capture ring, the stream |
| `iq_pack.h` | layout of requests and frames, the packer |
| `stream_req.h` | which stream requests are served |
| `write_rule.h` | which addresses are never written |
| `g3_fw.h` | addresses and words of DJI's radio firmware |
| `g3_cpu.h` | registers, barriers, the firmware's functions; the tests replace this file |
| `hook.ld` | 24 KiB at 0x51000, in place of the start function `omc_init`, which the hook calls |

What the program on the other side has to know is in [include/oipc_radio_hook.h](../../include/oipc_radio_hook.h).

## Commands

A request is six 32-bit words, `0x494a444f`, command, `a0` to `a3`, and data for a batch write. The answer is four,
`0x494a444f`, command, status, length, and that many bytes.

| Command | Arguments | Status |
|---|---|---|
| 1 ping | | `0x4f490001`; then 9 words: tick, three registers of the capture engine, two of the radio, where DJI's firmware says that engine is, 1 if USB sends in large blocks, the frame buffer's address in fast RAM or 0 |
| 4 read | address, bytes (1 MiB at most) | 0, then the bytes |
| 8 batch write | pairs (64 at most), then address and value each | how many were written |
| 9 tune | channel word (0x0810 to 0x0887, 0x08ec to 0x0adf) | 0, `0xe0000002` not a channel, `0xe0000003` the radio did not follow |
| 14 restore | | 0; the filters, the oscillator and the search are DJI's again |
| 15 stream | frames, antenna bit, samples per frame, flags | samples per frame, format << 16, 1 << 24 if carried on; 0 if refused |

Any other command: `0xdead0001`. There is no command for gain: the client writes L1C's gain tables with 8.

### The stream

Flags are `0x00200501` and any of: `0x8` cache (needed for the speed), `0x20` hold DJI's search, `0x20000000` turn the
receiver's oscillator by 500 kHz (the radio tunes to X.5 MHz only), `0x10000000` wide filters, `0x4` keep the ring armed
at the end, `0x2` carry on the kept one. Anything else, more than one antenna, or a stream longer than 32 bits can say is
refused before the radio is touched. It is also refused if the oscillator cannot be turned as asked. If the wide filters
cannot be set the stream comes with DJI's, about 9.5 MHz to each side, which a 20 MHz Wi-Fi channel fits into.

A frame is a 16-byte header (`struct iqp_frame_hdr`) and up to 15864 samples of int8 I, int8 Q: 31744 bytes, 0.52 ms,
61.4 MB/s. `lost` counts the samples missing before the frame, `peak` is the highest of every 16th sample. After the last frame comes `struct iqp_stats`, 96 bytes.

### The level

A value is the ring's sample without its low 4 bits, in every frame; `shift` is always 4. The converter has 12 bits, so its
full scale of 2047 comes out as 127, and one step is 16. This is the scale of the four-antenna 8-bit stream.

OpenOFDM's packer picks the bits for each frame by the level of the frame before. That suits a signal that is always there.
Wi-Fi comes in packets: after a frame of noise the packet in the next one was cut off.

The price is that whatever is smaller than a step is gone, so the gain has to lift the receiver's noise to about one step.
By the constants of the Analog FPV mod's `view/gain.h`, for 10 MHz, the noise of each of I and Q is 0.8 of the converter's
steps, plus 0.33 at a gain of 0 dB, which grows with the gain. The rounding adds 4.6. So the rounding is the larger part up
to a gain of about 23 dB; at -5 dB it lies 15 dB above the noise, which a weak signal loses.

## What it does not write

[write_rule.h](write_rule.h) keeps requests off everything the transmitter hangs on. Refused:

| Range | What |
|---|---|
| `0x40005000`-`0x40005fff` | the pads, with those of the amplifiers |
| `0x48058000`-`0x48059fff` | the converters, transmit and receive |
| `0x50013150`-`0x5001315f` | release of the other cores from reset |
| `0x52000000`-`0x52ffffff` | the modem: the power amplifiers' enable bits (`0x5200c814`), antenna switches, the timed sequencer that can set them, the buses to the radio chip, the transmit and the receive front end |

A batch write is the only request that brings an address to write to. OpenOFDM's hook has a second way: it reads the address
of the capture engine from L1C's memory, which a batch write can change. Here the engine is always at `0x50020000`.

The rule keeps a wrong address away from the transmitter. It is no protection against a program that means to
transmit: the instruction memory of the radio's cores stays writable, because holding DJI's search means changing two
branches there. DJI's own firmware keeps running beside the hook and controls the amplifiers as before.

Nor does it cover the chip's clocks and their gates (`0x40001000`, `0x40004000`), GPIO (`0x48028000`-`0x4802afff`) and the
resets at `0x50013000` other than the row above. A batch write there is carried out, and may stop a part of the radio. The
addresses are from `fw/hook/s2/s2_hw.h` and `fw/hook/dsp_offload.h` of OpenOFDM at commit d744b93.

## Building and testing

```sh
bash test/lane-o-hook.sh          # everything a computer can test
bash tools/build_hook.sh OUT_DIR  # the image alone; ANDROID_NDK_HOME, or clang and lld in PATH
```

The lane also compares everything the hook does to the simulated radio, in its order, with
[test/hook/hook_log.txt](../../test/hook/hook_log.txt). When the log was first stored, that of the original hook on the same
radio differed from it only by what was cut, the frame's size, the fixed shift and the fixed address of the engine.

`mod.json` declares the image in `build.images`; tinkerglass installs it as `assets/openipc_radio_hook.bin` of this mod.

## Not verified

- That the ring's samples have 12 bits. OpenOFDM, the Analog FPV mod and tinkerglass-mod-fpvos all say so.
- Anything on goggles: that it starts, tunes and streams, and that the rule refuses nothing the client needs there.
- That the capture engine is at `0x50020000`. OpenOFDM falls back to it and fpvOS always uses it. If it lies elsewhere there
  are no samples; the ping shows where DJI's firmware has it, and a 4-byte read at `0x71202780` as well.
- The stream loop as a whole. It was rewritten around the original's waiting and gap measurement, not copied unchanged.
- Its speed. The core has about 20 cycles for a sample. The packer's inner loop has 45 instructions for four
  samples, OpenOFDM's 47, and like that one starts on a multiple of 8, which the image's test checks. The trailer says how many cycles it took and what was lost.
  A ping tells whether the frame buffer landed in the core's fast RAM; if not, a frame costs more.
- The packer's saturating instruction on the radio's core. The tests here run the C version; the Thumb code gave the same on an
  emulated Cortex-A15.
- That the whole firmware gets along without the parts that were cut.
