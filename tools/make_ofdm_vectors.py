#!/usr/bin/env python3
"""Synthesize 10 MHz 802.11n HT-MF FIQ1 captures from wfb-ng vector packets.

PHY and bit-level processing follow IEEE 802.11 (independent of service/onboard).
See tools/OFDM_VECTOR_FORMAT.md for the output layout.

SPDX-License-Identifier: AGPL-3.0-or-later
"""
from __future__ import annotations

import argparse
import json
import math
import re
import struct
import sys
import time
import zlib
from pathlib import Path
from typing import Sequence

import numpy as np

FIQ1_MAGIC = 0x31514946
FIQ1_HDR_FMT = "<IHHIIBBBBiQQQQ8s"
FIQ1_FMT_IQ8 = 1
FIQ1_FMT_IQ8X4 = 4
FIQ1_FLAG_SYNTH = 0x01
FIQ1_FLAG_HT10 = 0x02

RATE_IN = 15_360_000
RATE_10M = 10_000_000
RESAMPLE_UP = 192
RESAMPLE_DOWN = 125
RESAMPLE_TAPS = 24


def decoder_limit(name: str) -> int:
    """A buffer size of the decoder, from its own source"""
    text = (Path(__file__).resolve().parent.parent / "service" / "onboard" / "ofdm_types.h").read_text(encoding="utf-8")
    return int(re.search(rf"^#define\s+{name}\s+(\d+)", text, re.M).group(1))


OFDM_MAX_PSDU_BYTES = decoder_limit("OFDM_MAX_PSDU_BYTES")
OFDM_MAX_BURST_10M = decoder_limit("OFDM_MAX_BURST_10M")
OFDM_MAX_BURST_RAW = decoder_limit("OFDM_MAX_BURST_RAW")
# 10 -> 15.36 MS/s interpolation source is Nyquist-limited at 5.00 MHz.
# Keep a transition band below 5 MHz for image rejection in this direction.
RESAMPLE_CUTOFF_HZ = 4_750_000.0

IEEE80211_HDR_LEN = 24
WRXFWD_SIZE = 17
WFB_PACKET_SESSION = 0x2
WFB_PACKET_DATA = 0x1
WFBV_MAGIC = b"WFBV1\x00"

BCAST_DA = b"\xff\xff\xff\xff\xff\xff"
WB_PREFIX = bytes([0x57, 0x42])

# Subcarrier index k -> 64-pt FFT bin (0..31 = k, 32..63 = k negative).
def _fft_bin(k: int) -> int:
    return k & 63


def _pilot_bins() -> np.ndarray:
    return np.array([_fft_bin(k) for k in (-21, -7, 7, 21)], dtype=np.int64)


def _data_bins(k_min: int, k_max: int) -> np.ndarray:
    pilots = {-21, -7, 7, 21}
    out: list[int] = []
    for k in range(k_min, k_max + 1):
        if k == 0 or k in pilots:
            continue
        out.append(_fft_bin(k))
    return np.array(out, dtype=np.int64)


def _ltf_freq_domain(chip: Sequence[int], k_lo: int, k_hi: int) -> np.ndarray:
    freq = np.zeros(64, dtype=np.float64)
    ks = [k for k in range(k_lo, k_hi + 1) if k != 0]
    if len(chip) != len(ks):
        raise ValueError("LTF chip count mismatch")
    for k, v in zip(ks, chip):
        freq[_fft_bin(k)] = float(v)
    return freq


# IEEE 802.11 L-LTF / HT-LTF frequency sequences (Table 17-7 / HT training); not from decoder tables.
# IEEE 802.11 L-LTF / HT-LTF chips indexed by subcarrier k (negative then positive), DC skipped.
_LLTF_CHIP = [
    1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, -1, -1,
    1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1,
]
_HT_LTF_CHIP = [
    1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1,
    -1, -1, 1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1, -1, -1,
]

LLTF_FREQ = _ltf_freq_domain(_LLTF_CHIP, -26, 26)
HTLTF_FREQ = _ltf_freq_domain(_HT_LTF_CHIP, -28, 28)

_STF_SC = math.sqrt(13.0 / 6.0)
LSTF_FREQ = np.zeros(64, dtype=np.complex128)
_STF_MAP = {
    -24: 1 + 1j,
    -20: -1 - 1j,
    -16: 1 + 1j,
    -12: -1 - 1j,
    -8: -1 - 1j,
    -4: 1 + 1j,
    4: -1 - 1j,
    8: -1 - 1j,
    12: 1 + 1j,
    16: 1 + 1j,
    20: 1 + 1j,
    24: 1 + 1j,
}
for k, v in _STF_MAP.items():
    LSTF_FREQ[k & 63] = v * _STF_SC

PILOT_IDX = _pilot_bins()
DATA_IDX_48 = _data_bins(-26, 26)
DATA_IDX_52 = _data_bins(-28, 28)

LSTF_LEN = 160
LLTF_LEN = 160
OFDM_CP_LEN = 16
OFDM_FFT_LEN = 64
OFDM_SYM_SAMPLES = OFDM_CP_LEN + OFDM_FFT_LEN
LSIG_RATE_6MBPS = 0x0B

def _pilot_polarity_sequence(period: int = 127) -> list[int]:
    # IEEE 802.11 pilot polarity sequence from x^7 + x^4 + 1, start state 0x7f.
    reg = 0x7F
    out: list[int] = []
    for _ in range(period):
        fb = ((reg >> 6) ^ (reg >> 3)) & 1
        out.append(-1 if fb else 1)
        reg = ((reg << 1) | fb) & 0x7F
    return out


PILOT_POL = _pilot_polarity_sequence()
HT_PSI = np.array([[1, 1, 1, -1], [1, 1, -1, 1], [1, -1, 1, 1], [-1, 1, 1, 1]], dtype=np.int8)

HT_NDBPS = {1: 52, 2: 78, 3: 104, 4: 156}
SQRT2_INV = 1.0 / math.sqrt(2.0)
SQRT10_INV = 1.0 / math.sqrt(10.0)

_CONSTELLATION_16QAM: list[tuple[complex, tuple[int, int, int, int]]] = []
for _b0 in (0, 1):
    for _b1 in (0, 1):
        for _b2 in (0, 1):
            for _b3 in (0, 1):
                _iv = (2 * _b0 - 1) * (2 - (2 * _b1 - 1))
                _qv = (2 * _b2 - 1) * (2 - (2 * _b3 - 1))
                _CONSTELLATION_16QAM.append(
                    (complex(_iv * SQRT10_INV, _qv * SQRT10_INV), (_b0, _b1, _b2, _b3))
                )


def _interleaver_perm(ncbps: int, ncol: int) -> np.ndarray:
    nrow = ncbps // ncol
    return np.array([nrow * (k % ncol) + (k // ncol) for k in range(ncbps)], dtype=np.int64)


def _interleaver_16qam_perm() -> np.ndarray:
    ncbps, ncol, nrow, s = 208, 13, 16, 2
    out = []
    for k in range(ncbps):
        i = nrow * (k % ncol) + (k // ncol)
        j = s * (i // s) + (i + ncbps - (ncol * i) // ncbps) % s
        out.append(j)
    return np.array(out, dtype=np.int64)


INT_48 = _interleaver_perm(48, 16)
INT_96 = _interleaver_perm(96, 16)
INT_104 = _interleaver_perm(104, 13)
INT_208 = _interleaver_16qam_perm()


def parity7(x: int) -> int:
    x &= 0xFF
    x ^= x >> 4
    x ^= x >> 2
    x ^= x >> 1
    return x & 1


def bcc_encode_r12(bits: Sequence[int]) -> list[int]:
    reg = 0
    out: list[int] = []
    for b in bits:
        reg = ((reg << 1) | (int(b) & 1)) & 0x7F
        out.append(parity7(reg & 0x6D))
        out.append(parity7(reg & 0x4F))
    return out


def puncture_r34(coded_r12: Sequence[int]) -> list[int]:
    out: list[int] = []
    coded = list(coded_r12)
    for i in range(0, len(coded), 6):
        grp = coded[i : i + 6]
        if len(grp) == 6:
            out.extend([grp[0], grp[1], grp[2], grp[5]])
    return out


def scramble_bits(bits: Sequence[int], seed: int = 0x5D) -> list[int]:
    reg = seed & 0x7F
    if reg == 0:
        reg = 0x5D
    out: list[int] = []
    for b in bits:
        fb = ((reg >> 6) ^ (reg >> 3)) & 1
        reg = ((reg << 1) | fb) & 0x7F
        out.append((int(b) & 1) ^ fb)
    return out


def htsig_crc8(bits34: Sequence[int]) -> int:
    reg = 0xFF
    for b in bits34:
        fb = ((reg >> 7) ^ (int(b) & 1)) & 1
        reg = (reg << 1) & 0xFF
        if fb:
            reg ^= 0x07
    return (~reg) & 0xFF


def interleave_bits(bits: Sequence[int], perm: np.ndarray) -> list[int]:
    out = [0] * len(perm)
    for k, dst in enumerate(perm):
        out[int(dst)] = int(bits[k]) & 1
    return out


def deinterleave_bits(bits: Sequence[int], perm: np.ndarray) -> list[int]:
    return [int(bits[int(perm[k])]) & 1 for k in range(len(perm))]


def crc32_ieee80211(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            mask = -(crc & 1) & 0xEDB88320
            crc = (crc >> 1) ^ mask
    return (~crc) & 0xFFFFFFFF


def channel_id(link_id: int, radio_port: int) -> int:
    return ((link_id & 0xFFFFFF) << 8) | (radio_port & 0xFF)


def build_wfb_mac_header(channel_id_val: int, seq_num: int = 0) -> bytes:
    hdr = bytearray(IEEE80211_HDR_LEN)
    hdr[0] = 0x08
    hdr[1] = 0x01
    hdr[4:10] = BCAST_DA
    hdr[10:12] = WB_PREFIX
    cid = struct.pack(">I", channel_id_val & 0xFFFFFFFF)
    hdr[12:16] = cid
    hdr[16:18] = WB_PREFIX
    hdr[18:22] = cid
    # wfb-ng increments the on-air Sequence Control field in steps of 16 and writes it raw.
    seq_ctrl = seq_num & 0xFFF0
    hdr[22] = seq_ctrl & 0xFF
    hdr[23] = (seq_ctrl >> 8) & 0xFF
    return bytes(hdr)


def build_psdu(air_payload: bytes, channel_id_val: int, seq_num: int) -> bytes:
    body = build_wfb_mac_header(channel_id_val, seq_num) + air_payload
    fcs = crc32_ieee80211(body)
    return body + struct.pack("<I", fcs)


def ifft64(freq: np.ndarray) -> np.ndarray:
    # Match 64-point IDFT normalization used in time-domain LTF construction (sum/64).
    return np.fft.ifft(freq, n=64)


def ofdm_symbol(freq_bins: np.ndarray, cp_len: int = 16) -> np.ndarray:
    td = ifft64(freq_bins)
    return np.concatenate((td[64 - cp_len :], td))


def build_lstf_lltf() -> tuple[np.ndarray, np.ndarray]:
    stf64 = ifft64(LSTF_FREQ.astype(np.complex128))
    lstf = np.tile(stf64[:16], 10)
    lltf_td = ifft64(LLTF_FREQ.astype(np.complex128))
    # L-LTF: 32-sample GI2 + two 64-sample training symbols (160 samples @ 10 MS/s).
    lltf = np.concatenate((lltf_td[32:64], lltf_td, lltf_td))
    return lstf, lltf


def ht_burst_samples_10m(psdu_len: int, mcs: int) -> int:
    ndbps = HT_NDBPS[mcs]
    n_syms = math.ceil((16 + psdu_len * 8 + 6) / float(ndbps))
    return LSTF_LEN + LLTF_LEN + (5 + n_syms) * OFDM_SYM_SAMPLES


def resampled_burst_samples_1536(n10: int) -> int:
    return math.ceil(n10 * RESAMPLE_UP / float(RESAMPLE_DOWN))


def build_upsample_poly192() -> np.ndarray:
    # Windowed-sinc interpolation for 10.00 -> 15.36 MS/s (192/125), designed from source Nyquist.
    fc = RESAMPLE_CUTOFF_HZ / float(RATE_10M)
    # Integer centre tap (11 for 24 taps) so output n aligns with input time n*125/192 samples.
    center = (RESAMPLE_TAPS - 1) // 2
    tbl = np.zeros((RESAMPLE_UP, RESAMPLE_TAPS), dtype=np.float64)
    for phase in range(RESAMPLE_UP):
        frac = phase / float(RESAMPLE_UP)
        row: list[float] = []
        for k in range(RESAMPLE_TAPS):
            x = (k - center) - frac
            sinc = 2.0 * fc if abs(x) < 1e-12 else math.sin(2.0 * math.pi * fc * x) / (math.pi * x)
            win = 0.5 - 0.5 * math.cos(2.0 * math.pi * k / float(RESAMPLE_TAPS - 1))
            row.append(sinc * win)
        s = float(sum(row))
        tbl[phase] = np.array(row, dtype=np.float64) / s
    return tbl


_UPSAMPLE_POLY = build_upsample_poly192()


def resample_10_to_1536(sig: np.ndarray) -> np.ndarray:
    pad_l = (RESAMPLE_TAPS - 1) // 2
    pad_r = RESAMPLE_TAPS - 1 - pad_l
    padded = np.concatenate((np.zeros(pad_l, dtype=np.complex128), sig, np.zeros(pad_r, dtype=np.complex128)))
    n_out = math.ceil(len(sig) * RESAMPLE_UP / float(RESAMPLE_DOWN))
    out: list[complex] = []
    phase = 0
    idx = 0
    for _ in range(n_out):
        h = _UPSAMPLE_POLY[phase]
        chunk = padded[idx : idx + RESAMPLE_TAPS]
        out.append(complex(np.dot(chunk.real, h), np.dot(chunk.imag, h)))
        phase += RESAMPLE_DOWN
        while phase >= RESAMPLE_UP:
            phase -= RESAMPLE_UP
            idx += 1
    return np.array(out, dtype=np.complex128)


def bpsk_sig_symbol(coded48: Sequence[int], sym_idx: int, axis: complex) -> np.ndarray:
    """One header symbol: 48 coded bits on the real axis (axis 1) or on the imaginary one (axis 1j)."""
    f = np.zeros(64, dtype=np.complex128)
    p = PILOT_POL[sym_idx]
    for idx, pv in zip(PILOT_IDX, (p, p, p, -p)):
        f[idx] = pv + 0j
    for b, idx in zip(interleave_bits(coded48, INT_48), DATA_IDX_48):
        f[idx] = axis if b else -axis
    return ofdm_symbol(f)


def lsig_symbol(rate_val: int, length: int) -> np.ndarray:
    lsig_bits = [(rate_val >> i) & 1 for i in range(4)] + [0]
    lsig_bits += [(length >> i) & 1 for i in range(12)]
    lsig_bits.append(sum(lsig_bits) & 1)
    lsig_bits += [0] * 6
    return bpsk_sig_symbol(bcc_encode_r12(lsig_bits), 0, 1.0 + 0j)


def modulate_ht10_psdu(
    psdu: bytes,
    mcs: int,
    scrambler_seed: int = 0x5D,
    data_gain: float = 1.0,
    *,
    announce_mcs: int | None = None,
    stbc: int = 0,
    ldpc: bool = False,
    short_gi: bool = False,
    bw40: bool = False,
) -> np.ndarray:
    """The keyword options only change what HT-SIG announces, except short_gi, which also shortens the data symbols:
    the data stay one BCC coded stream of `mcs`. Enough for a receiver that reads the header."""
    if mcs not in HT_NDBPS:
        raise ValueError(f"unsupported HT MCS {mcs} (use 1–4)")
    lstf, lltf = build_lstf_lltf()
    parts: list[np.ndarray] = [lstf, lltf]
    psdu_len = len(psdu)
    qam16 = mcs in (3, 4)

    n_syms_data = math.ceil((16 + psdu_len * 8 + 6) / float(HT_NDBPS[mcs]))
    # HT-mixed L-SIG LENGTH covers HT-SIG×2 + HT-STF + HT-LTF + N_SYM data (3 µs/symbol).
    parts.append(lsig_symbol(LSIG_RATE_6MBPS, min(4095, 3 * n_syms_data + 9)))

    ht = [0] * 48
    for i in range(7):
        ht[i] = ((mcs if announce_mcs is None else announce_mcs) >> i) & 1
    ht[7] = int(bw40)
    for i in range(16):
        ht[8 + i] = (psdu_len >> i) & 1
    ht[24] = 1
    ht[25] = 1
    ht[26] = 1
    ht[28] = stbc & 1
    ht[29] = (stbc >> 1) & 1
    ht[30] = int(ldpc)
    ht[31] = int(short_gi)
    crc = htsig_crc8(ht[:34])
    for i in range(8):
        ht[34 + i] = (crc >> (7 - i)) & 1
    ht_coded = bcc_encode_r12(ht)
    for s in range(2):
        parts.append(bpsk_sig_symbol(ht_coded[s * 48 : (s + 1) * 48], 1 + s, 1j))

    parts.append(lstf[:80])
    parts.append(ofdm_symbol(HTLTF_FREQ.astype(np.complex128)))

    ndbps = HT_NDBPS[mcs]
    ncbps = 208 if qam16 else 104
    data_idx = DATA_IDX_52
    int_tbl = INT_208 if qam16 else INT_104

    psdu_bits: list[int] = []
    for byte in psdu:
        for b in range(8):
            psdu_bits.append((byte >> b) & 1)
    n_syms = math.ceil((16 + len(psdu_bits) + 6) / float(ndbps))
    n_info = n_syms * ndbps
    info = [0] * 16 + psdu_bits + [0] * (n_info - 16 - len(psdu_bits))
    scr = scramble_bits(info, seed=scrambler_seed)
    tail_pos = 16 + len(psdu_bits)
    for k in range(6):
        if tail_pos + k < len(scr):
            scr[tail_pos + k] = 0
    if mcs in (1, 3):
        coded = bcc_encode_r12(scr)
    else:
        coded = puncture_r34(bcc_encode_r12(scr))

    for m in range(n_syms):
        sb = interleave_bits(coded[m * ncbps : (m + 1) * ncbps], int_tbl)
        f = np.zeros(64, dtype=np.complex128)
        pp = PILOT_POL[(3 + m) % 127]
        psi = HT_PSI[m & 3]
        for idx, pv in zip(PILOT_IDX, psi):
            f[idx] = pp * pv + 0j
        if not qam16:
            for i, idx in enumerate(data_idx):
                bi = 1.0 if sb[i * 2] else -1.0
                bq = 1.0 if sb[i * 2 + 1] else -1.0
                f[idx] = complex(bi * SQRT2_INV, bq * SQRT2_INV)
        else:
            for i, idx in enumerate(data_idx):
                b0, b1, b2, b3 = sb[i * 4 : i * 4 + 4]
                iv = (2 * b0 - 1) * (2 - (2 * b1 - 1))
                qv = (2 * b2 - 1) * (2 - (2 * b3 - 1))
                f[idx] = complex(iv * SQRT10_INV, qv * SQRT10_INV)
        sym = ofdm_symbol(f, 8 if short_gi else OFDM_CP_LEN)
        if data_gain != 1.0:
            sym = sym * data_gain
        parts.append(sym)

    return np.concatenate(parts)


def clamp_i8(v: float) -> int:
    iv = int(round(v))
    if iv > 127:
        return 127
    if iv < -127:
        return -127
    return iv


def write_fiq1(
    path: Path,
    iq_bytes: bytes,
    total_samples: int,
    freq_mhz: int,
    fmt: int,
    flags: int,
) -> None:
    hdr = struct.pack(
        FIQ1_HDR_FMT,
        FIQ1_MAGIC,
        1,
        64,
        RATE_IN,
        freq_mhz,
        4,
        fmt,
        0x0F if fmt == FIQ1_FMT_IQ8X4 else 0x01,
        flags,
        20,
        total_samples,
        0,
        0,
        int(time.time()),
        b"\x00" * 8,
    )
    path.write_bytes(hdr + iq_bytes)


def read_wfb_packets(path: Path) -> list[tuple[int, bytes | None]]:
    data = path.read_bytes()
    if not data.startswith(WFBV_MAGIC):
        raise ValueError(f"{path}: bad WFBV magic")
    off = len(WFBV_MAGIC)
    out: list[tuple[int, bytes | None]] = []
    while off < len(data):
        if off + 4 > len(data):
            out.append((-1, None))
            break
        (ln,) = struct.unpack_from(">I", data, off)
        off += 4
        if off + ln > len(data):
            out.append((ln, None))
            break
        out.append((ln, data[off : off + ln]))
        off += ln
    return out


def synthesize_capture(
    psdu: bytes,
    mcs: int,
    *,
    scrambler_seed: int,
    snr_db: float | None,
    cfo_hz: float,
    amp_scale: float,
    fmt: int,
    lead_gap: int,
    trail_gap: int,
    rng: np.random.Generator,
) -> tuple[bytes, int, int, int]:
    sig10 = modulate_ht10_psdu(psdu, mcs, scrambler_seed=scrambler_seed)
    sig15 = resample_10_to_1536(sig10) * amp_scale
    if cfo_hz:
        n = np.arange(len(sig15), dtype=np.float64)
        rot = np.exp(1j * 2.0 * math.pi * cfo_hz * n / float(RATE_IN))
        sig15 = sig15 * rot
    noise_sd = 0.0
    if snr_db is not None:
        sig_pwr = float(np.mean(sig15.real**2 + sig15.imag**2))
        snr_lin = 10.0 ** (snr_db / 10.0)
        noise_sd = math.sqrt(max(sig_pwr, 1e-12) / (2.0 * snr_lin))

    bps = 8 if fmt == FIQ1_FMT_IQ8X4 else 2
    n_ant = 4 if fmt == FIQ1_FMT_IQ8X4 else 1
    buf = bytearray()

    def emit_gap(n_gap: int) -> None:
        for _ in range(n_gap):
            for _a in range(n_ant):
                if noise_sd > 0:
                    buf.append(clamp_i8(rng.normal(0, noise_sd)) & 0xFF)
                    buf.append(clamp_i8(rng.normal(0, noise_sd)) & 0xFF)
                else:
                    buf.extend((0, 0))

    emit_gap(lead_gap)
    pkt_start = lead_gap
    for s in sig15:
        if fmt == FIQ1_FMT_IQ8X4:
            for _ in range(4):
                vi = float(s.real)
                vq = float(s.imag)
                if noise_sd > 0:
                    vi += rng.normal(0, noise_sd)
                    vq += rng.normal(0, noise_sd)
                buf.append(clamp_i8(vi) & 0xFF)
                buf.append(clamp_i8(vq) & 0xFF)
        else:
            vi = float(s.real)
            vq = float(s.imag)
            if noise_sd > 0:
                vi += rng.normal(0, noise_sd)
                vq += rng.normal(0, noise_sd)
            buf.append(clamp_i8(vi) & 0xFF)
            buf.append(clamp_i8(vq) & 0xFF)
    pkt_end = pkt_start + len(sig15)
    emit_gap(trail_gap)
    total = lead_gap + len(sig15) + trail_gap
    return bytes(buf), total, pkt_start, pkt_end


def process_wfb_dir(
    wfb_dir: Path,
    out_dir: Path,
    args: argparse.Namespace,
) -> None:
    index_path = wfb_dir / "index.json"
    if index_path.is_file():
        cases = json.loads(index_path.read_text()).get("cases", [])
    else:
        cases = [wfb_dir.name]

    out_dir.mkdir(parents=True, exist_ok=True)
    rng = np.random.default_rng(args.seed)
    frames_meta: list[dict] = []
    skipped_meta: list[dict] = []

    for case_name in cases:
        case_dir = wfb_dir / case_name if index_path.is_file() else wfb_dir
        meta = json.loads((case_dir / "meta.json").read_text())
        link_id = int(meta.get("link_id", args.link_id))
        radio_port = int(meta.get("radio_port", args.radio_port))
        cid = channel_id(link_id, radio_port)
        packets = read_wfb_packets(case_dir / "packets.wfbv")
        seq = 0
        mcs = int(meta.get("mcs", args.mcs))
        for pkt_idx, (declared_len, pkt) in enumerate(packets):
            if pkt is None:
                reason = "truncated_length_field" if declared_len < 0 else "declared_length_exceeds_file"
                skipped_meta.append(
                    {
                        "case": case_name,
                        "packet_index": pkt_idx,
                        "reason": reason,
                        "declared_length": declared_len,
                    }
                )
                continue
            if len(pkt) < WRXFWD_SIZE + 1:
                skipped_meta.append({"case": case_name, "packet_index": pkt_idx, "reason": "truncated"})
                continue
            ptype = pkt[WRXFWD_SIZE]
            if ptype not in (WFB_PACKET_DATA, WFB_PACKET_SESSION):
                skipped_meta.append(
                    {"case": case_name, "packet_index": pkt_idx, "reason": f"ptype=0x{ptype:02x}"}
                )
                continue
            air = pkt[WRXFWD_SIZE:]
            psdu = build_psdu(air, cid, seq)
            if len(psdu) > OFDM_MAX_PSDU_BYTES:
                skipped_meta.append(
                    {
                        "case": case_name,
                        "packet_index": pkt_idx,
                        "reason": "psdu_exceeds_onboard_limit",
                        "psdu_len": len(psdu),
                    }
                )
                seq += 16
                continue
            n10 = ht_burst_samples_10m(len(psdu), mcs)
            n15 = resampled_burst_samples_1536(n10)
            if n10 > OFDM_MAX_BURST_10M or n15 > OFDM_MAX_BURST_RAW:
                skipped_meta.append(
                    {
                        "case": case_name,
                        "packet_index": pkt_idx,
                        "reason": "burst_exceeds_onboard_buffer",
                        "burst_samples_10m": n10,
                        "burst_samples_15m": n15,
                        "psdu_len": len(psdu),
                        "mcs": mcs,
                    }
                )
                seq += 16
                continue
            seq += 16
            seed = (args.scrambler_seed + pkt_idx) & 0x7F or 0x5D
            iq, total, p0, p1 = synthesize_capture(
                psdu,
                mcs,
                scrambler_seed=seed,
                snr_db=args.snr_db,
                cfo_hz=args.cfo_hz,
                amp_scale=args.amp_scale,
                fmt=args.fmt,
                lead_gap=args.lead_gap,
                trail_gap=args.trail_gap,
                rng=rng,
            )
            frame_id = f"{case_name}_{pkt_idx:04d}"
            frame_dir = out_dir / frame_id
            frame_dir.mkdir(parents=True, exist_ok=True)
            flags = FIQ1_FLAG_SYNTH | FIQ1_FLAG_HT10
            cap_path = frame_dir / "capture.fiq1"
            write_fiq1(cap_path, iq, total, args.freq_mhz, args.fmt, flags)
            frame_meta = {
                "id": frame_id,
                "case": case_name,
                "packet_index": pkt_idx,
                "wfb_packet_type": ptype,
                "mcs": mcs,
                "channel_id": cid,
                "psdu_len": len(psdu),
                "air_payload_len": len(air),
                "scrambler_seed": seed,
                "start_sample": p0,
                "end_sample": p1,
                "total_samples": total,
                "freq_mhz": args.freq_mhz,
            }
            (frame_dir / "meta.json").write_text(json.dumps(frame_meta, indent=2) + "\n")
            frames_meta.append(frame_meta)

    index_doc: dict = {"cases": cases, "frames": [f["id"] for f in frames_meta]}
    if skipped_meta:
        index_doc["skipped_packets"] = skipped_meta
    (out_dir / "index.json").write_text(json.dumps(index_doc, indent=2) + "\n")


def _viterbi_r12_hard(llrs: Sequence[int], n_info: int, *, tail_zero: bool = True) -> list[int]:
    # IEEE 802.11 BCC K=7, R=1/2, generators 0x6d and 0x4f.
    path = np.full(64, np.inf, dtype=np.float64)
    path[0] = 0.0
    prev_state = np.zeros((n_info, 64), dtype=np.int16)
    prev_bit = np.zeros((n_info, 64), dtype=np.uint8)

    for t in range(n_info):
        r0 = float(max(-7, min(7, int(llrs[t * 2]))))
        r1 = float(max(-7, min(7, int(llrs[t * 2 + 1]))))
        new_path = np.full(64, np.inf, dtype=np.float64)
        for st in range(64):
            base = path[st]
            if not math.isfinite(base):
                continue
            for bit in (0, 1):
                reg = ((st << 1) | bit) & 0x7F
                y0 = parity7(reg & 0x6D)
                y1 = parity7(reg & 0x4F)
                tgt0 = 6.0 if y0 else -6.0
                tgt1 = 6.0 if y1 else -6.0
                metric = base + (r0 - tgt0) * (r0 - tgt0) + (r1 - tgt1) * (r1 - tgt1)
                nxt = reg & 0x3F
                if metric < new_path[nxt]:
                    new_path[nxt] = metric
                    prev_state[t, nxt] = st
                    prev_bit[t, nxt] = bit
        path = new_path

    state = 0 if tail_zero else int(np.argmin(path))
    out = [0] * n_info
    for t in range(n_info - 1, -1, -1):
        out[t] = int(prev_bit[t, state])
        state = int(prev_state[t, state])
    return out


def _viterbi_r34_hard(punc: Sequence[int], n_info: int, *, tail_zero: bool = True) -> list[int]:
    flat: list[int] = []
    pi = 0
    for i in range(n_info):
        ph = i % 3
        if ph == 0:
            flat.append(6 if punc[pi] else -6)
            flat.append(6 if punc[pi + 1] else -6)
            pi += 2
        elif ph == 1:
            flat.append(6 if punc[pi] else -6)
            flat.append(0)
            pi += 1
        else:
            flat.append(0)
            flat.append(6 if punc[pi] else -6)
            pi += 1
    return _viterbi_r12_hard(flat, n_info, tail_zero=tail_zero)


def _preamble_data_start() -> int:
    return LSTF_LEN + LLTF_LEN + 5 * OFDM_SYM_SAMPLES


def _channel_from_htltf(sig: np.ndarray) -> np.ndarray:
    off = LSTF_LEN + LLTF_LEN + 4 * OFDM_SYM_SAMPLES
    sym = sig[off : off + OFDM_SYM_SAMPLES]
    y = np.fft.fft(sym[OFDM_CP_LEN:], n=64)
    ref = HTLTF_FREQ.astype(np.complex128)
    h = np.zeros(64, dtype=np.complex128)
    for k in range(64):
        v = ref[k]
        if v != 0:
            h[k] = y[k] / v
    return h


def _channel_from_lltf(sig: np.ndarray) -> np.ndarray:
    base = LSTF_LEN + 32
    t1 = sig[base : base + OFDM_FFT_LEN]
    t2 = sig[base + OFDM_FFT_LEN : base + 2 * OFDM_FFT_LEN]
    f1 = np.fft.fft(t1, n=64)
    f2 = np.fft.fft(t2, n=64)
    ref = LLTF_FREQ.astype(np.complex128)
    h = np.zeros(64, dtype=np.complex128)
    for k in range(64):
        v = ref[k]
        if v != 0:
            h[k] = (f1[k] + f2[k]) / (2.0 * v)
    return h


def _equalize_symbol(sym80: np.ndarray, h: np.ndarray) -> np.ndarray:
    y = np.fft.fft(sym80[OFDM_CP_LEN:], n=64)
    out = np.zeros(64, dtype=np.complex128)
    for k in range(64):
        hk = h[k]
        out[k] = y[k] / hk if abs(hk) > 1e-12 else 0.0
    return out


def _pilot_pol(sym_idx: int) -> int:
    return PILOT_POL[sym_idx % len(PILOT_POL)]


def _assert_legacy_pilots(Y: np.ndarray, sym_idx: int, label: str) -> None:
    p = _pilot_pol(sym_idx)
    expect = (p, p, p, -p)
    for i, (idx, ev) in enumerate(zip(PILOT_IDX, expect)):
        if (Y[idx].real * ev) < 0.25:
            raise AssertionError(f"{label} pilot[{i}] polarity mismatch")


def _assert_ht_data_pilots(Y: np.ndarray, sym_idx: int) -> None:
    p = _pilot_pol(3 + sym_idx)
    psi = ((1, 1, 1, -1), (1, 1, -1, 1), (1, -1, 1, 1), (-1, 1, 1, 1))[sym_idx & 3]
    for i, (idx, ev) in enumerate(zip(PILOT_IDX, psi)):
        expect = p * ev
        if (Y[idx].real * expect) < 0.25:
            raise AssertionError(f"HT-DATA symbol {sym_idx} pilot[{i}] polarity mismatch")


def _decode_lsig_fields(Y: np.ndarray) -> tuple[int, int]:
    _assert_legacy_pilots(Y, 0, "L-SIG")
    rx = [1 if Y[idx].real > 0 else 0 for idx in DATA_IDX_48]
    deint = deinterleave_bits(rx, INT_48)
    bits = _viterbi_r12_hard([6 if b else -6 for b in deint], 24, tail_zero=False)
    par = 0
    for i in range(18):
        par ^= bits[i]
    if par != 0 or bits[4] != 0:
        raise AssertionError("L-SIG parity failed")
    rate = bits[0] | (bits[1] << 1) | (bits[2] << 2) | (bits[3] << 3)
    length = sum((bits[5 + i] & 1) << i for i in range(12))
    return rate, length


def _decode_htsig_bits(Y1: np.ndarray, Y2: np.ndarray) -> list[int]:
    coded: list[int] = []
    for i, Y in enumerate((Y1, Y2), start=1):
        _assert_legacy_pilots(Y, i, "HT-SIG")
        rx = [1 if Y[idx].imag > 0 else 0 for idx in DATA_IDX_48]
        coded.extend(deinterleave_bits(rx, INT_48))
    ht_bits = _viterbi_r12_hard([6 if b else -6 for b in coded], 48, tail_zero=True)
    ht = ht_bits[:42]
    crc = htsig_crc8(ht[:34])
    crc_rx = sum((ht[34 + i] & 1) << (7 - i) for i in range(8))
    if crc != crc_rx:
        raise AssertionError("HT-SIG CRC mismatch")
    return ht


def _decode_htsig_fields(Y1: np.ndarray, Y2: np.ndarray) -> tuple[int, int]:
    ht = _decode_htsig_bits(Y1, Y2)
    mcs = sum((ht[i] & 1) << i for i in range(7))
    psdu_len = sum((ht[8 + i] & 1) << i for i in range(16))
    return mcs, psdu_len


def reference_demod_ht10_psdu(sig: np.ndarray, mcs: int, scrambler_seed: int) -> bytes:
    """Hard-decision oracle demod at 10 MS/s (no resampler), independent of onboard decoder."""
    h_ll = _channel_from_lltf(sig)
    h_ht = _channel_from_htltf(sig)
    base = LSTF_LEN + LLTF_LEN

    def y_sym(n: int, h: np.ndarray) -> np.ndarray:
        off = base + n * OFDM_SYM_SAMPLES
        return _equalize_symbol(sig[off : off + OFDM_SYM_SAMPLES], h)

    rate, lsig_len = _decode_lsig_fields(y_sym(0, h_ll))
    if rate != LSIG_RATE_6MBPS:
        raise AssertionError(f"L-SIG rate 0x{rate:02x} != 0x{LSIG_RATE_6MBPS:02x}")
    mcs_rx, psdu_len = _decode_htsig_fields(y_sym(1, h_ll), y_sym(2, h_ll))
    if mcs_rx != mcs:
        raise AssertionError(f"HT-SIG MCS {mcs_rx} != {mcs}")
    ndbps = HT_NDBPS[mcs]
    qam16 = mcs in (3, 4)
    ncbps = 208 if qam16 else 104
    int_tbl = INT_208 if qam16 else INT_104
    n_syms = math.ceil((16 + psdu_len * 8 + 6) / float(ndbps))
    expect_lsig = min(4095, 3 * n_syms + 9)
    if lsig_len != expect_lsig:
        raise AssertionError(f"L-SIG length {lsig_len} != {expect_lsig}")

    coded_all: list[int] = []
    for m in range(n_syms):
        off = _preamble_data_start() + m * OFDM_SYM_SAMPLES
        Y = _equalize_symbol(sig[off : off + OFDM_SYM_SAMPLES], h_ht)
        _assert_ht_data_pilots(Y, m)
        sbits: list[int] = []
        if not qam16:
            for idx in DATA_IDX_52:
                z = Y[idx]
                sbits.append(1 if z.real > 0 else 0)
                sbits.append(1 if z.imag > 0 else 0)
        else:
            for idx in DATA_IDX_52:
                z = Y[idx]
                _, bits4 = min(_CONSTELLATION_16QAM, key=lambda t: abs(z - t[0]) ** 2)
                sbits.extend(bits4)
        coded_chunk = deinterleave_bits(sbits, int_tbl)
        coded_all.extend(coded_chunk)

    n_payload_info = 16 + psdu_len * 8 + 6
    if mcs in (1, 3):
        dec = _viterbi_r12_hard(
            [6 if b else -6 for b in coded_all[: n_payload_info * 2]], n_payload_info
        )
    else:
        punc_len = sum(2 if i % 3 == 0 else 1 for i in range(n_payload_info))
        dec = _viterbi_r34_hard(coded_all[:punc_len], n_payload_info)
    descram = scramble_bits(dec, seed=scrambler_seed)
    payload_bits = descram[16 : 16 + psdu_len * 8]
    out = bytearray()
    for i in range(0, len(payload_bits), 8):
        byte = 0
        for b in range(8):
            byte |= (payload_bits[i + b] & 1) << b
        out.append(byte)
    return bytes(out)


def reference_roundtrip_psdu(psdu: bytes, mcs: int, seed: int) -> None:
    psdu_bits = []
    for byte in psdu:
        for b in range(8):
            psdu_bits.append((byte >> b) & 1)
    ndbps = HT_NDBPS[mcs]
    total_info = 16 + len(psdu_bits) + 6
    n_syms = math.ceil(total_info / float(ndbps))
    n_info = n_syms * ndbps
    info = [0] * 16 + psdu_bits + [0] * (n_info - 16 - len(psdu_bits))
    scr = scramble_bits(info, seed=seed)
    tail_pos = 16 + len(psdu_bits)
    for k in range(6):
        scr[tail_pos + k] = 0
    coded_r12 = bcc_encode_r12(scr)
    if mcs in (1, 3):
        dec = _viterbi_r12_hard([6 if b else -6 for b in coded_r12[: total_info * 2]], total_info)
    else:
        punc = puncture_r34(coded_r12)
        punc_len = sum(2 if i % 3 == 0 else 1 for i in range(total_info))
        dec = _viterbi_r34_hard(punc[:punc_len], total_info)
    if dec != scr[:total_info]:
        raise AssertionError(f"MCS{mcs} PHY round-trip failed")


def _check_interleaver_roundtrip(perm: np.ndarray) -> None:
    src = [(k ^ (k >> 1)) & 1 for k in range(len(perm))]
    enc = interleave_bits(src, perm)
    dec = deinterleave_bits(enc, perm)
    if dec != src:
        raise AssertionError("interleaver round-trip failed")


def _scrambler_known_sequence() -> None:
    # IEEE 802.11 scrambler sequence for seed 0x5D and all-zero input bits (first 32 bits).
    expect = [0, 1, 1, 0, 1, 1, 0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 1]
    got = scramble_bits([0] * len(expect), seed=0x5D)
    if got != expect:
        raise AssertionError("scrambler sequence mismatch")


def _check_stf_lltf_properties() -> None:
    lstf, lltf = build_lstf_lltf()
    if len(lstf) != LSTF_LEN or len(lltf) != LLTF_LEN:
        raise AssertionError("preamble lengths mismatch")
    # L-STF: ten repetitions of a 16-sample short symbol.
    for i in range(1, 10):
        if not np.allclose(lstf[0:16], lstf[i * 16 : (i + 1) * 16], atol=1e-10):
            raise AssertionError("L-STF periodicity mismatch")
    # L-LTF: GI2 (32 samples) followed by two equal 64-sample symbols.
    if not np.allclose(lltf[32:96], lltf[96:160], atol=1e-10):
        raise AssertionError("L-LTF repetition mismatch")


def _check_pilot_sequence_anchor() -> None:
    expect = [1, 1, 1, 1, -1, -1, -1, 1, -1, -1, -1, -1, 1, 1, -1, 1]
    if PILOT_POL[: len(expect)] != expect:
        raise AssertionError("pilot polarity anchor mismatch")


def _check_puncture_r34_anchor() -> None:
    # K=7 R=1/2 impulse ([1] + six tail zeros) then IEEE 802.11 R=3/4 puncturing.
    coded = bcc_encode_r12([1] + [0] * 6)
    expect_coded = [1, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 1]
    if coded != expect_coded:
        raise AssertionError("BCC R=1/2 impulse anchor mismatch")
    if puncture_r34(coded) != [1, 1, 0, 1, 1, 1, 0, 0]:
        raise AssertionError("R=3/4 puncture anchor mismatch")


def _check_resampler_group_delay() -> None:
    for n_in in (0, 10, 37):
        sig = np.zeros(256, dtype=np.complex128)
        sig[n_in] = 1.0 + 0.0j
        out = resample_10_to_1536(sig)
        peak = int(np.argmax(np.abs(out)))
        expect = int(round(n_in * RESAMPLE_UP / float(RESAMPLE_DOWN)))
        if abs(peak - expect) > 1:
            raise AssertionError(
                f"resampler delay: impulse at {n_in} peaks at {peak}, expected ~{expect}"
            )


def _install_test_timeout(seconds: int = 300) -> None:
    import signal

    def _on_alarm(_signum, _frame) -> None:
        raise TimeoutError(f"self-test exceeded {seconds}s")

    signal.signal(signal.SIGALRM, _on_alarm)
    signal.alarm(seconds)


def run_self_tests() -> None:
    _install_test_timeout()
    _scrambler_known_sequence()
    _check_stf_lltf_properties()
    _check_pilot_sequence_anchor()
    _check_puncture_r34_anchor()
    _check_resampler_group_delay()
    bits = [0, 1, 1, 0, 1, 0]
    scr = scramble_bits(bits, seed=0x5D)
    if scramble_bits(scr, seed=0x5D) != bits:
        raise AssertionError("scrambler self-inverse failed")
    if crc32_ieee80211(b"123456789") != 0xCBF43926:
        raise AssertionError("CRC-32 IEEE 802.11 reference mismatch")
    for perm in (INT_48, INT_96, INT_104, INT_208):
        _check_interleaver_roundtrip(perm)
    if int(INT_48[1]) != 3 or int(INT_48[16]) != 1:
        raise AssertionError("INT_48 anchor mismatch")
    if int(INT_104[1]) != 8 or int(INT_104[13]) != 1:
        raise AssertionError("INT_104 anchor mismatch")
    if int(INT_208[1]) != 17 or int(INT_208[26]) != 2 or int(INT_208[207]) != 207:
        raise AssertionError("INT_208 anchor mismatch")
    # IEEE 802.11 HT-SIG CRC (20.3.9.4.4): worked example m0..m33 -> c7..c0 = 10101000.
    ht_crc_bits = [
        1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
    ]
    ht_crc = htsig_crc8(ht_crc_bits)
    expect_crc_bits = [1, 0, 1, 0, 1, 0, 0, 0]
    got_crc_bits = [(ht_crc >> (7 - i)) & 1 for i in range(8)]
    if got_crc_bits != expect_crc_bits:
        raise AssertionError("HT-SIG CRC IEEE 802.11 example mismatch")
    msg = bytes([0x11, 0x22, 0x33, 0x44, 0xAA, 0x55, 0x0F, 0xF0])
    psdu = build_psdu(msg, channel_id(0, 0), 0)
    body = psdu[:-4]
    fcs_rx = struct.unpack("<I", psdu[-4:])[0]
    # Bit-at-a-time CRC (Ethernet poly) must agree with table-driven zlib on the same body.
    bit_crc = 0xFFFFFFFF
    for byte in body:
        bit_crc ^= byte
        for _ in range(8):
            mask = -(bit_crc & 1) & 0xEDB88320
            bit_crc = (bit_crc >> 1) ^ mask
    bit_crc = (~bit_crc) & 0xFFFFFFFF
    if bit_crc != fcs_rx or (zlib.crc32(body) & 0xFFFFFFFF) != fcs_rx:
        raise AssertionError("FCS mismatch across CRC implementations")
    for mcs in (1, 2, 3, 4):
        reference_roundtrip_psdu(psdu, mcs, 0x5D)
        sig = modulate_ht10_psdu(psdu, mcs, scrambler_seed=0x5D)
        if len(sig) < _preamble_data_start():
            raise AssertionError("burst shorter than HT preamble")
        rms = float(np.sqrt(np.mean(sig.real**2 + sig.imag**2)))
        if rms < 0.05:
            raise AssertionError(f"MCS{mcs} baseband RMS {rms} too small")
        recovered = reference_demod_ht10_psdu(sig, mcs, 0x5D)
        if recovered != psdu:
            raise AssertionError(f"MCS{mcs} waveform demod mismatch")
    # HT-SIG spans two continuous R=1/2 codewords; regression for length >= 1024 B MPDUs.
    large_air = bytes(1100)
    large_psdu = build_psdu(large_air, channel_id(0, 0), 0)
    if len(large_psdu) < 1024:
        raise AssertionError("large PSDU test vector too short")
    large_sig = modulate_ht10_psdu(large_psdu, 2, scrambler_seed=0x5D)
    if reference_demod_ht10_psdu(large_sig, 2, 0x5D) != large_psdu:
        raise AssertionError("large PSDU waveform demod mismatch")
    print("make_ofdm_vectors self-tests passed", flush=True)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true", help="run built-in PHY self-tests")
    ap.add_argument("wfb_dir", nargs="?", type=Path, help="make_vectors.sh output directory")
    ap.add_argument("out_dir", nargs="?", type=Path, help="FIQ1 output directory")
    ap.add_argument("--mcs", type=int, default=2, choices=[1, 2, 3, 4])
    ap.add_argument("--link-id", type=int, default=0)
    ap.add_argument("--radio-port", type=int, default=0)
    ap.add_argument("--freq-mhz", type=int, default=5745)
    ap.add_argument("--fmt", type=int, default=FIQ1_FMT_IQ8, choices=[FIQ1_FMT_IQ8, FIQ1_FMT_IQ8X4])
    ap.add_argument("--snr-db", type=float, default=None)
    ap.add_argument("--cfo-hz", type=float, default=0.0)
    ap.add_argument("--amp-scale", type=float, default=100.0)
    ap.add_argument("--scrambler-seed", type=int, default=0x5D)
    ap.add_argument("--seed", type=int, default=1, help="RNG seed for noise")
    ap.add_argument("--lead-gap", type=int, default=640)
    ap.add_argument("--trail-gap", type=int, default=320)
    args = ap.parse_args(argv)

    if args.self_test:
        run_self_tests()
        return 0
    if args.wfb_dir is None or args.out_dir is None:
        ap.error("WFB_VECTOR_DIR and OUT_DIR are required unless --self-test")
    process_wfb_dir(args.wfb_dir.resolve(), args.out_dir.resolve(), args)
    print(f"wrote OFDM vectors under {args.out_dir}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())