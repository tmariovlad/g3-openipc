#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""HT frames that the synthetic capture generator does not make, written as one-antenna FIQ1 files.

two_chains: a transmitter with two chains. The second one sends the same frame with a cyclic delay in every symbol,
            200 ns in the legacy part and 400 ns in the HT part, so the L-LTF and the HT-LTF see different channels.
long_mcs1:  1468-byte PSDUs, a full wfb-ng video packet, at MCS 1.
Delays are those of a 20 MHz channel; both widths look the same to the decoder, sample for sample.
"""
import argparse
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import make_ofdm_vectors as mv  # noqa: E402

# (samples, cyclic prefix) of the parts in front of the data symbols: L-STF, L-LTF, L-SIG, HT-SIG x2, HT-STF, HT-LTF
LEGACY = [(160, 32), (160, 32), (80, 16), (80, 16), (80, 16)]
HT = [(80, 16), (80, 16)]


def cyclic_delay(sig: np.ndarray, legacy: int, ht: int) -> np.ndarray:
    parts = [(n, cp, legacy) for n, cp in LEGACY] + [(n, cp, ht) for n, cp in HT]
    parts += [(80, 16, ht)] * ((len(sig) - sum(n for n, _, _ in parts)) // 80)
    out, at = [], 0
    for n, cp, shift in parts:
        body = np.roll(sig[at + cp : at + cp + 64], shift)
        out.append(body[(np.arange(n) - cp) % 64])
        at += n
    return np.concatenate(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("kind", choices=("two_chains", "long_mcs1"))
    ap.add_argument("out", type=Path)
    ap.add_argument("--mcs", type=int, default=2)
    ap.add_argument("--packets", type=int, default=6)
    ap.add_argument("--snr", type=float, default=28.0)
    a = ap.parse_args()
    rng = np.random.default_rng(20)
    stream = [np.zeros(3000, complex)]
    for seq in range(a.packets):
        if a.kind == "two_chains":
            psdu = mv.build_psdu(rng.bytes(400), 0x5742, seq)
            sig = mv.modulate_ht10_psdu(psdu, a.mcs)
            sig = sig + 0.7j * cyclic_delay(sig, 4, 8)
        else:
            psdu = mv.build_psdu(rng.bytes(1468 - 28), 0x5742, seq)
            sig = mv.modulate_ht10_psdu(psdu, 1)
        if len(psdu) != (428 if a.kind == "two_chains" else 1468):
            raise SystemExit(f"unexpected PSDU of {len(psdu)} bytes")
        stream += [mv.resample_10_to_1536(sig), np.zeros(2000, complex)]
    x = np.concatenate(stream)
    x *= 30.0 / np.sqrt(np.mean(np.abs(x[np.abs(x) > 0]) ** 2))
    noise = 30.0 * 10 ** (-a.snr / 20) / np.sqrt(2)
    x = x + noise * (rng.normal(size=len(x)) + 1j * rng.normal(size=len(x)))
    iq = np.clip(np.rint(np.stack((x.real, x.imag), -1)), -127, 127).astype(np.int8)
    mv.write_fiq1(a.out, iq.tobytes(), len(iq), 5745, mv.FIQ1_FMT_IQ8, 0)
    return 0


if __name__ == "__main__":
    sys.exit(main())
