# Moving the onboard receiver onto the radio's DSP (10 MHz)

What it would take to run the receiver of `service/onboard/` on the CEVA-XC DSP of
the Goggles 3 radio (Sparrow2) instead of on the ARM cores. This is paper and
simulator work. **Nothing here has run on goggles.**

## Short answer

- The front end (burst detection, resampling, carrier offset, FFT, channel,
  equaliser, soft bits) is a plausible DSP load for one antenna. By instruction
  count it is about half to 60 % of what the ARM does now.
- **Plan on the Viterbi decoder staying on the ARM.** No usable hardware unit is
  known, and a software one is estimated to need most or all of the DSP by itself.
- It is not a kernel dropped into the present receiver. That one runs beside DJI's
  radio firmware. Using the DSP means replacing the radio firmware in RAM with our
  own, as the fpvOS and Avatar receivers do.
- A 64-point FFT runs in the simulator and agrees with the C receiver to 5 LSB.
  It takes 1,370 packets, far more than a kernel made for this job should.

## Labels

| Label | Meaning |
|---|---|
| **measured** | counted or timed by running code (here: on a PC; "on goggles" is said where it is) |
| **simulated** | packet counts of the timing-checked simulator; it models no memory waits |
| **estimated** | worked out from the above; the basis is given |
| **unknown** | nothing to go on |

## What the ARM code costs now (measured, instruction counts)

`ofdm_bench_main.c` and the decoder were cross-built for AArch64
(`-O3 -march=armv8.2-a+dotprod+rdma`, so the NEON paths) and run under
`qemu-aarch64` 10.0 in a Linux container on a PC, counting executed instructions
per function. Input: synthetic HT 10 MHz from
`tools/onboard_ofdm_forensics.py --synth`, 8 packets of 1,308 bytes per MCS,
SNR 28 dB, carrier offset 8 ppm, multipath 0.10, best antenna, one thread. All
packets passed their FCS, so no retry path is in these figures.

**These are instruction counts, not time, and not goggles figures.** They say
nothing about cache misses or how many instructions a Cortex-A55 starts per cycle.

Thousands of instructions per packet (share of the total):

| Stage | MCS1 | MCS2 | MCS3 | MCS4 |
|---|---|---|---|---|
| Squelch, burst cut | 183 (7 %) | 127 (6 %) | 98 (4 %) | 70 (4 %) |
| Kurtosis, burst preparation | 140 (6 %) | 96 (5 %) | 330 (14 %) | 230 (12 %) |
| Resample 15.36 to 10 MS/s | 254 (10 %) | 177 (9 %) | 138 (6 %) | 100 (5 %) |
| FFT with block scaling | 144 (6 %) | 97 (5 %) | 74 (3 %) | 51 (3 %) |
| Sync, channel, pilots, carrier and clock offset | 566 (23 %) | 448 (22 %) | 447 (20 %) | 369 (20 %) |
| Equaliser, demap, deinterleave | 201 (8 %) | 135 (7 %) | 216 (9 %) | 145 (8 %) |
| Viterbi with traceback | 694 (28 %) | 632 (32 %) | 694 (30 %) | 632 (34 %) |
| Descramble | 162 (7 %) | 162 (8 %) | 162 (7 %) | 162 (9 %) |
| FCS | 37 (1 %) | 37 (2 %) | 37 (2 %) | 37 (2 %) |
| Other | 93 (4 %) | 88 (4 %) | 86 (4 %) | 84 (4 %) |
| **Total** | 2,473 | 1,999 | 2,282 | 1,881 |
| Air time of the packet, µs | 1,688 | 1,152 | 880 | 616 |
| Instructions per µs of air time | 1,470 | 1,740 | 2,590 | 3,050 |

The totals include the idle samples between packets and one-time table set-up.
Viterbi is about 60 to 66 instructions per information bit.

Estimated: at one instruction per cycle and 1.2 GHz, back-to-back MCS4 packets
would need about 2.5 cores, 0.85 of them for Viterbi. The instructions per cycle
are a guess.

These figures are from before the descrambler took eight bits at a time, the FCS
used the CRC32 instructions and the arctangent became a polynomial. On a PC model of
the Cortex-A55 those three together save about 13 % of the cycles at MCS2
(estimated). What is left and cheaper than any DSP work: the kurtosis test, floating
point on every sample at MCS3 and MCS4 (12 to 14 %); at MCS2 it stops after the
first burst.

A side finding (measured): the NEON FFT and its portable C fallback do not give
identical results. Over the test blocks below about 15 % of outputs differ, by at
most 1 LSB. The host tests run the fallback, so the code the goggles would run is
not what CI checks.

## The DSP budget

### How much DSP there is

fpvOS's authors measured an LDPC decoder pass on goggles at 10.1 µs where its
packet count at their rate of 832 packets/µs makes 7.1 µs, a factor of 1.42
([Avatar DSP notes](https://github.com/wdunn001/g3-walksnail/blob/main/docs/avatar/DSP.md)).
Applying that factor to other code is a guess. With it, one 8 µs OFDM symbol has
room for about **4,700 simulated packets** (estimated). At 20 MHz a symbol lasts
4 µs, so only about 2,340.

The load below is the worst case: back-to-back packets, MCS4, one antenna. The
receive ring holds some milliseconds, so gaps between packets give slack.

### Stage by stage

| Stage | On the DSP? | Kernel | Packets per symbol | Label |
|---|---|---|---|---|
| Fetch samples from the ring | yes | SDK `emit_sub_ddma` carries over | ~370 if waited for (983 B at 2.25 GB/s) | estimated from a rate upstream measured on goggles |
| Burst gate and STF detection | yes | power and conjugate-product kernels of the SDK carry over in part; the running detector is new | 100 to 300 | estimated |
| L-LTF timing, carrier offset estimate | yes, once per packet | 64-tap correlator is new | 1,200 to 3,500 per packet | estimated: about 290 lags of 64 taps at 16 products a simulated packet, plus loop overhead |
| Resample to 10 MS/s | yes | new (125/192, 8 taps); fpvOS's 35/48 job is the pattern | ~600 | estimated from its simulated 41,982 packets per 1 ms block |
| Carrier offset removal | yes | the Avatar program's turning step is the pattern | 30 to 100 | estimated |
| FFT, 64 points | yes | `dsp/fft64.py`, from SDK kernels | **1,370** | simulated |
| FFT, made for this size and batched over 16 symbols | yes | a prototype, not in this repository | 86 | simulated (1,369 for 16) |
| Channel from L-LTF and HT-LTF, pilot tracking | yes; angles on the radio's M7 | new; the Avatar program's `follow` is the pattern | 100 to 400 | estimated |
| Equaliser and demap (QPSK, 16-QAM) | yes | new tables and scaling; the Avatar `soft` step is the pattern | 150 to 500 | estimated from its simulated 0.4 to 1.3 packets per carrier |
| Deinterleave | yes, or on the ARM | new table-driven gather | 200 to 600 | estimated |
| L-SIG and HT-SIG decode (72 bits a packet) | M7 or ARM | C code | negligible | estimated |
| Viterbi | **no** | none | 2,300 to 6,200 (see below) | estimated |
| Descramble, FCS | ARM | C code | - | - |
| H_dd retry, multi-antenna MRC retry, PA correction | stay on the ARM or are given up | none | unknown | unknown |

Sum without Viterbi (estimated): about 2,900 to 4,200 packets with the present
FFT (60 to 90 % of the DSP), 1,600 to 2,900 with a batched one (35 to 60 %).
A second antenna repeats fetch, resampling and FFT, which does not fit with the
present FFT. With a batched one, or with the antennas combined before the FFT as
another receiver does, it may.

No DSP version will be bit for bit the C receiver: the C code scales soft bits
with floating point and 32-bit products. Its FCS rate against SNR has to be
compared on the same samples.

### Viterbi

What is known:

- CEVA offered a Viterbi accelerator as an add-on ("tightly coupled extension")
  to the XC4500 ([BDTI](https://www.bdti.com/node/710)). It is a choice the chip
  maker takes or leaves.
- The open assembler and simulator have no instruction or register for any such
  extension.
- The DSP programs of the fpvOS and Avatar receivers do their error correction
  (LDPC, a different code) in ordinary vector instructions.

What is unknown: whether Sparrow2 was built with the extension, and whether its
modem has a convolutional decoder elsewhere that software can reach. Nothing
found says either way.

Estimated software cost: a 64-state decoder does 64 add-compare-selects per bit.
A vector operation here does 32 lanes of 16 bits, so the arithmetic alone is a
few packets per bit, but no instruction is known here for collecting the decision
bits or for the butterfly reordering. 15 to 40 packets per bit is a guess; at 156
bits per MCS4 symbol that is 2,300 to 6,200 of the 4,700 packets. The Cortex-M7
cores of the radio (416 MHz) are far too slow for it.

So Viterbi stays on the ARM. Making the air unit send LDPC instead would not help
as things stand: this receiver has no LDPC decoder, and 802.11n's LDPC codes are
not the one the existing DSP decoder was written for.

## Data between DSP and ARM

The path the other receivers use: DSP results lie in shared RAM, the radio's AP
core sends them over the internal USB bulk link, Linux reads them.

| What goes up | Rate while a packet is on air (estimated) |
|---|---|
| Raw samples, 4 antennas, int8 (today) | 123 MB/s |
| FFT bins of one antenna, 56 carriers | 28 MB/s |
| Soft bits, one byte each, MCS3/4 | 26 MB/s (13 packed) |

Two steps make sense:

1. **DSP sends bins.** Channel, equaliser and retries stay in the present C code.
   This proves loading, sample access and FFT with the fewest new parts.
2. **DSP sends soft bits.** The ARM keeps header decode, Viterbi, descrambler and
   FCS. The H_dd and MRC retries then need their own way to the data, or go.

One difference from fpvOS matters. Its bursts come on a fixed rhythm, so the host
tells the DSP where symbols are. Wi-Fi packets from an OpenIPC air unit come at
any time, so detection has to run on the DSP continuously, and the length and MCS
are known only after HT-SIG is decoded.

## Loading the DSP without writing `/system` or `/vendor`

Today `transport_sparrow2_sdr.c` leaves DJI's radio firmware running and uses the
capture hook of the installed analog mod. That hook has no command to load or start
the DSP; the OpenOFDM one has, but showed video with its own DSP code only on
Goggles N3. The
fpvOS and Avatar receivers do this instead, all in volatile RAM
([`s2_loader.c`](https://github.com/wdunn001/g3-walksnail/blob/main/service/s2_loader.c),
[`ap_dsp.h`](https://github.com/wdunn001/g3-walksnail/blob/main/dsp/m7/ap_dsp.h)):

1. Restart the radio into its bootloader over the internal USB.
2. Stage our M7 images (L1C: radio and sample ring; AP: USB bridge) and the files
   the bootloader needs, which are read from the goggles' own partitions.
3. Write the DSP boot program, image and tables into shared RAM, with their
   lengths and checksums.
4. The AP firmware checks them, sets the DSP's clock, releases it from reset.
   It is started once and not reset again: upstream warns that a reset during a
   DMA may hang the bus.
5. Leaving restores the stock radio; so does a power cycle.

Nothing is written to `/system`, `/vendor` or the radio's flash. There is no O4
link while this runs, as with the present capture.

What this adds to the work: our own receive-only L1C and AP firmware (the Avatar
receiver's L1C has no transmit code; both are AGPL-3.0), a loader, gain control
moved from the present transport to the radio side, and the flying, temperature
and restore guards kept as they are.

## The first kernel

[`dsp/fft64.py`](../dsp/fft64.py) builds a 64-point FFT from the MIT kernels in
`third_party/ceva-sdk`. [`test/lane-o-dsp-fft.sh`](../test/lane-o-dsp-fft.sh)
runs it in the simulator with timing checks against `ofdm_fft64_q15()`, with a
time limit of 120 s:

| | Result | Label |
|---|---|---|
| Largest difference from the portable C, 52 blocks | 5 LSB | simulated |
| Worst block, difference against signal | -53.7 dB | simulated |
| Against the NEON build of the same function (run once by hand) | 5 LSB, -54 dB | simulated |
| Packets for one transform | 1,370 | simulated |

The kernel scales by 1/16 where C scales by 1/64, so its input is brought down to
a peak of 5,792, where no bin can overflow, and the result is read on that scale.
Finding the peak and shifting are not in the kernel or its packet count.

It is a feasibility check, not the kernel to ship. At 64 points the general
four-step code is mostly overhead. A kernel that transforms many symbols side by
side in the vector lanes is the next piece of DSP work.

## Order of work

1. ARM savings listed above; measure on goggles.
2. Loader and receive-only radio firmware for 10 MHz; prove samples from the ring
   match the present capture.
3. Start the DSP and run the FFT on recorded blocks; compare on the chip.
4. Ring to bins (step 1 above), with detection on the DSP.
5. Soft bits.

## What only hardware can answer

| # | Question |
|---|---|
| H1 | What do the ARM stages take in time on the A55, and how hot does it get? This decides whether the DSP is needed at all. |
| H2 | Does our radio firmware receive a 10 MHz OpenIPC signal at 15.36 MS/s, with gain control, as well as the present capture? |
| H3 | Does the DSP boot from our loader for this mod, and do results match the simulator? The simulator does not know every timing rule of the chip. |
| H4 | DSP clock: the load code notes 780 MHz, the packet rate used upstream is 832 per µs. |
| H5 | The real ratio of time to simulated packets for these kernels, with memory waits and DMA. |
| H6 | Does Sparrow2 have a Viterbi unit, and how is it driven? Without documentation this may stay unanswered. |
| H7 | Do the DSP and the sample ring disturb each other, and does the radio reset or overheat under load? |
| H8 | Is the path to Linux steady enough for bins or soft bits at these rates? |
