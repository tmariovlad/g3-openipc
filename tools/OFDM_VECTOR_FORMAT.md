# Synthetic 10 MHz HT-MF FIQ1 captures (`tools/make_ofdm_vectors.py`)

Offline IQ vectors for host tests of the onboard 10 MHz OFDM path. Nothing in this
format is stored in the repository (no keys, no packet dumps).

## Producer

```text
python3 tools/make_ofdm_vectors.py [options] WFB_VECTOR_DIR OUT_DIR
```

`WFB_VECTOR_DIR` is the output tree from `tools/make_vectors.sh` (see
`tools/VECTOR_FORMAT.md`). Each selected `packets.wfbv` datagram whose type is
**data** (`WFB_PACKET_DATA`) or **session** (`WFB_PACKET_SESSION`) yields one air
MPDU: **802.11 MAC header (wfb-ng layout)** + datagram payload (bytes after
`wrxfwd_t`) + **IEEE 802.11 CRC-32 FCS**, modulated as **802.11n HT mixed format,
10 MHz channelization, one spatial stream, BCC, long guard interval, no STBC**,
MCS 1–4.

`--mcs` applies to every frame unless overridden per case in `meta.json` (`"mcs"`).
The forwarder `mcs_index` field from `wfb_tx -D` is **not** used (it is always 1).

## Output tree

```text
OUT_DIR/
  index.json              # {"cases": [...], "frames": [...], "skipped_packets": [...]?}
  <case_or_packet_id>/
    meta.json             # source case, packet type, MCS, PSDU length, sample span, etc.
    capture.fiq1          # FIQ1 container (see below)
```

`skipped_packets` lists datagrams that were not modulated (unknown type, truncated
length field, declared lengths that run past EOF, assembled PSDU longer than
`OFDM_MAX_PSDU_BYTES` (2048), or HT burst sample length over onboard capture
limits `OFDM_MAX_BURST_10M` / `OFDM_MAX_BURST_RAW`). Oversize PSDUs (e.g.
`k4_n8_s3993` data packets) are skipped with `psdu_exceeds_onboard_limit`. Large
but in-limit PSDUs whose modulated burst still exceeds the onboard buffers (e.g.
`k8_n12_s1448` at MCS 1) are skipped with `burst_exceeds_onboard_buffer`.
Within both limits, session and data packets produce FIQ1 files.

## `capture.fiq1` (FIQ1)

Little-endian 64-byte header (`service/onboard/fiq1.h`) followed by raw samples:

| Field | Typical synthetic value |
|-------|-------------------------|
| `magic` | `FIQ1_MAGIC` (`"FIQ1"`) |
| `version` / `hdr_size` | `1` / `64` |
| `sample_rate_hz` | `15360000` (`FIQ1_RATE_SPARROW2`) |
| `center_freq_mhz` | CLI `--freq-mhz` (default `5745`) |
| `bw_code` | `4` (10 MHz) |
| `fmt` | `1` (`FIQ1_FMT_IQ8`) or `4` (`FIQ1_FMT_IQ8X4`) |
| `ant_mask` | `0x01` (IQ8) or `0x0f` (IQ8X4) |
| `flags` | `FIQ1_FLAG_SYNTH \| FIQ1_FLAG_HT10` |
| `total_samples` | complex ticks in the body |

Body: interleaved signed 8-bit I/Q at **15.36 MS/s**. For `FIQ1_FMT_IQ8`, bytes
are `[I0, Q0, I0, Q0, …]`. For `FIQ1_FMT_IQ8X4`, each complex tick is 8 bytes
`[I0,Q0,I1,Q1,I2,Q2,I3,Q3]`; signal is shared and optional AWGN is drawn
independently per antenna.

Baseband is synthesized at **10.00 MS/s** (half-clocked HT 10 MHz), then
upsampled to 15.36 MS/s with an independently designed 192/125 polyphase
windowed-sinc interpolator (24 taps, 4.75 MHz cutoff for 10 MS/s source
Nyquist/image rejection). Optional AWGN (`--snr-db`) and carrier offset
(`--cfo-hz`) are applied after upsampling. Default `--amp-scale` is `100`.

`--snr-db` is the ratio of total signal power to noise power across the full
15.36 MS/s sample rate (both I and Q). Because the HT signal occupies about
8.75 MHz (56 subcarriers × 156.25 kHz), SNR referenced only to that occupied
bandwidth is about 2.4 dB higher than `--snr-db` for the same noise variance.

## 802.11 MAC header (wfb-ng)

24-byte header matches `third_party/wfb-ng/src/wifibroadcast.hpp` /
`include/oipc_wire.h`:

- FC: data `0x08`, To DS `0x01`
- DA: broadcast
- SA / BSSID: `57:42:` + `channel_id` (big-endian 32-bit at offsets 12 and 18)
- `channel_id = (link_id << 8) | radio_port`

FCS: CRC-32 (Ethernet polynomial, init/xor `0xFFFFFFFF`), appended little-endian.

## PHY (HT-MF @ 10 MHz)

Subcarrier maps and pilot indices are derived from IEEE 802.11 \(k\) indices, not
from `service/onboard/ofdm_tables.c`. The 64-point IDFT uses \(1/\sqrt{64}\)
time-domain scaling so int8 FIQ1 levels match the onboard decoder and
`tools/onboard_ofdm_forensics.py --synth`. Preamble: L-STF (160 samples), L-LTF (160:
32-sample GI + two 64-sample symbols), L-SIG (6 Mb/s rate `0x0B`, LENGTH
`3·N_SYM + 9`), HT-SIG (2 symbols), HT-STF, HT-LTF, data OFDM symbols. MCS 1/3
use BCC R=1/2; MCS 2/4 use R=3/4 puncturing.

## Tests

`python3 tools/make_ofdm_vectors.py --self-test` checks scrambler/CRC/interleaver
anchors, pilot polarity, STF/LTF structure, HT-SIG CRC-8 anchor, bit-level PHY
round-trip, and full **10 MS/s waveform demod** via `reference_demod_ht10_psdu`.

`test/ofdm_vector_check.py` runs the same oracle checks plus a minimal
`make_vectors.sh`-style tree (data + session packets, MCS from `meta.json`) and
asserts FIQ1 layout, sample-rate duration, 15.36->10.00 waveform recovery, and
option coverage for `--snr-db`, `--cfo-hz` and `--fmt 4`.