#!/usr/bin/env python3
"""Radio recordings of an OpenIPC air unit: what is in them, and conversion for this mod's decoder.

  analyse RECORDING           says in plain words what the air unit sends and which setting is wrong
  convert RECORDING OUT.fiq1  writes the samples the decoder reads (service/onboard/fiq1.h)

RECORDING is a file of `hackrf_transfer -r` (int8 I, int8 Q, 20 MS/s unless --rate says otherwise), an IQ_NNNN.iqp of
OpenOFDM's IQ recorder with its IQ_NNNN.json beside it, or a .fiq1. How to use it: docs/recordings.md.

SPDX-License-Identifier: AGPL-3.0-or-later
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterator

import numpy as np

import make_ofdm_vectors as phy

FIQ1_MAGIC = struct.pack("<I", phy.FIQ1_MAGIC)
RATE_OF_WIDTH = {10: phy.RATE_IN, 20: 2 * phy.RATE_IN}

# What the decoder of service/onboard/ takes. The only place to change here when it learns more; the header of a packet
# is read and named whatever this says.
DECODER = {"width": (10, 20), "mcs": (1, 2, 3, 4), "ldpc": (False,), "stbc": (0,), "short_gi": (False,)}

# A frame of OpenOFDM's radio program (view/iq_pack.h, struct iqp_frame_hdr): magic, sequence number, format, shift,
# samples, peak, samples lost before it. A value v of a frame with shift s stands for (2v+1) << (s-1).
IQP_MAGIC = b"IQP1"
IQP_HDR = struct.Struct("<4sHBBHHI")
IQP_NAMES = {8: "IQ88_27M", 9: "IQ66_27M", 12: "IQ88_30M"}
IQP_RATES = {8: 27_000_000, 9: 27_000_000, 12: 30_720_000}
IQP_FULL_SCALE = 2048.0

CHUNK = 1 << 20
MIN_SECONDS = 0.0002


class RecordingError(Exception):
    """The file or an option cannot be used; the text is for the user."""


# ---- reading ----

class RawRecording:
    """Interleaved int8 samples of one rate: a HackRF file, or the body of a .fiq1"""

    def __init__(self, path: Path, rate: int, offset: int = 0, antennas: int = 1, full: float = 127.0):
        self.path, self.rate, self.offset, self.stride, self.full = path, rate, offset, 2 * antennas, full
        self.n = max(0, path.stat().st_size - offset) // self.stride
        self.notes: list[str] = []
        self.freq_mhz = self.gain_db = self.unix_s = self.lost = 0
        self.kind = "HackRF, 8-bit samples"

    def read(self, start: int, count: int) -> tuple[np.ndarray, np.ndarray]:
        """Samples (complex) and which of them are at the end of the scale"""
        with open(self.path, "rb") as f:
            f.seek(self.offset + start * self.stride)
            data = f.read(max(0, min(count, self.n - start)) * self.stride)
        v = np.frombuffer(data, dtype=np.int8).reshape(-1, self.stride)[:, :2]
        clipped = ((v >= 127) | (v <= -127)).any(axis=1)
        return v[:, 0].astype(np.float32) + 1j * v[:, 1].astype(np.float32), clipped


class IqpRecording:
    """The frames of OpenOFDM's IQ recorder, in one or more files that are one stream"""

    def __init__(self, path: Path):
        self.path, self.full = path, IQP_FULL_SCALE
        self.notes: list[str] = []
        self.freq_mhz = self.gain_db = self.unix_s = 0
        self.parts = [path]
        base = re.match(r"(.*IQ_\d+)\.iqp$", str(path))
        while base and Path(f"{base[1]}_{len(self.parts) + 1}.iqp").exists():
            self.parts.append(Path(f"{base[1]}_{len(self.parts) + 1}.iqp"))
        self.sizes = [p.stat().st_size for p in self.parts]
        self._index()
        if base:
            self._sidecar(Path(base[1] + ".json"))
        self.kind = f"OpenOFDM IQ recorder, {IQP_NAMES[self.fmt]}"

    def _bytes(self, at: int, count: int) -> bytes:
        out = b""
        for path, size in zip(self.parts, self.sizes):
            if at < size and count > 0:
                with open(path, "rb") as f:
                    f.seek(at)
                    piece = f.read(min(count, size - at))
                out += piece
                count -= len(piece)
                at += len(piece)
            at -= size
        return out

    def _index(self) -> None:
        """Where each frame is, in the files and in time; stops at the first one that is not a frame"""
        total, at, pos, self.lost, self.fmt = sum(self.sizes), 0, 0, 0, 0
        where, first, count, shift = [], [], [], []
        buf, buf_at = b"", 0
        while at < total:
            if at + IQP_HDR.size > buf_at + len(buf):
                buf, buf_at = self._bytes(at, 1 << 22), at
            if len(buf) - (at - buf_at) < IQP_HDR.size:
                self.notes.append("The last frame is cut off and left out.")
                break
            magic, _seq, fmt, s, n, _peak, lost = IQP_HDR.unpack_from(buf, at - buf_at)
            fmt &= 15
            if magic != IQP_MAGIC or n == 0 or s > 15 or (where and fmt != self.fmt):
                if not where:
                    raise RecordingError(f"{self.path.name}: no frame header of OpenOFDM's IQ recorder at its start")
                self.notes.append(f"The file is damaged at byte {at}: only the {pos / self.rate:.3f} s before it are used.")
                break
            if fmt not in IQP_RATES:
                raise RecordingError(f"{self.path.name}: its samples are in format {fmt}; IQ88_30M (12) or IQ66_27M (9) is needed")
            self.fmt, self.rate = fmt, IQP_RATES[fmt]
            size = (n + 1) // 2 * 3 if fmt == 9 else 2 * n
            if at + IQP_HDR.size + size > total:
                self.notes.append("The last frame is cut off and left out.")
                break
            if where:                                   # nothing is known about the time before the first frame
                pos += lost
                self.lost += lost
            where.append(at + IQP_HDR.size)
            first.append(pos)
            count.append(n)
            shift.append(s)
            pos += n
            at += IQP_HDR.size + size
        self.where, self.first, self.count, self.shift = where, np.array(first, dtype=np.int64), count, shift
        self.n = pos

    def _sidecar(self, path: Path) -> None:
        if not path.exists():
            self.notes.append(f"{path.name} is not beside the recording: frequency and gain are not known.")
            return
        try:
            info = json.loads(path.read_text(encoding="utf-8"))
            self.freq_mhz, self.gain_db = int(info["freq_mhz"]), int(info["gain_db_start"])
            self.unix_s = int(info["start_unix_us"]) // 1_000_000
            complete, rate, changes = info["complete"], int(info["rate_hz"]), len(info["gain_changes"]) - 1
        except (ValueError, KeyError, TypeError, OSError):
            self.notes.append(f"{path.name} is damaged: frequency and gain may be missing.")
            return
        if rate != self.rate:
            self.notes.append(f"{path.name} says {rate} samples a second, the frames say {self.rate}: the frames count.")
        if changes > 0:
            self.notes.append(f"The gain changed {changes} times: record with a fixed gain, or the levels below mean little.")
        if not complete:
            self.notes.append("The recorder did not end this recording properly.")

    def _frame(self, k: int) -> tuple[np.ndarray, np.ndarray]:
        n, s = self.count[k], self.shift[k]
        if self.fmt == 9:
            b = np.frombuffer(self._bytes(self.where[k], (n + 1) // 2 * 3), dtype=np.uint8).reshape(-1, 3).astype(np.int32)
            w = b[:, 0] | b[:, 1] << 8 | b[:, 2] << 16
            v = np.stack([w & 63, w >> 6 & 63, w >> 12 & 63, w >> 18 & 63], axis=1).reshape(-1, 2)[:n]
            v = np.where(v >= 32, v - 64, v)
            top = 31
        else:
            v = np.frombuffer(self._bytes(self.where[k], 2 * n), dtype=np.int8).reshape(-1, 2)
            top = 127
        clipped = ((v >= top) | (v <= -top - 1)).any(axis=1)
        x = (v[:, 0].astype(np.float32) + 1j * v[:, 1].astype(np.float32)) * float(1 << s)
        return x + (0.5 + 0.5j) * (1 << s if s else 0), clipped

    def read(self, start: int, count: int) -> tuple[np.ndarray, np.ndarray]:
        count = max(0, min(count, self.n - start))
        x, clipped = np.zeros(count, dtype=np.complex64), np.zeros(count, dtype=bool)
        k = max(0, int(np.searchsorted(self.first, start, side="right")) - 1)
        while k < len(self.first) and self.first[k] < start + count:
            fx, fc = self._frame(k)
            at = int(self.first[k]) - start
            lo, hi = max(0, -at), min(len(fx), count - at)
            if hi > lo:
                x[at + lo : at + hi], clipped[at + lo : at + hi] = fx[lo:hi], fc[lo:hi]
            k += 1
        return x, clipped


def open_recording(path: Path, rate: int):
    if path.is_dir():
        raise RecordingError(f"{path}: this is a folder, a file is needed")
    if not path.exists():
        raise RecordingError(f"{path}: no such file")
    size = path.stat().st_size
    if size == 0:
        raise RecordingError(f"{path.name}: the file is empty, nothing was recorded")
    with open(path, "rb") as f:
        head = f.read(64)
    if head[:4] == IQP_MAGIC or path.suffix.lower() == ".iqp":
        if size < IQP_HDR.size:
            raise RecordingError(f"{path.name}: too short for a recording")
        rec = IqpRecording(path)
    elif head[:4] == FIQ1_MAGIC:
        if len(head) < 64:
            raise RecordingError(f"{path.name}: too short for a recording")
        h = struct.unpack(phy.FIQ1_HDR_FMT, head)
        antennas = {phy.FIQ1_FMT_IQ8: 1, phy.FIQ1_FMT_IQ8X4: 4}.get(h[6])
        if h[1:3] != (1, 64) or not 1_000_000 <= h[3] <= 40_000_000 or antennas is None:
            raise RecordingError(f"{path.name}: its FIQ1 header is damaged")
        rec = RawRecording(path, h[3], 64, antennas)
        rec.freq_mhz, rec.gain_db, rec.unix_s, rec.lost = h[4], h[9], h[13], h[11]
        rec.kind = "FIQ1" + (", first of four antennas" if antennas == 4 else "")
    elif head[:4] == b"RIFF":
        raise RecordingError(f"{path.name}: this is a WAV file; record with hackrf_transfer -r, not -w")
    else:
        rec = RawRecording(path, rate)
    if rec.n < MIN_SECONDS * rec.rate:
        raise RecordingError(f"{path.name}: too short for a recording ({rec.n} samples)")
    return rec


# ---- changing the sample rate ----

class Resampler:
    """Any whole-number ratio, by blocks of an FFT: the low-pass filter and the new rate are both applied to the
    spectrum. Blocks overlap by more than the length of the filter's response, and only their middles are kept."""

    def __init__(self, rate_in: int, rate_out: int, pass_hz: float, stop_hz: float):
        g = math.gcd(rate_in, rate_out)
        self.up, self.down = rate_out // g, rate_in // g
        if self.up > 5000 or self.down > 5000:
            raise RecordingError(f"the sample rate {rate_in} has no simple ratio to {rate_out}; use a round one such as 20000000")
        self.rate_in, self.pass_hz, self.stop_hz = rate_in, pass_hz, min(stop_hz, rate_in / 2, rate_out / 2)
        self.pad = self.down * math.ceil(4 * rate_in / (self.stop_hz - pass_hz) / self.down)
        self.block = self.down * math.ceil(max(65536, 8 * self.pad) / self.down)
        self.gain = self._filter(self.block)

    def _filter(self, n: int) -> np.ndarray:
        f = np.abs(np.fft.fftfreq(n, 1.0 / self.rate_in))
        edge = np.clip((f - self.pass_hz) / (self.stop_hz - self.pass_hz), 0.0, 1.0)
        return 0.5 + 0.5 * np.cos(np.pi * edge)

    def _apply(self, x: np.ndarray, gain: np.ndarray) -> np.ndarray:
        n, n_out = len(x), len(x) // self.down * self.up
        spec = np.fft.fft(x) * gain
        k = min(n, n_out) // 2
        out = np.zeros(n_out, dtype=np.complex128)
        out[:k], out[n_out - k :] = spec[:k], spec[n - k :]
        return np.fft.ifft(out) * (n_out / n)

    def once(self, x: np.ndarray) -> np.ndarray:
        n = -(-(len(x) + 2 * self.pad) // self.down) * self.down
        padded = np.zeros(n, dtype=np.complex128)
        padded[self.pad : self.pad + len(x)] = x
        skip = self.pad // self.down * self.up
        return self._apply(padded, self._filter(n))[skip : skip + math.ceil(len(x) * self.up / self.down)]

    def stream(self, read, start: int, count: int) -> Iterator[np.ndarray]:
        """`read(a, n)` gives samples a..a+n of the input; those from outside of it are zeros"""
        step = self.block - 2 * self.pad
        skip, keep = self.pad // self.down * self.up, step // self.down * self.up
        left = math.ceil(count * self.up / self.down)
        at = 0
        while left > 0:
            seg = np.zeros(self.block, dtype=np.complex128)
            lo = max(0, at - self.pad)
            piece = read(start + lo, min(count, at - self.pad + self.block) - lo)
            seg[lo - (at - self.pad) :][: len(piece)] = piece
            yield self._apply(seg, self.gain)[skip : skip + min(keep, left)]
            left -= keep
            at += step


# ---- level and bursts ----

@dataclass
class Survey:
    """One pass over a recording: power in blocks of a microsecond, and what follows from it"""
    start: int
    count: int
    block: int
    dc: complex
    floor: float
    bursts: list[tuple[int, int]]       # first sample, samples
    power: float                        # of the bursts, noise taken off
    peak: float
    clipped: float                      # share of the samples in bursts
    seconds: float


def survey(rec, start: int, count: int) -> Survey:
    block = max(1, round(rec.rate * 1e-6))
    chunk = CHUNK // block * block
    square, mean, peak, clipped = [], [], [], []
    for at in range(start, start + count, chunk):
        x, c = rec.read(at, min(chunk, start + count - at))
        n = len(x) // block * block
        if n == 0:
            break
        b = x[:n].reshape(-1, block)
        square.append((b.real**2 + b.imag**2).mean(axis=1))
        mean.append(b.mean(axis=1))
        peak.append(np.maximum(np.abs(b.real), np.abs(b.imag)).max(axis=1))
        clipped.append(c[:n].reshape(-1, block).sum(axis=1))
    square, mean = np.concatenate(square).astype(np.float64), np.concatenate(mean).astype(np.complex128)
    peak, clipped = np.concatenate(peak), np.concatenate(clipped)
    if not np.ptp(peak) and not np.ptp(square):
        raise RecordingError(f"{rec.path.name}: all samples are the same, nothing was received")
    present = square > 0                                # lost samples are zeros: they say nothing about the noise
    if present.mean() < 0.5:
        present[:] = True
    dc = complex(mean[present].mean())
    p = square - 2 * (mean * np.conj(dc)).real + abs(dc) ** 2
    p[~present] = 0.0
    smooth = np.convolve(p, np.ones(5) / 5, "same")
    floor = max(float(np.percentile(smooth[present], 2)), 0.0)
    step = rec.full / 2048 if isinstance(rec, IqpRecording) else 1.0
    loud = np.concatenate([[False], p > 4 * floor + 0.5 * step**2, [False]])
    edges = np.flatnonzero(loud[1:] != loud[:-1])
    bursts: list[list[int]] = []
    for a, b in zip(edges[0::2].tolist(), edges[1::2].tolist()):
        if bursts and a - bursts[-1][1] <= 3:           # OFDM has quiet moments, packets have longer pauses
            bursts[-1][1] = b
        else:
            bursts.append([a, b])
    bursts = [b for b in bursts if b[1] - b[0] >= 20]
    inside = np.zeros(len(p), dtype=bool)
    for a, b in bursts:
        inside[a:b] = True
    if not bursts:
        inside[:] = True
    return Survey(start, count, block, dc, floor, [(start + a * block, (b - a) * block) for a, b in bursts],
                  max(float(p[inside].mean()) - floor, 1e-9), float(peak.max()),
                  float(clipped[inside].sum()) / (inside.sum() * block), count / rec.rate)


# ---- what a burst is ----

MCS_NAMES = ["BPSK 1/2", "QPSK 1/2", "QPSK 3/4", "16-QAM 1/2", "16-QAM 3/4", "64-QAM 2/3", "64-QAM 3/4", "64-QAM 5/6"]
HT_BITS_PER_SYMBOL = (26, 52, 78, 104, 156, 208, 234, 260)
LEGACY_MBPS = {0xB: 6, 0xF: 9, 0xA: 12, 0xE: 18, 0x9: 24, 0xD: 36, 0x8: 48, 0xC: 54}
CLOCKS_MHZ = (20, 10, 5)
SYNC_MIN = 0.5
LTF64 = phy.ifft64(phy.LLTF_FREQ.astype(np.complex128))


@dataclass(frozen=True)
class Header:
    """What the sender announced. `width` is what the timing of the symbols shows: HT-SIG has no word for 10 MHz."""
    kind: str                           # "HT", "VHT", "legacy", "" (synchronised, but no valid header)
    width: int
    mcs: int = -1                       # legacy: the L-SIG rate code
    ldpc: bool = False
    stbc: int = 0
    short_gi: bool = False

    def text(self) -> str:
        if self.kind == "legacy":
            return f"{self.width} MHz, legacy 802.11a, {LEGACY_MBPS[self.mcs] * self.width / 20:g} Mb/s"
        if self.kind == "VHT":
            return f"{self.width} MHz, VHT (802.11ac)"
        if not self.kind:
            return f"{self.width} MHz, header not readable"
        name = MCS_NAMES[self.mcs % 8] if self.mcs < 32 else "unknown"
        streams = {0: "", 1: ", two streams", 2: ", three streams", 3: ", four streams"}.get(self.mcs // 8, "")
        return (f"{self.width} MHz, HT, MCS {self.mcs} ({name}{streams}), {'LDPC' if self.ldpc else 'BCC'}, "
                f"{'STBC' if self.stbc else 'no STBC'}, {'short' if self.short_gi else 'long'} guard interval")


@dataclass
class Burst:
    header: Header
    length: int                         # bytes, 0 = unknown
    offset_hz: float
    snr_db: float
    edge_db: float                      # how much weaker the outer carriers are than the middle ones
    seconds: float


def _correlate(y: np.ndarray, clock: float) -> tuple[float, int, float]:
    """Best match of the two long training symbols: how good (0..1), where the first one starts, coarse offset in Hz"""
    lag, win = 16, 96
    if len(y) < 400:
        return 0.0, 0, 0.0
    prod = np.concatenate([[0], np.cumsum(y[lag:] * np.conj(y[:-lag]))])
    energy = np.concatenate([[0], np.cumsum(np.abs(y) ** 2)])
    p = prod[win:] - prod[:-win]
    r = (energy[win:] - energy[:-win])[: len(p)] + 1e-12
    at = int(np.argmax(np.where(r > 0.3 * r.max(), np.abs(p) / r, 0.0)))
    coarse = float(np.angle(p[at])) / (2 * np.pi * lag) * clock
    norm = np.sqrt((energy[64:] - energy[:-64]) * float(np.sum(np.abs(LTF64) ** 2))) + 1e-12
    best = (0.0, 0, 0.0)
    for alias in (0, 1, -1, 2, -2):                     # the short training symbols repeat every 16 samples
        f = coarse + alias * clock / lag
        z = y * np.exp(-2j * np.pi * f / clock * np.arange(len(y)))
        c = np.abs(np.correlate(z, LTF64, "valid")) / norm
        both = np.minimum(c[:-64], c[64:])
        t = int(np.argmax(both))
        if both[t] > best[0]:
            best = (float(both[t]), t, f)
    return best


def _read_header(y: np.ndarray, t: int, width: int) -> tuple[Header, int, float, float]:
    """From samples at the channel's own clock, frequency corrected, first long training symbol at t"""
    origin = t - 3 - phy.LSTF_LEN - 32                  # three samples early: echoes stay inside the guard interval
    sig = np.zeros(phy.LSTF_LEN + phy.LLTF_LEN + 4 * phy.OFDM_SYM_SAMPLES, dtype=np.complex128)
    piece = y[max(0, origin) : origin + len(sig)]
    sig[max(0, -origin) :][: len(piece)] = piece
    base = phy.LSTF_LEN + 32
    f1, f2 = np.fft.fft(sig[base : base + 64]), np.fft.fft(sig[base + 64 : base + 128])
    used = phy.LLTF_FREQ != 0
    noise = float(np.mean(np.abs(f1 - f2)[used] ** 2)) / 2
    snr = max(float(np.mean(np.abs(f1 + f2)[used] ** 2)) / 4 - noise / 2, 1e-12) / max(noise, 1e-12)
    h = phy._channel_from_lltf(sig)
    k = np.abs(np.fft.fftfreq(64, 1 / 64))
    edge = 10 * math.log10(float(np.mean(np.abs(h[used & (k <= 16)]) ** 2)) / max(float(np.mean(np.abs(h[used & (k >= 25)]) ** 2)), 1e-12) + 1e-12)
    symbols = []
    for n in range(3):
        off = phy.LSTF_LEN + phy.LLTF_LEN + n * phy.OFDM_SYM_SAMPLES
        Y = phy._equalize_symbol(sig[off : off + phy.OFDM_SYM_SAMPLES], h)
        pol = phy.PILOT_POL[n]
        turn = np.sum(Y[phy.PILOT_IDX] * np.array([pol, pol, pol, -pol]))
        symbols.append(Y * np.exp(-1j * np.angle(turn)))
    header, length = _classify(symbols, width)
    return header, length, 10 * math.log10(snr), edge


def _classify(symbols: list[np.ndarray], width: int) -> tuple[Header, int]:
    def turned(Y: np.ndarray) -> bool:
        d = Y[phy.DATA_IDX_48]
        return float(np.sum(d.imag**2)) > 1.5 * float(np.sum(d.real**2))

    if turned(symbols[1]):                              # HT-SIG has its bits on the imaginary axis
        try:
            b = phy._decode_htsig_bits(symbols[1], symbols[2])
        except AssertionError:                          # a checksum or a pilot is wrong
            return Header("", width), 0
        mcs = sum(b[i] << i for i in range(7))
        length = sum(b[8 + i] << i for i in range(16))
        return Header("HT", 40 if b[7] else width, mcs, bool(b[30]), b[28] | b[29] << 1, bool(b[31])), length
    try:
        rate, length = phy._decode_lsig_fields(symbols[0])
    except AssertionError:
        return Header("", width), 0
    if rate not in LEGACY_MBPS:
        return Header("", width), 0
    if turned(symbols[2]):
        return Header("VHT", width), 0
    return Header("legacy", width, rate), length


def look_at_burst(rec, sv: Survey, start: int, count: int) -> Burst | None:
    """None when no Wi-Fi preamble is found in it"""
    lead = round(12e-6 * rec.rate)
    a = max(sv.start, start - lead)
    best = (0.0, 0, 0.0)
    best_width, best_y = 0, np.zeros(0)
    x, _ = rec.read(a, min(start - a + round(660e-6 / CLOCKS_MHZ[-1] * rec.rate), sv.start + sv.count - a))
    x = x - sv.dc
    for width in CLOCKS_MHZ:
        clock = width * 1_000_000
        if rec.rate < 0.9 * clock:
            continue
        need = start - a + round(660 / clock * rec.rate)
        y = Resampler(rec.rate, clock, 0.46 * clock, 0.5 * clock).once(x[:need])
        got = _correlate(y, clock)
        if got[0] > best[0]:
            best, best_width, best_y = got, width, y
    if best[0] < SYNC_MIN:
        return None
    _, t, f = best
    clock = best_width * 1e6
    n = np.arange(len(best_y))
    z = best_y * np.exp(-2j * np.pi * f / clock * n)
    fine = float(np.angle(np.sum(z[t + 64 : t + 128] * np.conj(z[t : t + 64])))) / (2 * np.pi * 64) * clock
    z = z * np.exp(-2j * np.pi * fine / clock * n)
    header, length, snr, edge = _read_header(z, t, best_width)
    return Burst(header, length, f + fine, snr, edge, count / rec.rate)


def occupied(rec, sv: Survey) -> tuple[float, float]:
    """Width and middle, in Hz, of the spectrum of the bursts"""
    n = 1024
    total, blocks = np.zeros(n), 0
    window = np.hanning(n)
    for start, count in sv.bursts[:: max(1, len(sv.bursts) // 50)]:
        x, _ = rec.read(start, min(count, 32 * n))
        if len(x) >= n:
            b = (x[: len(x) // n * n].reshape(-1, n) - sv.dc) * window
            total += (np.abs(np.fft.fft(b, axis=1)) ** 2).sum(axis=0)
            blocks += len(b)
    if not blocks:
        return 0.0, 0.0
    psd = np.convolve(np.fft.fftshift(total) / blocks / np.sum(window**2), np.ones(9) / 9, "same") - sv.floor
    top = np.sort(psd)[-n // 20 :].mean()
    on = np.flatnonzero(psd > top / 8)
    f = (np.array([on[0], on[-1]]) - n / 2) * rec.rate / n
    return float(f[1] - f[0]), float(f.mean())


# ---- the report ----

@dataclass
class Group:
    header: Header
    bursts: list[Burst] = field(default_factory=list)

    @property
    def seconds(self) -> float:
        return sum(b.seconds for b in self.bursts)

    @property
    def longest(self) -> int:
        return max(b.length for b in self.bursts)

    def middle(self, name: str) -> float:
        return float(np.median([getattr(b, name) for b in self.bursts]))


def group_bursts(rec, sv: Survey, limit: int) -> tuple[list[Group], int]:
    """Bursts by what they announce, the ones with the most time on air first, and how many have no preamble"""
    groups: dict[Header, Group] = {}
    unknown = 0
    picked = sv.bursts
    if len(picked) > limit:
        picked = [picked[int(i)] for i in np.linspace(0, len(picked) - 1, limit)]
    for start, count in picked:
        b = look_at_burst(rec, sv, start, count)
        if b is None:
            unknown += 1
        else:
            groups.setdefault(b.header, Group(b.header)).bursts.append(b)
    # wfb-ng always sends HT, so a router's frames never take the first place while there is something with HT
    return sorted(groups.values(), key=lambda g: (g.header.kind == "HT", g.seconds), reverse=True), unknown


def wrong_settings(g: Group) -> list[str]:
    """What DECODER does not take, and the command on the air unit that changes it"""
    h, out = g.header, []
    if h.kind == "legacy":
        return ["these frames have no HT header. wfb-ng always sends one, so this is another sender (a router)"]
    if h.kind == "VHT":
        return ["these are 802.11ac frames. wfb-ng on OpenIPC sends HT, so this is another sender (a router)"]
    if h.width not in DECODER["width"]:
        if h.width > max(DECODER["width"]):
            out.append(f"the channel is {h.width} MHz wide:            wifibroadcast cli -s .wireless.width 20")
        else:
            out.append(f"the channel is narrower than {min(DECODER['width'])} MHz:   iw wlan0 set channel 161 HT20   (or 10MHz)")
    if h.ldpc not in DECODER["ldpc"]:
        out.append("LDPC is on:                            wifibroadcast cli -s .broadcast.ldpc 0")
    if h.stbc not in DECODER["stbc"]:
        out.append("STBC is on:                            wifibroadcast cli -s .broadcast.stbc 0")
    if h.short_gi not in DECODER["short_gi"]:
        out.append("the guard interval is short:           start wfb_tx without \"-G short\"")
    mcs = h.mcs
    if mcs not in DECODER["mcs"]:
        out.append(f"the goggles do not take MCS {mcs}:         wifibroadcast cli -s .broadcast.mcs_index 2")
        mcs = 2                                         # what the packets have to fit in after that change
    if not fits(g.longest, mcs):
        if fits(g.longest, 2):
            out.append(f"the packets are too long for MCS {mcs}:    wifibroadcast cli -s .broadcast.mcs_index 2")
        else:
            out.append("the packets are too long:              wifibroadcast cli -s .wireless.mlink 1500")
    return out


def decoder_limit(name: str) -> int:
    """A buffer size of the decoder, from its own source"""
    text = (Path(__file__).resolve().parent.parent / "service" / "onboard" / "ofdm_types.h").read_text(encoding="utf-8")
    return int(re.search(rf"^#define\s+{name}\s+(\d+)", text, re.M).group(1))


def fits(length: int, mcs: int) -> bool:
    """The decoder's buffers for one packet; at 20 MHz it has as many samples as at 10 MHz"""
    symbols = 5 + math.ceil((16 + 8 * length + 6) / HT_BITS_PER_SYMBOL[mcs])
    n = phy.LSTF_LEN + phy.LLTF_LEN + symbols * phy.OFDM_SYM_SAMPLES
    return (length <= decoder_limit("OFDM_MAX_PSDU_BYTES") and n <= decoder_limit("OFDM_MAX_BURST_10M")
            and phy.resampled_burst_samples_1536(n) <= decoder_limit("OFDM_MAX_BURST_RAW"))


def decibel(power: float) -> float:
    return 10 * math.log10(max(power, 1e-12))


def measured_offset(groups: list[Group]) -> float | None:
    known = [g for g in groups if g.header.kind]
    return known[0].middle("offset_hz") if known else None


def print_measurements(rec, sv: Survey, groups: list[Group]) -> None:
    full = rec.full**2
    print(f"Recording: {rec.path.name} ({rec.kind}), {rec.rate / 1e6:.2f} MS/s, {sv.seconds:.3f} s"
          + (f", tuned to {rec.freq_mhz} MHz" if rec.freq_mhz else ""))
    for note in rec.notes:
        print("Note: " + note)
    if rec.lost:
        print(f"Note: {rec.lost} samples lost while recording ({100 * rec.lost / rec.n:.2f} %).")
    level = decibel(sv.power / full)
    # one step of the recording is the least it can show; below a few of them the packets drown in rounding
    steps = math.sqrt(sv.power) / (rec.full / 127)
    verdict = "good"
    if sv.clipped > 1e-3:
        verdict = "TOO STRONG: go farther away, or lower the gain (-l, then -g)"
    elif sv.bursts and steps < 4 and not isinstance(rec, IqpRecording):
        verdict = "WEAK: raise the gain (-l, then -g), or go closer"
    if sv.bursts:
        print(f"Level: bursts at {level:.1f} dBFS, noise at {decibel(sv.floor / full):.1f} dBFS, {100 * sv.clipped:.2f} % clipped: {verdict}")
        us = sorted(1e6 * c / rec.rate for _, c in sv.bursts)
        print(f"Bursts: {len(us)} bursts, shortest {us[0]:.0f} us, middle {us[len(us) // 2]:.0f} us, longest {us[-1]:.0f} us, "
              f"{100 * sum(us) / 1e6 / sv.seconds:.0f} % of the time")
    else:
        print(f"Level: {level:.1f} dBFS all the time, {100 * sv.clipped:.2f} % clipped")
    offset = measured_offset(groups)
    if offset is not None:
        print(f"Centre: the signal is {round(offset / 1e3):+d} kHz from the centre of the recording")


# Beyond this the outer carriers of a 20 MHz channel reach the edges of a 20 MS/s recording and of the decoder's filter.
OFFSET_WARN_HZ = 250e3


def print_offset_advice(groups: list[Group]) -> None:
    offset = measured_offset(groups)
    if offset is not None and abs(offset) > OFFSET_WARN_HZ:
        print(f"  The signal is far from the centre: convert it with --offset-khz {offset / 1e3:.0f}")


def analyse(rec, sv: Survey, limit: int) -> int:
    groups, unknown = group_bursts(rec, sv, limit)
    print_measurements(rec, sv, groups)
    if not sv.bursts:
        print("\nNo bursts found: nothing was sent, the channel or frequency is another one, or the signal is too weak.")
        print("RESULT: nothing to receive in this recording.")
        return 1
    width, _ = occupied(rec, sv)
    print(f"Spectrum: about {width / 1e6:.1f} MHz wide")
    print("\nWhat is in the air, by time (one line for each kind of packet):")
    for g in groups:
        sizes = {b.length for b in g.bursts if b.length}
        length = "" if not sizes else f", {min(sizes)} bytes" if len(sizes) == 1 else f", {min(sizes)} to {max(sizes)} bytes"
        print(f"  {len(g.bursts):4d} x {g.header.text()}{length}; {g.middle('snr_db'):.0f} dB above the noise")
    if unknown:
        print(f"  {unknown:4d} x no Wi-Fi header found")
    print()
    if not any(g.header.kind for g in groups):
        print("RESULT: there are bursts, but no Wi-Fi header can be read in them. Another kind of sender, a signal that")
        print("is too weak or too strong (see Level), or a frequency that is far off.")
        return 1
    main_group = groups[0]
    if main_group.header.kind == "HT" and main_group.header.width == 20 and main_group.middle("edge_db") > 4:
        print("  The outer carriers are weak: record 20 MHz channels with the wide filter of the HackRF, -b 20000000")
    print_offset_advice(groups)
    wrong = wrong_settings(main_group)
    if wrong:
        print("RESULT: the goggles cannot receive the first line above, because")
        for w in wrong:
            print("  - " + w)
        if main_group.header.kind == "HT":
            print("Change it on the air unit, restart it, and record again.")
        return 1
    print(f"RESULT: The goggles can receive this kind of packet, with the channel width {main_group.header.width} in the mod.")
    print("Whether the data in them are good, only the decoder shows: convert the recording and decode it.")
    return 0


# ---- conversion ----

# Mean power of the bursts, I and Q together, in the output. The peaks of OFDM, about four times as high, then stay
# inside 8 bits, and the noise stays in the range the decoder's squelch follows.
TARGET_POWER = 38.0**2


def convert(rec, sv: Survey, out: Path, width: int, offset_hz: float, freq_mhz: int) -> None:
    groups, _ = group_bursts(rec, sv, 12)
    print_measurements(rec, sv, groups)
    if not width:
        known = [g.header.width for g in groups if g.header.kind and g.header.width in RATE_OF_WIDTH]
        if not known:
            raise RecordingError(f"{rec.path.name}: the channel width cannot be seen in it; give --width 10 or --width 20 "
                                 "(\"analyse\" says what is in it)")
        width = known[0]
    rate = RATE_OF_WIDTH[width]
    if rec.rate < width * 960_000:
        raise RecordingError(f"the rate {rec.rate / 1e6:g} MS/s is too low for a {width} MHz channel")
    if not offset_hz:
        print_offset_advice(groups)
    turn = -2.0 * math.pi * offset_hz / rec.rate
    gain = math.sqrt(TARGET_POWER / sv.power)

    def read(at: int, count: int) -> np.ndarray:
        x = (rec.read(at, count)[0] - sv.dc) * gain
        return x * np.exp(1j * turn * np.arange(at, at + len(x), dtype=np.float64)) if offset_hz else x

    if rate == rec.rate:
        chunks = (read(at, min(CHUNK, sv.start + sv.count - at)) for at in range(sv.start, sv.start + sv.count, CHUNK))
    else:
        # wide enough for the channel and the usual error of its frequency
        resampler = Resampler(rec.rate, rate, 0.48 * width * 1e6, 0.6 * width * 1e6)
        chunks = resampler.stream(read, sv.start, sv.count)
    total = saturated = 0
    part = out.with_name(out.name + ".part")
    try:
        with open(part, "wb") as f:
            f.write(bytes(64))
            for x in chunks:
                iq = np.rint(np.stack([x.real, x.imag], axis=1))
                saturated += int(np.count_nonzero((np.abs(iq) > 127).any(axis=1)))
                f.write(np.clip(iq, -127, 127).astype(np.int8).tobytes())
                total += len(iq)
            f.seek(0)
            lost = round(rec.lost * rate / rec.rate)
            f.write(struct.pack(phy.FIQ1_HDR_FMT, phy.FIQ1_MAGIC, 1, 64, rate, freq_mhz or rec.freq_mhz, 4 if width == 10 else 5,
                                phy.FIQ1_FMT_IQ8, 1, phy.FIQ1_FLAG_HT10 if width == 10 else 0, rec.gain_db, total, lost, 0,
                                rec.unix_s, bytes(8)))
        os.replace(part, out)
    finally:
        if part.exists():
            part.unlink()
    print(f"\nWrote {out.name}: {width} MHz channel, {rate / 1e6:.2f} MS/s, {total / rate:.3f} s, {out.stat().st_size / 1e6:.0f} MB, "
          f"{100 * saturated / max(1, total):.3f} % of the samples cut to 8 bits")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="iq_recording", description="Radio recordings of an OpenIPC air unit. See docs/recordings.md.")
    sub = ap.add_subparsers(dest="command", required=True)
    for name, text in (("analyse", "say what the air unit sends"), ("convert", "write the samples the decoder reads")):
        p = sub.add_parser(name, help=text, description=text)
        p.add_argument("recording", type=Path)
        if name == "convert":
            p.add_argument("out", type=Path, help="the .fiq1 file to write")
            p.add_argument("--width", type=int, choices=sorted(RATE_OF_WIDTH), default=0, help="channel width in MHz (default: seen in the recording)")
            p.add_argument("--offset-khz", type=float, default=0.0, help="where the signal is, as reported under Centre; it is moved to 0")
            p.add_argument("--freq-mhz", type=int, default=0, help="only written into the header")
        else:
            p.add_argument("--bursts", type=int, default=60, help="how many bursts to look at (default 60)")
        p.add_argument("--rate", type=int, default=20_000_000, help="samples a second of a HackRF file (default 20000000)")
        p.add_argument("--start", type=float, default=0.0, help="seconds to skip")
        p.add_argument("--seconds", type=float, default=0.0, help="how much to use (default: all)")
    a = ap.parse_args(argv)
    try:
        if not 2_000_000 <= a.rate <= 40_000_000 or a.rate % 1000:
            raise RecordingError(f"the sample rate {a.rate} cannot be used; use a round one such as 20000000")
        rec = open_recording(a.recording, a.rate)
        start = round(a.start * rec.rate)
        count = min(rec.n - start, round(a.seconds * rec.rate) if a.seconds else rec.n)
        if start < 0 or count < MIN_SECONDS * rec.rate:
            raise RecordingError(f"--start and --seconds leave nothing: the recording has {rec.n / rec.rate:.3f} s")
        if a.command == "analyse":
            return analyse(rec, survey(rec, start, count), max(1, a.bursts))
        if not a.out.parent.is_dir():
            raise RecordingError(f"{a.out.parent}: no such folder")
        if a.out.exists() and a.out.samefile(a.recording):
            raise RecordingError("the output is the same file as the recording")
        convert(rec, survey(rec, start, count), a.out, a.width, a.offset_khz * 1e3, a.freq_mhz)
        return 0
    except RecordingError as e:
        sys.stdout.flush()
        print(f"iq_recording: {e}", file=sys.stderr)
    except OSError as e:
        print(f"iq_recording: {e.filename or a.recording}: {e.strerror}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
