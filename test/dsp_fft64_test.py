#!/usr/bin/env python3
"""
dsp/fft64.py in the simulator against ofdm_fft64_q15() of service/onboard (the portable
C of the host build) on the same samples.

SPDX-License-Identifier: AGPL-3.0-or-later
"""
import ctypes
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "dsp"))
import fft64  # noqa: E402

# In the C transform's units (X / 64 of the block scaled as the receiver scales it).
MOST_LSB = 6.0       # largest difference of any I or Q
MOST_DB = -45.0      # difference against the block's own energy, worst block
MOST_PACKETS = 1400


def c_shift(x: np.ndarray) -> int:
    """fft_symbol_scaled_buf(): up to 5 left while the peak stays below 16384"""
    peak = max(1, int(np.abs(x.astype(int)).max()))
    sh = 0
    while sh < 5 and (peak << (sh + 1)) < 16384:
        sh += 1
    return sh


def blocks(rng: np.random.Generator):
    n = np.arange(64)
    for i in range(48):
        kind = i % 4
        if kind == 0:  # noise, quiet to usual
            x = rng.normal(0, rng.uniform(100, 3000), (64, 2))
        elif kind == 1:  # noise at full scale
            x = rng.integers(-16383, 16384, (64, 2))
        elif kind == 2:  # one tone
            z = 16000 * np.exp(1j * (2 * np.pi * rng.integers(64) * n / 64 + rng.uniform(0, 6.3)))
            x = np.c_[z.real, z.imag]
        else:  # a data symbol: QPSK on the 56 carriers of HT20
            f = np.zeros(64, complex)
            used = np.r_[1:29, 36:64]
            f[used] = rng.choice([-1, 1], 56) + 1j * rng.choice([-1, 1], 56)
            z = np.fft.ifft(f)
            z *= rng.uniform(500, 9000) / max(np.abs(z.real).max(), np.abs(z.imag).max())
            x = np.c_[z.real, z.imag]
        yield np.clip(np.round(x), -16383, 16383).astype(np.int16)
    # the largest bin that any block can make: every sample in line with one tone, at the limit
    for k in (0, 16, 32, 5):
        turn = np.exp(1j * (2 * np.pi * k * n / 64))
        corner = np.exp(1j * (np.pi / 4 + np.pi / 2 * np.floor(np.angle(turn) / (np.pi / 2) + 0.5)))
        z = 16383 * np.sqrt(2) * corner
        yield np.clip(np.round(np.c_[z.real, z.imag]), -16383, 16383).astype(np.int16)


def main() -> int:
    c = ctypes.CDLL(sys.argv[1])
    ptr = ctypes.POINTER(ctypes.c_int16)
    dsp = fft64.Fft64()
    worst_lsb, worst_db, most, n = 0.0, -999.0, 0, 0
    for x in blocks(np.random.default_rng(7)):
        xs = (x.astype(int) << c_shift(x)).astype(np.int16)
        re, im = np.ascontiguousarray(xs[:, 0]).copy(), np.ascontiguousarray(xs[:, 1]).copy()
        c.ofdm_fft64_q15(re.ctypes.data_as(ptr), im.ctypes.data_as(ptr))
        want = re.astype(float) + 1j * im
        down = 0
        while np.abs(xs.astype(int) >> down).max() > fft64.PEAK:
            down += 1
        out, packets = dsp.run(xs >> down)
        got = (out[:, 0].astype(float) + 1j * out[:, 1]) * (fft64.DIV << down) / 64
        err = got - want
        lsb = max(np.abs(err.real).max(), np.abs(err.imag).max())
        ref = np.fft.fft(xs[:, 0].astype(float) + 1j * xs[:, 1]) / 64
        db = 10 * np.log10(max(np.mean(np.abs(err) ** 2), 1e-12) / np.mean(np.abs(ref) ** 2))
        worst_lsb, worst_db, most, n = max(worst_lsb, lsb), max(worst_db, db), max(most, packets), n + 1
    print(f"dsp fft64: {n} blocks, largest difference {worst_lsb:.1f} LSB, worst {worst_db:.1f} dB, {most} packets")
    assert worst_lsb <= MOST_LSB, "differs from the C transform"
    assert worst_db <= MOST_DB, "differs from the C transform"
    assert most <= MOST_PACKETS, "the kernel got slower"
    return 0


if __name__ == "__main__":
    sys.exit(main())
