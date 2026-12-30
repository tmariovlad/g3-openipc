# The radio hook

A program for the goggles' radio chip that sends the receiver's samples over USB: 20 MHz of spectrum around the tuned
channel, 30.72 million samples a second, from one antenna or from all four combined. `oipc_onboard` loads it for 20 MHz reception. The 10 MHz path does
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
2. Everything but the stream of one antenna: the other sample formats, the choice of an antenna, the combining of all four
   (MRC4), the second core, the signal processor's commands. 5606 bytes were left.

The combining came back in another form ([Four antennas](#four-antennas)): 12626 of the 24576 bytes that fit, and a second
image of 2228 of 6912 for the radio's second core.

## Files

| File | What |
|---|---|
| `hook.c` | the task: commands, tuning, the capture ring, the stream |
| `iq_pack.h` | layout of requests and frames, the packer |
| `stream_req.h` | which stream requests are served |
| `ap_mrc4.h` | four antennas into one: weights, level, the combining itself |
| `cp_hook.c`, `cp_hook.ld`, `cp_offload.h` | the second core's program, its place, and the page the two cores talk through |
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
| 15 stream | frames, antenna bit or `0xf`, samples per frame, flags | samples per frame, format << 16, 1 << 24 if carried on, 1 << 26 if four antennas; 0 if refused |

Any other command: `0xdead0001`. There is no command for gain: the client writes L1C's gain tables with 8.

### The stream

Flags are `0x00200501` and any of: `0x8` cache (needed for the speed), `0x20` hold DJI's search, `0x20000000` turn the
receiver's oscillator by 500 kHz (the radio tunes to X.5 MHz only), `0x10000000` wide filters, `0x4` keep the ring armed
at the end, `0x2` carry on the kept one, `0x80` all four antennas, with the mask `0xf` and `0x8`. Anything else, or a stream
longer than 32 bits can say, is refused before the radio is touched. It is also refused if the oscillator cannot be turned as asked. If the wide filters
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

### Four antennas

The ring then has int8 I and Q of all four in a sample's 8 bytes. The hook sends one sample for them, a weighted sum, in the
same frames at the same rate: USB carries no more than with one antenna, and the client's receiver is the same.

**Two cores.** Combining takes about 17 cycles a sample by llvm-mca's model of the core, before the memory's share, of
the 20 there are. So a frame is made in two halves at once, the second one by the radio's second Cortex-M7. Its program,
`openipc_radio_cp.bin`, takes the place of that core's idle loop; DJI's tasks there run on. Without it the
request is refused and one antenna still works. If it falls silent in the middle, the stream ends as it does without USB.

**Weights for each burst.** OpenOFDM's combining takes weights and level every 0.8 to 1.6 ms from lines spread evenly over
that time. On video that is always there this is right. Wi-Fi is not always there, and its receiver measures the channel
once a packet: a block with little of the packet in it gave weights that pointed anywhere, and they changed inside the packet.
Here 96 cache lines of a frame are looked at. Where their power jumps by a factor of 3, to or from what was as quiet as the
noise, a new part begins, five at most, and each part gets weights from its own strongest lines. They change at the last
quiet line before the burst. A burst less than some 3 dB above an antenna's noise mostly shows no such jump: it shares the frame's
weights with what else is in the frame. That costs nothing while there is one transmitter. A packet that goes on over the end
of a frame keeps its weights, for three frames at most.

**Level.** 16-bit sums to 8 bits with one shift for a whole frame. It goes up at once when a burst needs it, in the frame that
has the burst, and otherwise follows the noise, by one step in 64 frames at most, so that the noise is 3 to 8 steps: more, and
our decoder's squelch takes it for packets; less, and weak packets drown in the rounding. A sample's size therefore says
nothing of the receiver's level. `peak` does: the highest of the four antennas, on the scale of one antenna's stream.

The simulation: real HT20 packets on four antennas, through this header and our decoder, packets with a correct check
sum. "Ideal" are the best weights for each packet, in floating point; "before" is OpenOFDM's header, the better one of its two ways, with
pauses of 60 to 200 us between packets. The longer the pauses, the more it loses.

SNR of one antenna, in dB, from which 90 % of the packets are right; 184 packets for each dB. The first number of a pair is for one
transmitter with one channel, the second for a channel that is new for every packet, the worst case.

| channel | MCS | one antenna | before | now | ideal |
|---|---|---|---|---|---|
| flat | 1 | 4.9 / 5.1 | 3.7 / 6.1 | -1.1 / 1.9 | -1.2 / -1.2 |
| flat | 2 | 6.9 / 7.0 | 3.3 / 8.5 | 1.1 / 2.9 | 0.9 / 0.9 |
| flat | 3 | 10.0 / 9.9 | 3.9 / >12 | 3.9 / 4.3 | 3.9 / 3.9 |
| line of sight | 1 | 5.8 / 6.4 | 3.4 / 4.5 | -0.4 / 2.0 | -0.6 / -0.4 |
| line of sight | 2 | 8.7 / 8.8 | 3.7 / 8.3 | 1.8 / 2.9 | 1.8 / 1.9 |
| line of sight | 3 | 11.8 / 11.5 | 5.2 / >14 | 5.3 / 4.9 | 5.2 / 4.6 |
| echoes, 50 ns | 1 | 10.2 / 9.8 | 6.2 / 7.4 | 4.5 / 3.9 | 4.3 / 3.3 |
| echoes, 50 ns | 2 | 16.0 / 14.4 | 8.8 / >20 | 9.4 / 9.3 | 9.0 / 8.1 |
| echoes, 50 ns | 3 | 14.1 / 14.7 | 10.2 / >19 | 10.2 / 8.9 | 10.2 / 7.9 |

The rows with echoes are measured with the present decoder, the others with the one before it. With echoes, four antennas need 4 to
7 dB less than one. The first numbers there rest on eight channels only and are good to about 1 dB.

Two transmitters in turn, the case where one set of weights for a frame fails, are in `test/hook/mrc4_test.c`.

**The four receivers' delays.** Their paths can differ by a whole sample after DJI's calibration. As in the original, a
request for four antennas moves those in the longer mode to the other one with the filter a tap later, the same delay, also in the
result DJI's firmware copies it from. It stays so until the radio restarts.

**Loading.** `oipc_onboard` puts the second image at `G3_CP_HOOK_LOAD`, reads it back, clears `cp_ready` at `G3_CP_CTRL`, and
last, if the word at `G3_CP_IDLE_AT` is `G3_CP_IDLE_STOCK`, writes `G3_CP_IDLE_OURS` there ([g3_fw.h](g3_fw.h)). It asks for
four antennas by default and for one when any of this fails
([service/onboard/README.md](../../service/onboard/README.md#four-antennas)). Tested on a computer only.

## Stack use

In bytes, from `clang -fstack-usage` with the flags of `tools/build_hook.sh` (clang 17, NDK r26b), and along the deepest chain of
calls in the disassembly. That option counts nothing for the assembler loops, so their pushes are added by hand. OpenOFDM's program
at commit d744b93, compiled the same way with its header for the Goggles 3, stands next to it.

| Where | This program | OpenOFDM's | Room |
|---|---|---|---|
| second core, on DJI's idle task | 68: `cp_hook_idle` 24, the combining loop 44 | 168: 120 and 48 | unknown |
| first core, own task, besides the 32 KiB frame | 1576: 32 (alignment), `odji_sdr_task` 56, `run_iq_stream_packed` 288, `ap_mrc4_frame` 1040, `ap_mrc4_solve` 160 | 2484 | 5120 |
| the same without a frame on the stack (the fallback) | 1544 | 2452 | 4096 |

An interrupt or a task switch puts the core's registers on top: 32 bytes for the integer ones, more if it also saves the
floating point ones. That is the architecture's rule, not counted in the compiled code. On the second core nobody has measured
how much DJI's idle task has left. This program needs 100 less there than OpenOFDM's, which runs in the same place. If it did overflow,
that core would crash in RAM until the next reset.

On the first core the deepest call into DJI's firmware (`usb_send_all`) starts at 456 of the 5120, or at 424 of the 4096: at least
3.6 KiB are left for what the firmware needs there. The deepest chain of all calls no firmware.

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
[test/hook/hook_log.txt](../../test/hook/hook_log.txt), and for four antennas, with what the second core does, with
[test/hook/hook_log_four.txt](../../test/hook/hook_log_four.txt). When the log was first stored, that of the original hook on the same
radio differed from it only by what was cut, the frame's size, the fixed shift and the fixed address of the engine.

`mod.json` declares the images in `build.images`; tinkerglass installs them as `assets/openipc_radio_hook.bin` and
`assets/openipc_radio_cp.bin` of this mod.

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
- Four antennas: that both cores keep up. By instruction counts and llvm-mca a frame takes the first core 75 to 85 % of its time,
  most when bursts follow each other closely. The trailer has both cores' cycles. Also that the ring's records are as OpenOFDM
  describes them, that the second core's free memory is free, and that the delays agree after the change to the calibration.
