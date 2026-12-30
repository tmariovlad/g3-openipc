#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""HT mixed-format frames of every mode an OpenIPC air unit can send, written as FIQ1 captures for the onboard decoder.

Written from the numerology of IEEE 802.11-2016 clauses 17 and 19; shares no table with the decoder or with
tools/make_ofdm_vectors.py. One spatial stream: MCS 0-7, BCC or LDPC (from oipc_ldpc_ref.py), long or short guard interval, one chain, two chains that send
the same stream with a cyclic delay, or STBC over two chains. The names and delays are those of a 20 MHz channel; at 10 MHz
the same samples run at half the rate, and the decoder sees no difference.
"""
from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

LEFT = [1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1]
RIGHT = [1, -1, -1, 1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1]
STF = {-24: 1, -20: -1, -16: 1, -12: -1, -8: -1, -4: 1, 4: -1, 8: -1, 12: 1, 16: 1, 20: 1, 24: 1}
PILOTS = np.array([-21, -7, 7, 21])
DATA48 = np.array([k for k in range(-26, 27) if k and k not in PILOTS])
DATA52 = np.array([k for k in range(-28, 29) if k and k not in PILOTS])
BITS = (1, 2, 2, 4, 4, 6, 6, 6)  # per subcarrier, MCS 0-7
RATE = ((1, 2), (1, 2), (3, 4), (1, 2), (3, 4), (2, 3), (3, 4), (5, 6))
# Which bits of the rate 1/2 coder's output are sent, first generator first (figures 17-9 and 19-11)
KEEP = {(1, 2): "11", (2, 3): "1110", (3, 4): "111001", (5, 6): "1110011001"}
CHAIN2_LEGACY, CHAIN2_HT = 4, 8  # samples the second chain is ahead: 200 and 400 ns (tables 19-9 and 19-10)
# Signs of the four pilots for one and for two space-time streams (table 19-19)
PSI = {1: [[1, 1, 1, -1]], 2: [[1, 1, -1, -1], [1, -1, -1, 1]]}


def grid(vals, tones) -> np.ndarray:
    f = np.zeros(64, complex)
    f[np.asarray(tones) % 64] = vals
    return f


LLTF = grid(LEFT + [0] + RIGHT, range(-26, 27))
HTLTF = grid([1, 1] + LEFT + [0] + RIGHT + [-1, -1], range(-28, 29))
LSTF = grid([np.sqrt(13 / 6) * v * (1 + 1j) for v in STF.values()], list(STF))


def scrambler(n: int, seed: int) -> np.ndarray:
    s = [(seed >> i) & 1 for i in range(7)]
    out = np.empty(n, np.uint8)
    for i in range(n):
        out[i] = s[6] ^ s[3]
        s = [int(out[i])] + s[:6]
    return out


POLARITY = 1 - 2 * scrambler(127, 127).astype(int)


def convolve(bits: np.ndarray, rate=(1, 2)) -> np.ndarray:
    p = np.concatenate((np.zeros(6, np.uint8), bits)).astype(int)
    n = len(bits)
    out = np.empty(2 * n, np.uint8)
    for branch, g in enumerate((0o133, 0o171)):
        out[branch::2] = sum(p[6 - i : 6 - i + n] for i in range(7) if (g >> (6 - i)) & 1) & 1
    keep = np.array([c == "1" for c in KEEP[rate]])
    return out[np.resize(keep, len(out))]


def interleave(bits: np.ndarray, per_tone: int, ht: bool) -> np.ndarray:
    n = len(bits)
    cols, rows = (13, 4 * per_tone) if ht else (16, 3 * per_tone)
    s = max(per_tone // 2, 1)
    k = np.arange(n)
    i = rows * (k % cols) + k // cols
    j = s * (i // s) + (i + n - cols * i // n) % s
    out = np.empty_like(bits)
    out[j] = bits
    return out


def constellation(bits: np.ndarray, per_tone: int) -> np.ndarray:
    b = bits.astype(int).reshape(-1, per_tone)
    if per_tone == 1:
        return 2.0 * b[:, 0] - 1 + 0j

    def axis(c):  # Gray code of figure 17-10
        v = 2 * c[:, -1] - 1
        for i in range(c.shape[1] - 2, -1, -1):
            v = (2 * c[:, i] - 1) * (2 ** (c.shape[1] - 1 - i) - v)
        return v

    half = per_tone // 2
    return (axis(b[:, :half]) + 1j * axis(b[:, half:])) / np.sqrt({2: 2, 4: 10, 6: 42}[per_tone])


def crc8(bits) -> list[int]:
    c = 0xFF
    for x in bits:
        c = ((c << 1) & 0xFF) ^ (0x07 if ((c >> 7) ^ int(x)) & 1 else 0)
    return [((c ^ 0xFF) >> (7 - i)) & 1 for i in range(8)]


def bcc_symbols(length: int, mcs: int, stbc: bool) -> int:
    num, den = RATE[mcs]
    per_symbol = 52 * BITS[mcs] * num // den
    step = 2 if stbc else 1
    return step * -(-(16 + 8 * length + 6) // (per_symbol * step))


def frame(psdu: bytes, mcs: int, *, chains: int = 1, stbc: bool = False, sgi: bool = False, ldpc=None, seed: int = 0x5D,
          ht_sig=None, l_len=None) -> np.ndarray:
    """Samples of each chain, [chains, n], unit power in all. ldpc: function (bits, mcs, stbc) -> coded bits, or None for BCC.
    ht_sig: {bit: value} to change in HT-SIG, for modes that are only announced. l_len: another LENGTH for L-SIG."""
    if stbc:
        chains = 2
    per_tone = BITS[mcs]
    n_cbps = 52 * per_tone
    length = len(psdu)
    data = np.unpackbits(np.frombuffer(psdu, np.uint8), bitorder="little")
    if ldpc:
        bits = np.concatenate((np.zeros(16, np.uint8), data))
        coded = ldpc(bits ^ scrambler(len(bits), seed), mcs, stbc)
        n_sym = len(coded) // n_cbps
    else:
        n_sym = bcc_symbols(length, mcs, stbc)
        bits = np.zeros(n_sym * n_cbps * RATE[mcs][0] // RATE[mcs][1], np.uint8)
        bits[16 : 16 + len(data)] = data
        bits ^= scrambler(len(bits), seed)
        bits[16 + len(data) : 22 + len(data)] = 0
        coded = convolve(bits, RATE[mcs])
    assert len(coded) == n_sym * n_cbps

    cp = 8 if sgi else 16
    legacy_shift, ht_shift = (0, CHAIN2_LEGACY), (0, CHAIN2_HT)
    out = [[] for _ in range(chains)]

    def send(f_of_chain, tones, prefix, shift, repeat=None):
        for c in range(chains):
            t = np.roll(np.fft.ifft(f_of_chain(c)) * 64 / np.sqrt(tones * chains), -shift[c])
            out[c].append(t[(np.arange(repeat) - prefix) % 64] if repeat else np.concatenate((t[64 - prefix :], t)))

    send(lambda c: LSTF, 52, 0, legacy_shift, 160)
    send(lambda c: LLTF, 52, 32, legacy_shift, 160)
    ltfs = 2 if stbc else 1
    air = 36 + 4 * (ltfs - 1) + (4 * -(-n_sym * 9 // 10) if sgi else 4 * n_sym)  # us in a 20 MHz channel
    l_len = l_len or -(-(air - 20) // 4) * 3 - 3
    lsig = [1, 1, 0, 1, 0] + [(l_len >> i) & 1 for i in range(12)]
    lsig += [sum(lsig) & 1] + [0] * 6
    hsig = [(mcs >> i) & 1 for i in range(7)] + [0] + [(length >> i) & 1 for i in range(16)]
    hsig += [1, 1, 1, 0, int(stbc), 0, int(bool(ldpc)), int(sgi), 0, 0]
    for at, v in (ht_sig or {}).items():
        hsig[at] = v
    hsig += crc8(hsig) + [0] * 6
    c_l, c_h = convolve(np.array(lsig, np.uint8)), convolve(np.array(hsig, np.uint8))
    for s, (c48, turn) in enumerate(((c_l, 1), (c_h[:48], 1j), (c_h[48:], 1j))):
        f = grid(turn * constellation(interleave(c48, 1, False), 1), DATA48)
        f[PILOTS % 64] = np.array([1, 1, 1, -1]) * POLARITY[s]
        send(lambda c: f, 52, 16, legacy_shift)
    send(lambda c: LSTF, 52, 0, ht_shift, 80)
    if stbc:
        for signs in ((1, 1), (-1, 1)):  # columns of the P matrix, equation 19-27
            send(lambda c: signs[c] * HTLTF, 56, 16, ht_shift)
    else:
        send(lambda c: HTLTF, 56, 16, ht_shift)

    d = [constellation(b if ldpc else interleave(b, per_tone, True), per_tone) for b in coded.reshape(n_sym, n_cbps)]
    for m in range(n_sym):
        if stbc:  # table 19-18: the second chain sends -d*(2m+1), d*(2m)
            tx = (d[m], np.conj(d[m - 1]) if m & 1 else -np.conj(d[m + 1]))
        else:
            tx = (d[m],) * chains
        f = []
        for c in range(chains):
            g = grid(tx[c], DATA52)
            psi = np.array(PSI[2][c] if stbc else PSI[1][0])
            g[PILOTS % 64] = POLARITY[(m + 3) % 127] * psi[(m + np.arange(4)) % 4]
            f.append(g)
        send(lambda c: f[c], 56, cp, ht_shift)
    return np.array([np.concatenate(o) for o in out])


def ldpc_coder(ref):
    """The coder that frame() takes, from the module oipc_ldpc_ref."""
    def coder(bits, mcs, stbc):
        n_cbps = 52 * BITS[mcs]
        plan = ref.layout(len(bits) // 8 - 2, n_cbps, "%d/%d" % RATE[mcs], 2 if stbc else 1)
        return np.asarray(ref.encode_frame(bits, plan), np.uint8)

    return coder


def block_ack(chains: int = 1) -> np.ndarray:
    """A legacy frame of 32 bytes at 24 Mb/s, as another station answers with: 16-QAM, rate 1/2."""
    psdu = bytes([0x94, 0]) + bytes(26)
    psdu += struct.pack("<I", zlib.crc32(psdu))
    n_sym = -(-(16 + 8 * len(psdu) + 6) // 96)
    bits = np.zeros(96 * n_sym, np.uint8)
    bits[16 : 16 + 8 * len(psdu)] = np.unpackbits(np.frombuffer(psdu, np.uint8), bitorder="little")
    bits ^= scrambler(len(bits), 0x5D)
    bits[16 + 8 * len(psdu) :][:6] = 0
    lsig = [1, 0, 0, 1, 0] + [(len(psdu) >> i) & 1 for i in range(12)]
    lsig += [sum(lsig) & 1] + [0] * 6
    out = [[] for _ in range(chains)]

    def send(f, prefix, repeat=None):
        for c in range(chains):
            t = np.roll(np.fft.ifft(f) * 64 / np.sqrt(52 * chains), -(0, CHAIN2_LEGACY)[c])
            out[c].append(t[(np.arange(repeat) - prefix) % 64] if repeat else np.concatenate((t[64 - prefix :], t)))

    send(LSTF, 0, 160)
    send(LLTF, 32, 160)
    symbols = [constellation(interleave(convolve(np.array(lsig, np.uint8)), 1, False), 1)]
    symbols += [constellation(interleave(b, 4, False), 4) for b in convolve(bits).reshape(n_sym, 192)]
    for s, d in enumerate(symbols):
        f = grid(d, DATA48)
        f[PILOTS % 64] = np.array([1, 1, 1, -1]) * POLARITY[s]
        send(f, 16)
    return np.array([np.concatenate(o) for o in out])


def joined(frames, gap: int) -> np.ndarray:
    """One waveform of several frames, with so many silent samples between them."""
    quiet = np.zeros((frames[0].shape[0], gap), complex)
    return np.concatenate([x for f in frames for x in (f, quiet)], 1)


def make_psdu(length: int, seq: int, good: bool = True) -> bytes:
    """A data MPDU with the payload that ofdm_bench_main.c expects of this sequence number."""
    head = bytes([8, 1, 0, 0]) + b"\xff" * 6 + b"\x57\x42" + bytes(4) + b"\x57\x42" + bytes(4)
    head += struct.pack("<H", (seq << 4) & 0xFFFF)
    body = head + bytes((seq * 17 + j) & 0xFF for j in range(length - 28))
    return body + struct.pack("<I", zlib.crc32(body) ^ (0 if good else 1))


def receive(rng, frames, antennas: int, snr_db: float, echo: float = 0.0, ppm: float = 0.0,
            echo_delay: float = 2.0, level: float = 28.0,
            lead: int = 3000, cfo: float = 0.0, wander: float = 0.0, neighbour: float | None = None) -> np.ndarray:
    """What the radio samples at 192/125 of the channel's rate, [antennas, n, 2] int8. Every chain reaches every antenna with
    its own phase and, with echo > 0, one echo of that amplitude so many samples later. ppm: how much faster the sender's clock is.
    level: rms of the samples during a frame. lead: samples of noise before the first.
    cfo: how much higher its carrier is, over the sample rate. wander: the oscillators' phase swings so many rad either way in
    25 data symbols. neighbour: a station on the next channel is on the air when each frame begins; so many dB of it, over our
    signal, come through the radio's filter at the edge of what is sampled."""
    fs_ratio = 192 / 125
    parts, starts = [np.zeros((antennas, lead), complex)], []
    for w in frames:
        starts.append(sum(p.shape[1] for p in parts))
        n = 125 * -(-(w.shape[1] + 125) // 125)
        spec = np.fft.fft(w, n, axis=1)
        k = np.fft.fftfreq(n)
        gain = np.exp(2j * np.pi * rng.random((antennas, w.shape[0])))
        late = echo * np.exp(2j * np.pi * rng.random((antennas, w.shape[0])))
        h = gain[:, :, None] + late[:, :, None] * np.exp(-2j * np.pi * k * echo_delay)
        y = np.einsum("acn,cn->an", h, spec)
        m = n * 192 // 125
        wide = np.zeros((antennas, m * (8 if ppm else 1)), complex)
        wide[:, : n // 2] = y[:, : n // 2]
        wide[:, n // 2 - n :] = y[:, n // 2 :]
        r = np.fft.ifft(wide, axis=1) * wide.shape[1] / n
        if ppm:  # cubic interpolation between samples eight times closer than needed
            t = np.arange(8, m - 8) * 8 * (1 + ppm * 1e-6)
            i, u = t.astype(int), t % 1
            y0, y1, y2, y3 = (r[:, i + o] for o in (-1, 0, 1, 2))
            r = y1 + 0.5 * u * (y2 - y0 + u * (2 * y0 - 5 * y1 + 4 * y2 - y3 + u * (3 * (y1 - y2) + y3 - y0)))
        parts += [r, np.zeros((antennas, 2000), complex)]
    x = np.concatenate(parts, 1)
    turns = cfo * np.arange(x.shape[1]) + wander / (2 * np.pi) * np.sin(2 * np.pi * np.arange(x.shape[1]) / (25 * 80 * fs_ratio))
    x = x * np.exp(2j * np.pi * turns)
    if neighbour is not None:
        n = x.shape[1]
        f = np.fft.fftfreq(n)
        there = np.fft.fft(rng.normal(size=x.shape) + 1j * rng.normal(size=x.shape)) * ((f > 0.363) | (f < -0.465))
        there = np.fft.ifft(there)
        on = np.zeros(n)
        for s in starts:
            on[max(0, s - 1500) : s + 400] = 10 ** (neighbour / 20) / np.sqrt(np.mean(np.abs(there) ** 2))
        x = x + there * on
    noise = 10 ** (-snr_db / 20) / np.sqrt(2) * np.sqrt(fs_ratio)
    x = x + noise * (rng.normal(size=x.shape) + 1j * rng.normal(size=x.shape))
    x *= level / np.sqrt(1 + echo * echo + 2 * noise * noise)
    return np.clip(np.rint(np.stack((x.real, x.imag), -1)), -127, 127).astype(np.int8)


def write_capture(path: Path, iq: np.ndarray, rate: int = 15_360_000) -> None:
    antennas, n = iq.shape[:2]
    fmt = {1: 1, 4: 4}[antennas]
    header = struct.pack("<IHHIIBBBBiQQQQ8s", 0x31514946, 1, 64, rate, 5745, 5 if rate > 20e6 else 4, fmt, 2 ** antennas - 1, 0, 0, n, 0, 0, 0, b"")
    path.write_bytes(header + iq.transpose(1, 0, 2).tobytes())


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", type=Path)
    ap.add_argument("--mcs", type=int, default=2)
    ap.add_argument("--stbc", action="store_true")
    ap.add_argument("--sgi", action="store_true")
    ap.add_argument("--ldpc", action="store_true")
    ap.add_argument("--chains", type=int, default=1)
    ap.add_argument("--antennas", type=int, default=1, choices=(1, 4))
    ap.add_argument("--bytes", type=int, default=600, help="PSDU length")
    ap.add_argument("--packets", type=int, default=4)
    ap.add_argument("--snr", type=float, default=30.0)
    ap.add_argument("--echo", type=float, default=0.0)
    ap.add_argument("--echo-delay", type=float, default=2.0, help="in samples of the channel's rate")
    ap.add_argument("--ppm", type=float, default=0.0)
    ap.add_argument("--joined", type=int, metavar="GAP", help="all packets in a row, this many samples apart")
    ap.add_argument("--block-ack", type=int, metavar="GAP", help="a legacy frame this many samples before each packet")
    ap.add_argument("--l-sig-length", type=int)
    ap.add_argument("--bad-fcs", action="store_true")
    ap.add_argument("--ht-sig", action="append", default=[], metavar="BIT=VALUE", help="change a bit of HT-SIG only")
    ap.add_argument("--level", type=float, default=28.0, help="rms of the samples during a frame")
    ap.add_argument("--lead", type=int, default=3000, help="samples of noise before the first frame")
    ap.add_argument("--cfo", type=float, default=0.0, metavar="HZ")
    ap.add_argument("--wander", type=float, default=0.0, metavar="RAD")
    ap.add_argument("--neighbour", type=float, metavar="DB", help="a station on the next channel when each frame begins")
    ap.add_argument("--width", type=int, default=10, choices=(10, 20), help="MHz: the same samples, at half or full rate")
    ap.add_argument("--seed", type=int, default=5)
    a = ap.parse_args()
    rng = np.random.default_rng(a.seed)
    bits = {int(at): int(v) for at, v in (x.split("=") for x in a.ht_sig)}
    ldpc = None
    if a.ldpc:
        import oipc_ldpc_ref
        ldpc = ldpc_coder(oipc_ldpc_ref)
    frames = [frame(make_psdu(a.bytes, i, not a.bad_fcs), a.mcs, chains=a.chains, stbc=a.stbc, sgi=a.sgi, ldpc=ldpc, ht_sig=bits,
                    l_len=a.l_sig_length, seed=1 + int(rng.integers(127))) for i in range(a.packets)]
    if a.block_ack is not None:
        frames = [joined([block_ack(f.shape[0]), f], a.block_ack) for f in frames]
    if a.joined is not None:
        frames = [joined(frames, a.joined)]
    rate = 1_536_000 * a.width
    write_capture(a.out, receive(rng, frames, a.antennas, a.snr, a.echo, a.ppm, a.echo_delay, a.level, a.lead, a.cfo / rate, a.wander, a.neighbour), rate)
    return 0


if __name__ == "__main__":
    sys.exit(main())
