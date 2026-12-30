#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (c) 2026 Falcon Project Contributors
"""onboard_ofdm_forensics.py — Synthetic 15.36 MS/s FIQ1 generator & Sparrow2 .iq analyzer.

Pure Python 3 (zero mandatory third-party deps; NumPy not required).
Matches src/ofdm/ exact IEEE 802.11 10 MHz HT-MF (52-tone MCS1/2 QPSK, MCS3/4 16-QAM)
and Legacy 802.11a (48-tone QPSK 3/4) modulation.

Usage:
  python3 tools/onboard_ofdm_forensics.py --synth --flc build/demo.flc --out build/synth_ht10.iq \
      --phy ht10 --snr 22 --cfo-ppm 8 --multipath 0.10 --duty 0.68 --max-packets 160
  python3 tools/onboard_ofdm_forensics.py --inspect build/synth_ht10.iq
"""
import argparse
import cmath
import json
import math
import random
import struct
import sys
import time
import zlib

FIQ1_MAGIC = 0x31514946
FIQ1_HDR_FMT = "<IHHIIBBBBiQQQQ8s"
FIQ1_FMT_IQ8 = 1
FIQ1_FMT_IQ8X4 = 4
FIQ1_FLAG_SYNTH = 0x01
FIQ1_FLAG_HT10 = 0x02
FIQ1_FLAG_11A10 = 0x04

RATE_IN = 15360000
RATE_10M = 10000000
FALCON_SA = bytes([0x57, 0x42, 0x46, 0x41, 0x4C, 0x02])
BCAST_DA = b"\xff\xff\xff\xff\xff\xff"

# IEEE 802.11 frequency-domain sequences (FFT index 0..63 = k 0..+31, -32..-1)
LLTF_FREQ = [
    0, 1,-1,-1, 1, 1,-1, 1,-1, 1,-1,-1,-1,-1,-1, 1, 1,-1,-1, 1,-1, 1,-1, 1, 1, 1, 1,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1, 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1
]

HTLTF_FREQ = [
    0, 1,-1,-1, 1, 1,-1, 1,-1, 1,-1,-1,-1,-1,-1, 1, 1,-1,-1, 1,-1, 1,-1, 1, 1, 1, 1,-1,-1,
    0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1, 1, 1,-1,-1, 1, 1,-1, 1,-1, 1, 1, 1, 1
]

# L-STF nonzero tones scaled by sqrt(13/6)
_STF_SC = math.sqrt(13.0 / 6.0)
LSTF_FREQ = [0j] * 64
_STF_MAP = {
    -24: (1 + 1j), -20: (-1 - 1j), -16: (1 + 1j), -12: (-1 - 1j), -8: (-1 - 1j), -4: (1 + 1j),
      4: (-1 - 1j),  8: (-1 - 1j),  12: (1 + 1j),  16: (1 + 1j),  20: (1 + 1j),  24: (1 + 1j),
}
for _k, _v in _STF_MAP.items():
    LSTF_FREQ[_k & 63] = _v * _STF_SC

PILOT_IDX = [43, 57, 7, 21]  # -21, -7, +7, +21
DATA_IDX_48 = [
    38,39,40,41,42, 44,45,46,47,48,49,50,51,52,53,54,55,56, 58,59,60,61,62,63,
     1, 2, 3, 4, 5, 6,  8, 9,10,11,12,13,14,15,16,17,18,19,20, 22,23,24,25,26
]
DATA_IDX_52 = [
    36,37,38,39,40,41,42, 44,45,46,47,48,49,50,51,52,53,54,55,56, 58,59,60,61,62,63,
     1, 2, 3, 4, 5, 6,  8, 9,10,11,12,13,14,15,16,17,18,19,20, 22,23,24,25,26,27,28
]

PILOT_POL = [
     1, 1, 1, 1,-1,-1,-1, 1,-1,-1,-1,-1, 1, 1,-1, 1,
    -1,-1, 1, 1,-1, 1, 1,-1, 1, 1, 1, 1, 1, 1,-1, 1,
     1, 1,-1, 1, 1,-1,-1, 1, 1, 1,-1, 1,-1,-1,-1, 1,
    -1, 1,-1,-1, 1,-1,-1, 1, 1, 1, 1, 1,-1,-1, 1, 1,
    -1,-1, 1,-1, 1,-1, 1, 1,-1,-1,-1, 1, 1,-1,-1,-1,
    -1, 1,-1,-1, 1,-1, 1, 1, 1, 1,-1, 1,-1, 1,-1, 1,
    -1,-1,-1,-1,-1, 1,-1, 1, 1,-1, 1,-1, 1, 1, 1,-1,
    -1, 1,-1,-1,-1, 1, 1, 1,-1,-1,-1,-1,-1,-1,-1
]
HT_PSI = [
    (1, 1, 1, -1),
    (1, 1, -1, 1),
    (1, -1, 1, 1),
    (-1, 1, 1, 1),
]


def _make_interleaver(ncbps, ncol):
    nrow = ncbps // ncol
    # tx[i] = in[k]
    return [nrow * (k % ncol) + (k // ncol) for k in range(ncbps)]


def _make_interleaver_16qam():
    # IEEE 802.11n 16-QAM (N_cbps=208, N_bpsc=4, N_col=13, N_row=16, s=2)
    ncbps, ncol, nrow, s = 208, 13, 16, 2
    out = []
    for k in range(ncbps):
        i = nrow * (k % ncol) + (k // ncol)
        j = s * (i // s) + (i + ncbps - (ncol * i) // ncbps) % s
        out.append(j)
    return out


INT_48 = _make_interleaver(48, 16)
INT_96 = _make_interleaver(96, 16)
INT_104 = _make_interleaver(104, 13)
INT_208 = _make_interleaver_16qam()
SQRT10 = math.sqrt(10.0)


# Precompute 64-pt DFT/IDFT tables for super fast pure-Python transforms
_COS64 = [[math.cos(2.0 * math.pi * k * n / 64.0) for k in range(64)] for n in range(64)]
_SIN64 = [[math.sin(2.0 * math.pi * k * n / 64.0) for k in range(64)] for n in range(64)]


def fft64(x, inverse=False):
    # Cooley-Tukey radix-2 DIT (much faster than naive O(N^2))
    n = 64
    a = list(x)
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j |= bit
        if i < j:
            a[i], a[j] = a[j], a[i]
    sign = 1.0 if inverse else -1.0
    length = 2
    while length <= n:
        half = length >> 1
        ang = sign * 2.0 * math.pi / length
        wstep = complex(math.cos(ang), math.sin(ang))
        for i in range(0, n, length):
            w = 1.0 + 0.0j
            for k in range(half):
                u = a[i + k]
                v = a[i + k + half] * w
                a[i + k] = u + v
                a[i + k + half] = u - v
                w *= wstep
        length <<= 1
    if inverse:
        # Match unscaled C forward FFT / 64 scaling: use unit-power normalization sqrt(1/64) = 1/8
        # Here C forward FFT computes (1/64) * sum x[n] e^{-j...}, so IDFT is plain sum X[k] e^{+j...}!
        # Keep IDFT scaled by 1/sqrt(64) for clean amplitude near 1.0 (C normalizes H_k!).
        inv = 1.0 / 8.0
        a = [v * inv for v in a]
    return a


def ofdm_symbol(freq_bins, cp_len=16):
    td = fft64(freq_bins, inverse=True)
    return td[64 - cp_len:] + td


def build_preamble_base(is_ht):
    stf64 = fft64(LSTF_FREQ, inverse=True)
    stf16 = stf64[:16]
    # Window-free exact 10 repetitions = 160 samples
    lstf = stf16 * 10
    ltf64 = fft64([complex(v, 0.0) for v in LLTF_FREQ], inverse=True)
    lltf = ltf64[32:] + ltf64 + ltf64
    return lstf, lltf


def parity7(x):
    x ^= x >> 4
    x ^= x >> 2
    x ^= x >> 1
    return x & 1


def bcc_encode_r12(bits):
    reg = 0
    out = []
    for b in bits:
        reg = ((reg << 1) | (b & 1)) & 0x7F
        out.append(parity7(reg & 0x6D))  # G0 = 133_8
        out.append(parity7(reg & 0x4F))  # G1 = 171_8
    return out


def puncture_r34(coded_r12):
    out = []
    n = len(coded_r12)
    for i in range(0, n, 6):
        grp = coded_r12[i:i + 6]
        if len(grp) == 6:
            out.extend([grp[0], grp[1], grp[2], grp[5]])
    return out


def scramble_bits(bits, seed=0x5D):
    reg = seed & 0x7F
    if reg == 0:
        reg = 0x5D
    out = []
    for b in bits:
        fb = ((reg >> 6) ^ (reg >> 3)) & 1
        reg = ((reg << 1) | fb) & 0x7F
        out.append((b & 1) ^ fb)
    return out


def htsig_crc8(bits34):
    reg = 0xFF
    for b in bits34:
        fb = ((reg >> 7) ^ (b & 1)) & 1
        reg = (reg << 1) & 0xFF
        if fb:
            reg ^= 0x07
    return (~reg) & 0xFF


def interleave(bits, tbl):
    out = [0] * len(tbl)
    for k, dst in enumerate(tbl):
        out[dst] = bits[k]
    return out


def build_mpdu(sbi_payload, seq_num, sa=FALCON_SA):
    hdr = bytearray(24)
    hdr[0] = 0x08
    hdr[1] = 0x00
    hdr[4:10] = BCAST_DA
    hdr[10:16] = sa
    hdr[16:22] = sa
    seq_ctrl = (seq_num & 0x0FFF) << 4
    hdr[22] = seq_ctrl & 0xFF
    hdr[23] = (seq_ctrl >> 8) & 0xFF
    body = bytes(hdr) + sbi_payload
    fcs = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", fcs)


def modulate_packet_10m(psdu, is_ht, seed=0x5D, mcs=2, data_gain=1.0, ht_flags=()):
    lstf, lltf = build_preamble_base(is_ht)
    psdu_len = len(psdu)
    sig = list(lstf) + list(lltf)
    if is_ht and mcs not in (1, 2, 3, 4):
        raise ValueError(f"unsupported HT MCS {mcs} (use 1, 2, 3 or 4)")
    ht_ndbps = {1: 52, 2: 78, 3: 104, 4: 156}
    qam16 = is_ht and mcs in (3, 4)

    # L-SIG: RATE=0x0E (11a QPSK 3/4, 18 Mbps) or 0x0D (HT-MF spoofed 6 Mbps)
    rate_val = 0x0D if is_ht else 0x0E
    lsig_len = psdu_len
    if is_ht:
        # Approximate HT airtime in 6 Mbps legacy length field (matches 802.11n)
        n_syms_ht = math.ceil((16 + psdu_len * 8 + 6) / float(ht_ndbps[mcs]))
        lsig_len = min(4095, (2 + n_syms_ht) * 3)
    lsig_bits = [(rate_val >> i) & 1 for i in range(4)] + [0]
    lsig_bits += [(lsig_len >> i) & 1 for i in range(12)]
    lsig_bits.append(sum(lsig_bits) & 1)
    lsig_bits += [0] * 6
    lsig_coded = interleave(bcc_encode_r12(lsig_bits), INT_48)
    f = [0j] * 64
    p = PILOT_POL[0]
    for idx, pv in zip(PILOT_IDX, (p, p, p, -p)):
        f[idx] = complex(pv, 0.0)
    for b, idx in zip(lsig_coded, DATA_IDX_48):
        f[idx] = 1.0 + 0j if b else -1.0 + 0j
    sig.extend(ofdm_symbol(f))

    if is_ht:
        # HT-SIG1 + HT-SIG2 (Q-BPSK: 0 -> -j, 1 -> +j)
        ht = [0] * 48
        for i in range(7):
            ht[i] = (mcs >> i) & 1
        ht[7] = 0
        for i in range(16):
            ht[8 + i] = (psdu_len >> i) & 1
        ht[24] = 1  # smoothing
        ht[25] = 1  # not sounding
        ht[26] = 1  # reserved
        for flag in ht_flags:
            ht[{"streams": 3, "wide": 7, "aggregate": 27, "stbc": 28, "ldpc": 30, "sgi": 31}[flag]] = 1  # announced only: the data stays plain BCC
        crc = htsig_crc8(ht[:34])
        for i in range(8):
            ht[34 + i] = (crc >> (7 - i)) & 1
        ht_coded = bcc_encode_r12(ht)
        for s in range(2):
            sym_bits = interleave(ht_coded[s * 48:(s + 1) * 48], INT_48)
            f = [0j] * 64
            p = PILOT_POL[1 + s]
            for idx, pv in zip(PILOT_IDX, (p, p, p, -p)):
                f[idx] = complex(pv, 0.0)
            for b, idx in zip(sym_bits, DATA_IDX_48):
                f[idx] = 1j if b else -1j
            sig.extend(ofdm_symbol(f))

        # HT-STF (80 samples) + HT-LTF1 (80 samples, 56 tones)
        ht_stf = lstf[:80]
        sig.extend(ht_stf)
        sig.extend(ofdm_symbol([complex(v, 0.0) for v in HTLTF_FREQ], cp_len=16))

    # DATA field
    ndbps = ht_ndbps[mcs] if is_ht else 72
    ncbps = 208 if qam16 else (104 if is_ht else 96)
    data_idx = DATA_IDX_52 if is_ht else DATA_IDX_48
    int_tbl = INT_208 if qam16 else (INT_104 if is_ht else INT_96)
    pilot_base = 3 if is_ht else 1

    psdu_bits = []
    for byte in psdu:
        for b in range(8):
            psdu_bits.append((byte >> b) & 1)
    n_syms = math.ceil((16 + len(psdu_bits) + 6) / float(ndbps))
    n_info = n_syms * ndbps
    info = [0] * 16 + psdu_bits + [0] * (n_info - 16 - len(psdu_bits))
    scr = scramble_bits(info, seed=seed)
    # Zero 6 tail bits AFTER scrambling
    tail_pos = 16 + len(psdu_bits)
    for k in range(6):
        if tail_pos + k < len(scr):
            scr[tail_pos + k] = 0
    if is_ht and mcs in (1, 3):
        coded = bcc_encode_r12(scr)  # rate 1/2: no puncturing (MCS1 QPSK, MCS3 16-QAM)
    else:
        coded = puncture_r34(bcc_encode_r12(scr))
    q_norm = 1.0 / math.sqrt(2.0)
    q16_norm = 1.0 / SQRT10

    for m in range(n_syms):
        sb = interleave(coded[m * ncbps:(m + 1) * ncbps], int_tbl)
        f = [0j] * 64
        pp = PILOT_POL[(pilot_base + m) % 127]
        psi = HT_PSI[m & 3] if is_ht else (1, 1, 1, -1)
        for idx, pv in zip(PILOT_IDX, psi):
            f[idx] = complex(pp * pv, 0.0)
        if not qam16:
            for i, idx in enumerate(data_idx):
                bi = 1.0 if sb[i * 2] else -1.0
                bq = 1.0 if sb[i * 2 + 1] else -1.0
                f[idx] = complex(bi * q_norm, bq * q_norm)
        else:
            # 16-QAM Gray map: (b0,b1)->I, (b2,b3)->Q; I=(2b0-1)*(2-(2b1-1))/sqrt(10)
            for i, idx in enumerate(data_idx):
                b0, b1, b2, b3 = sb[i * 4:i * 4 + 4]
                iv = (2 * b0 - 1) * (2 - (2 * b1 - 1))
                qv = (2 * b2 - 1) * (2 - (2 * b3 - 1))
                f[idx] = complex(iv * q16_norm, qv * q16_norm)
        sym_samps = ofdm_symbol(f)
        if data_gain != 1.0:
            sym_samps = [v * data_gain for v in sym_samps]
        sig.extend(sym_samps)

    return sig


def build_upsample_poly192():
    """Polyphase windowed-sinc table for 10.00 -> 15.36 MS/s (ratio 192 / 125)."""
    fc = 4.75 / 15.36
    taps = 8
    half = (taps - 1) * 0.5
    tbl = []
    for p in range(192):
        frac = p / 192.0
        w = []
        s = 0.0
        for k in range(taps):
            x = k - half - frac
            sinc = 2.0 * fc if abs(x) < 1e-9 else math.sin(2.0 * math.pi * fc * x) / (math.pi * x)
            u = max(0.0, min(1.0, (k - frac) / (taps - 1)))
            win = 0.42 - 0.5 * math.cos(2.0 * math.pi * u) + 0.08 * math.cos(4.0 * math.pi * u)
            v = sinc * win
            w.append(v)
            s += v
        tbl.append([v / s for v in w])
    return tbl


UPSAMPLE_POLY = build_upsample_poly192()


def resample_10_to_1536(sig):
    # Pad edges with zeros for clean interpolation
    padded = [0j] * 4 + list(sig) + [0j] * 8
    n_in = len(sig)
    out = []
    phase = 0
    idx = 0
    while idx < n_in:
        h = UPSAMPLE_POLY[phase]
        sr = 0.0
        si = 0.0
        for k in range(8):
            v = padded[idx + k]
            hk = h[k]
            sr += v.real * hk
            si += v.imag * hk
        out.append(complex(sr, si))
        phase += 125
        if phase >= 192:
            phase -= 192
            idx += 1
    return out


def read_flc(path, max_packets=0):
    pkts = []
    with open(path, "rb") as f:
        magic, ver, _r1, cnt, _r2 = struct.unpack(">4sHHII", f.read(16))
        if magic != b"FLC2":
            raise ValueError(f"bad FLC magic: {magic!r}")
        for _ in range(cnt):
            l, ts = struct.unpack(">II", f.read(8))
            d = f.read(l)
            if len(d) != l:
                break
            pkts.append((ts, d))
            if max_packets > 0 and len(pkts) >= max_packets:
                break
    return pkts


def synth_payload_packets(max_packets, payload_bytes):
    n = max_packets if max_packets > 0 else 140
    pay = max(128, min(int(payload_bytes), 1280))
    pkts = []
    for i in range(n):
        body = bytes((i * 17 + j) & 0xFF for j in range(pay))
        pkts.append((0, body))
    return pkts


def cmd_synth(args):
    rng = random.Random(args.seed)
    bad_fcs = set()
    if getattr(args, "bad_fcs_indexes", ""):
        for tok in str(args.bad_fcs_indexes).split(","):
            tok = tok.strip()
            if not tok:
                continue
            bad_fcs.add(int(tok))
    if args.flc and args.flc != "-":
        flc_pkts = read_flc(args.flc, args.max_packets)
    else:
        flc_pkts = synth_payload_packets(args.max_packets, getattr(args, "packet_bytes", 1280))
    is_ht = (args.phy == "ht10")
    mac_sa = FALCON_SA
    if getattr(args, "mac_sa", ""):
        raw = bytes.fromhex(str(args.mac_sa).replace(":", "").replace("-", ""))
        if len(raw) != 6:
            raise ValueError("--mac-sa needs 6 bytes (e.g. 02:11:22:33:44:55)")
        mac_sa = raw
    cfo_hz = args.cfo_ppm * 5745.0  # 5.745 GHz * ppm
    cfo_inc = 2.0 * math.pi * cfo_hz / RATE_IN
    mp = args.multipath

    # 4 antenna profiles (ant 2 strongest so --ant best selects ant 2 by default)
    def _parse4(spec, name):
        vals = [float(x) for x in str(spec).split(",")]
        if len(vals) != 4:
            raise ValueError(f"--{name} needs 4 comma-separated values")
        return vals
    ant_gains = _parse4(getattr(args, "ant_gains", "0.65,0.80,1.00,0.50"), "ant-gains")
    ant_snr_off = _parse4(getattr(args, "ant_snr_off", "-4.0,-1.5,0.0,-6.0"), "ant-snr-off")
    ant_phases = [math.radians(v) for v in
                  _parse4(getattr(args, "ant_phases_deg", "0,0,0,0"), "ant-phases-deg")]
    # Signal peak scale so RMS sits around ~28 in int8 at the default 36.0
    base_scale = float(getattr(args, "amp_scale", 36.0))
    ant_noise_sig = []
    for i in range(4):
        snr_lin = 10.0 ** ((args.snr + ant_snr_off[i]) / 10.0)
        sig_rms = base_scale * ant_gains[i] * 0.72
        ant_noise_sig.append(sig_rms / math.sqrt(2.0 * snr_lin))

    def clamp_i8(v):
        iv = int(round(v))
        if iv > 127:
            return 127
        if iv < -127:
            return -127
        return iv

    total_samples = 0
    out_buf = bytearray()
    frame_map = []
    # Leading dead-air floor so adaptive squelch initializes cleanly
    lead_gap = 640
    for _ in range(lead_gap):
        for a in range(4):
            ns = ant_noise_sig[a]
            out_buf.append(clamp_i8(rng.gauss(0.0, ns)) & 0xFF)
            out_buf.append(clamp_i8(rng.gauss(0.0, ns)) & 0xFF)
    total_samples += lead_gap

    phase = 0.0
    mp_delay = 5  # ~0.32 us multipath echo
    for idx, (_ts, sbi) in enumerate(flc_pkts):
        # Split large FLC records into <= 1280B (5-subblock) air packets matching g3_sdr packing
        for off in range(0, len(sbi), 1280):
            chunk = sbi[off:off + 1280]
            if not chunk:
                continue
            pkt_id = len(frame_map)
            psdu = bytearray(build_mpdu(chunk, idx, sa=mac_sa))
            if pkt_id in bad_fcs:
                psdu[-1] ^= 0x01
            psdu = bytes(psdu)
            sig10 = modulate_packet_10m(psdu, is_ht, seed=0x13 + ((idx * 7) % 100),
                                        mcs=getattr(args, "mcs", 2),
                                        ht_flags=[f for f in args.ht_flags.split(",") if f],
                                        data_gain=getattr(args, "data_gain", 1.0))
            sig15 = resample_10_to_1536(sig10)
            pa_comp = float(getattr(args, "pa_compress", 0.0))
            if pa_comp > 0.0 and len(sig15) > 0:
                rms_p = math.sqrt(sum(v.real * v.real + v.imag * v.imag for v in sig15) / len(sig15))
                if rms_p > 1e-6:
                    sat = rms_p / pa_comp
                    sat_sq = sat * sat
                    out_pa = []
                    for v in sig15:
                        p2 = v.real * v.real + v.imag * v.imag
                        u2 = p2 / sat_sq
                        am = (1.0 + u2 * u2) ** -0.25
                        pm = math.radians(-18.0 * max(0.0, math.sqrt(p2) / rms_p - 0.8))
                        out_pa.append(v * am * cmath.exp(1j * pm))
                    rms_after = math.sqrt(sum(v.real * v.real + v.imag * v.imag for v in out_pa) / len(out_pa))
                    norm = rms_p / max(rms_after, 1e-6)
                    sig15 = [v * norm for v in out_pa]
            # Apply mild multipath + CFO + random packet phase
            ph0 = phase + rng.uniform(0.0, 2.0 * math.pi)
            n_s = len(sig15)
            pkt_start = total_samples
            for n in range(n_s):
                s = sig15[n]
                if mp > 0.0 and n >= mp_delay:
                    s = s + sig15[n - mp_delay] * (mp * (0.7 + 0.3j))
                rot = cmath.exp(1j * (ph0 + cfo_inc * n))
                s = s * rot * base_scale
                for a in range(4):
                    g = ant_gains[a]
                    ns = ant_noise_sig[a]
                    rot_a = cmath.exp(1j * ant_phases[a])
                    sa = s * g * rot_a
                    vi = sa.real + rng.gauss(0.0, ns)
                    vq = sa.imag + rng.gauss(0.0, ns)
                    out_buf.append(clamp_i8(vi) & 0xFF)
                    out_buf.append(clamp_i8(vq) & 0xFF)
            total_samples += n_s
            pkt_end = total_samples
            frame_map.append({
                "packet_index": pkt_id,
                "source_record": idx,
                "source_offset": off,
                "payload_len": len(chunk),
                "psdu_len": len(psdu),
                "bad_fcs": pkt_id in bad_fcs,
                "start_sample": pkt_start,
                "end_sample": pkt_end,
            })
            phase = ph0 + cfo_inc * n_s

            # Realistic dead-air gap matching target duty cycle
            duty = max(0.20, min(0.95, args.duty))
            gap_n = max(320, int(n_s * (1.0 - duty) / duty))
            for _ in range(gap_n):
                for a in range(4):
                    ns = ant_noise_sig[a]
                    out_buf.append(clamp_i8(rng.gauss(0.0, ns)) & 0xFF)
                    out_buf.append(clamp_i8(rng.gauss(0.0, ns)) & 0xFF)
            total_samples += gap_n

    flags = FIQ1_FLAG_SYNTH | (FIQ1_FLAG_HT10 if is_ht else FIQ1_FLAG_11A10)
    hdr = struct.pack(
        FIQ1_HDR_FMT,
        FIQ1_MAGIC, 1, 64,
        RATE_IN, 5745, 4, FIQ1_FMT_IQ8X4, 0x0F, flags,
        20, total_samples, 0, 0, int(time.time()), b"\x00" * 8
    )
    with open(args.out, "wb") as f:
        f.write(hdr)
        f.write(out_buf)
    if args.frame_map:
        bps = 8
        body_off = 64
        for fr in frame_map:
            fr["start_byte"] = body_off + fr["start_sample"] * bps
            fr["end_byte"] = body_off + fr["end_sample"] * bps
        with open(args.frame_map, "w", encoding="utf-8") as mf:
            json.dump({
                "file": args.out,
                "sample_rate_hz": RATE_IN,
                "bytes_per_sample": bps,
                "header_bytes": body_off,
                "frames": frame_map,
            }, mf, indent=2)
            mf.write("\n")

    print(f"SYNTH OK: {args.out} | phy={args.phy} mcs={getattr(args, 'mcs', 2)} scale={args.amp_scale:g} | flc_records={len(flc_pkts)} | "
          f"samples={total_samples} ({total_samples / RATE_IN * 1000:.2f} ms) | "
          f"size={len(hdr) + len(out_buf)} B | snr={args.snr} dB | cfo={cfo_hz:.0f} Hz | "
          f"mp={mp:.2f} | duty={args.duty:.2f} | bad_fcs={len(bad_fcs)}")


def _stf_autocorr_ratio(samples_c, lag):
    n = len(samples_c)
    if n <= lag + 64:
        return 0.0
    best = 0.0
    win = 48
    step = 16
    for i in range(lag, n - win, step):
        rr = 0.0
        ri = 0.0
        pa = 0.0
        pb = 0.0
        for k in range(win):
            a = samples_c[i + k]
            b = samples_c[i + k - lag]
            rr += a.real * b.real + a.imag * b.imag
            ri += a.imag * b.real - a.real * b.imag
            pa += a.real * a.real + a.imag * a.imag
            pb += b.real * b.real + b.imag * b.imag
        denom = math.sqrt(pa * pb)
        if denom > 1e-6:
            r = min(1.0, math.hypot(rr, ri) / denom)
            if r > best:
                best = r
    return best


def _estimate_psd_bw(samples_c):
    nfft = 256
    if len(samples_c) < nfft:
        return 0.0, 0.0
    psd = [0.0] * nfft
    count = 0
    step = nfft
    for off in range(0, min(len(samples_c), nfft * 200) - nfft, step):
        chunk = samples_c[off:off + nfft]
        # Energy check: only include active bursts
        e = sum(v.real * v.real + v.imag * v.imag for v in chunk) / nfft
        if e < 25.0:
            continue
        # Hann window + radix-2 FFT
        a = [chunk[k] * (0.5 - 0.5 * math.cos(2.0 * math.pi * k / (nfft - 1))) for k in range(nfft)]
        j = 0
        for i in range(1, nfft):
            bit = nfft >> 1
            while j & bit:
                j ^= bit
                bit >>= 1
            j |= bit
            if i < j:
                a[i], a[j] = a[j], a[i]
        length = 2
        while length <= nfft:
            half = length >> 1
            ang = -2.0 * math.pi / length
            ws = complex(math.cos(ang), math.sin(ang))
            for i in range(0, nfft, length):
                w = 1.0 + 0.0j
                for k in range(half):
                    u = a[i + k]
                    v = a[i + k + half] * w
                    a[i + k] = u + v
                    a[i + k + half] = u - v
                    w *= ws
            length <<= 1
        for k in range(nfft):
            p = a[k].real * a[k].real + a[k].imag * a[k].imag
            psd[(k + nfft // 2) % nfft] += p
        count += 1
    if count == 0:
        return 0.0, 0.0
    psd = [p / count for p in psd]
    tot = sum(psd)
    if tot <= 0.0:
        return 0.0, 0.0
    # 99% occupied BW
    acc = 0.0
    lo_i = 0
    hi_i = nfft - 1
    for i, p in enumerate(psd):
        acc += p
        if acc >= 0.005 * tot:
            lo_i = i
            break
    acc = 0.0
    for i in range(nfft - 1, -1, -1):
        acc += psd[i]
        if acc >= 0.005 * tot:
            hi_i = i
            break
    bw99_mhz = (hi_i - lo_i) * (RATE_IN / nfft) / 1e6
    # Spectral flatness inside active region
    mid = [max(p, 1e-12) for p in psd[nfft // 4:3 * nfft // 4]]
    geo = math.exp(sum(math.log(p) for p in mid) / len(mid))
    arith = sum(mid) / len(mid)
    flatness = geo / arith if arith > 0.0 else 0.0
    return bw99_mhz, flatness


def _downsample_1536_to_10(samples_c):
    # Linear interpolation for fast forensics inspection
    n = len(samples_c)
    step = RATE_IN / float(RATE_10M)
    out = []
    pos = 0.0
    while int(pos) + 1 < n:
        i = int(pos)
        f = pos - i
        out.append(samples_c[i] * (1.0 - f) + samples_c[i + 1] * f)
        pos += step
    return out


def _qbpsk_check(sig15):
    sig10 = _downsample_1536_to_10(sig15[:4000])
    if len(sig10) < 700:
        return 0.0
    # Find STF plateau -> coarse CFO
    best_r = 0.0
    stf_i = 0
    cfo = 0.0
    for i in range(16, min(len(sig10) - 64, 1500), 4):
        rr = 0.0
        ri = 0.0
        pa = 0.0
        pb = 0.0
        for k in range(48):
            a = sig10[i + k]
            b = sig10[i + k - 16]
            rr += a.real * b.real + a.imag * b.imag
            ri += a.imag * b.real - a.real * b.imag
            pa += a.real * a.real + a.imag * a.imag
            pb += b.real * b.real + b.imag * b.imag
        if pa > 100.0 and pb > 100.0:
            r = min(1.0, math.hypot(rr, ri) / math.sqrt(pa * pb))
            if r > best_r:
                best_r = r
                stf_i = i
                cfo = math.atan2(ri, rr) / 16.0
    if best_r < 0.5:
        return 0.0
    derot = [sig10[n] * cmath.exp(-1j * cfo * n) for n in range(len(sig10))]
    ltf_td = fft64([complex(v, 0.0) for v in LLTF_FREQ], inverse=True)
    # Matched filter L-LTF
    best_m = 0.0
    ltf_i = stf_i
    lo = max(0, stf_i)
    hi = min(len(derot) - 128, stf_i + 320)
    for pos in range(lo, hi):
        cr = 0.0
        ci = 0.0
        for k in range(64):
            a = derot[pos + k]
            b = ltf_td[k]
            cr += a.real * b.real + a.imag * b.imag
            ci += a.imag * b.real - a.real * b.imag
        m = cr * cr + ci * ci
        if m > best_m:
            best_m = m
            ltf_i = pos
    # Check if we hit LTF2
    if ltf_i >= 64:
        cr = sum((derot[ltf_i - 64 + k] * ltf_td[k].conjugate()).real for k in range(64))
        ci = sum((derot[ltf_i - 64 + k] * ltf_td[k].conjugate()).imag for k in range(64))
        if cr * cr + ci * ci > 0.35 * best_m:
            ltf_i -= 64
    if ltf_i + 128 + 160 >= len(derot):
        return 0.0
    # Fine CFO
    fc = sum(derot[ltf_i + 64 + k] * derot[ltf_i + k].conjugate() for k in range(64))
    fcfo = math.atan2(fc.imag, fc.real) / 64.0
    derot = [derot[n] * cmath.exp(-1j * fcfo * (n - ltf_i)) for n in range(len(derot))]
    y1 = fft64(derot[ltf_i:ltf_i + 64])
    y2 = fft64(derot[ltf_i + 64:ltf_i + 128])
    h = [(y1[k] + y2[k]) * 0.5 * LLTF_FREQ[k] if LLTF_FREQ[k] else 0j for k in range(64)]
    # Equalize symbol 1 (after L-SIG: offset +128 +80 +16)
    off = ltf_i + 128 + 80 + 16
    ys = fft64(derot[off:off + 64])
    re_e = 0.0
    im_e = 0.0
    for idx in DATA_IDX_48:
        z = ys[idx] * h[idx].conjugate()
        re_e += z.real * z.real
        im_e += z.imag * z.imag
    return im_e / re_e if re_e > 1e-9 else 0.0


def cmd_inspect(args):
    with open(args.inspect, "rb") as f:
        raw_hdr = f.read(64)
        if len(raw_hdr) != 64:
            sys.exit("invalid FIQ1 file (short header)")
        (magic, ver, hsz, rate, freq, bw, fmt, ant_mask, flags, gain_db,
         total_s, lost_s, paused_s, unix_s, _res) = struct.unpack(FIQ1_HDR_FMT, raw_hdr)
        if magic != FIQ1_MAGIC:
            sys.exit(f"bad FIQ1 magic: 0x{magic:08x}")
        bps = 8 if fmt == FIQ1_FMT_IQ8X4 else 2
        n_ant = 4 if fmt == FIQ1_FMT_IQ8X4 else 1
        f.seek(0, 2)
        actual_file_bytes = f.tell()
        expected_file_bytes = hsz + total_s * bps
        actual_samples = max(0, actual_file_bytes - hsz) // bps
        f.seek(hsz)
        data = f.read(min(total_s, actual_samples, 150000) * bps)
    n_s = len(data) // bps
    print(f"FIQ1: {args.inspect}")
    print(f"  version={ver} hdr_size={hsz} rate={rate} Hz freq={freq} MHz bw={bw} "
          f"fmt={fmt} ant_mask=0x{ant_mask:02x} flags=0x{flags:02x} gain={gain_db} dB")
    print(f"  total_samples={total_s} ({total_s / rate * 1000:.2f} ms) "
          f"lost={lost_s} paused={paused_s} utc={unix_s}")
    if actual_file_bytes != expected_file_bytes:
        print(f"  WARNING: TRUNCATED FILE: actual={actual_file_bytes} B ({actual_samples} samples) "
              f"!= expected={expected_file_bytes} B ({total_s} samples, hdr_size={hsz}, bps={bps})")

    best_ant = 0
    best_rms = -1.0
    best_vec = []
    for a in range(n_ant):
        sum_i = sum_q = sum_p = 0.0
        peak = 0
        sat = 0
        vec = []
        off_a = a * 2
        for i in range(n_s):
            iv = struct.unpack_from("b", data, i * bps + off_a)[0]
            qv = struct.unpack_from("b", data, i * bps + off_a + 1)[0]
            sum_i += iv
            sum_q += qv
            sum_p += iv * iv + qv * qv
            ai = abs(iv)
            aq = abs(qv)
            pk = ai if ai > aq else aq
            if pk > peak:
                peak = pk
            if pk >= 126:
                sat += 1
            if i < 65536:
                vec.append(complex(iv, qv))
        rms = math.sqrt(sum_p / max(n_s, 1))
        print(f"  ant{a}: dc=({sum_i/max(n_s,1):+.2f},{sum_q/max(n_s,1):+.2f}) "
              f"rms={rms:.2f} peak={peak} sat={sat*100.0/max(n_s,1):.2f}%")
        if rms > best_rms:
            best_rms = rms
            best_ant = a
            best_vec = vec

    r25 = _stf_autocorr_ratio(best_vec[:12000], 25)
    r12 = _stf_autocorr_ratio(best_vec[:12000], 12)
    bw99, flat = _estimate_psd_bw(best_vec)
    qbpsk_ratio = _qbpsk_check(best_vec)
    cls = "HT-MF 52-tone (ht10)" if qbpsk_ratio > 1.5 else "Legacy 802.11a 48-tone (11a10)"
    print(f"  best_ant={best_ant} | bw99={bw99:.2f} MHz | flatness={flat:.3f}")
    print(f"  STF_autocorr: lag25(10MHz)={r25:.3f} lag12(20MHz)={r12:.3f}")
    print(f"  HT-SIG Q-BPSK Im/Re ratio={qbpsk_ratio:.2f} => {cls}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--synth", action="store_true")
    ap.add_argument("--inspect", type=str, default="")
    ap.add_argument("--flc", type=str, default="-",
                    help="FLC2 capture for payloads, or '-' for synthetic bytes")
    ap.add_argument("--packet-bytes", type=int, default=1280,
                    help="Synthetic payload size when --flc is '-'")
    ap.add_argument("--out", type=str, default="build/synth_ht10.iq")
    ap.add_argument("--frame-map", type=str, default="",
                    help="optional JSON output describing per-packet sample/byte spans")
    ap.add_argument("--bad-fcs-indexes", type=str, default="",
                    help="comma-separated emitted packet indexes whose FCS bytes are intentionally corrupted")
    ap.add_argument("--phy", choices=["ht10", "11a10"], default="ht10")
    ap.add_argument("--snr", type=float, default=22.0)
    ap.add_argument("--cfo-ppm", type=float, default=8.0)
    ap.add_argument("--multipath", type=float, default=0.10)
    ap.add_argument("--duty", type=float, default=0.68)
    ap.add_argument("--max-packets", type=int, default=80)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--mcs", type=int, choices=[1, 2, 3, 4], default=2,
                    help="HT-MF MCS: 1=QPSK 1/2, 2=QPSK 3/4 (default), 3=16-QAM 1/2, 4=16-QAM 3/4")
    ap.add_argument("--ht-flags", type=str, default="",
                    help="comma list of streams (MCS 8 and up), wide (40 MHz), aggregate (A-MPDU), stbc, ldpc, sgi to announce in HT-SIG; the data is not encoded that way")
    ap.add_argument("--amp-scale", type=float, default=36.0,
                    help="signal amplitude scale (default 36.0; ~24 gives best-antenna RMS ~18)")
    ap.add_argument("--ant-gains", type=str, default="0.65,0.80,1.00,0.50",
                    help="4 comma-separated per-antenna signal gains")
    ap.add_argument("--ant-snr-off", type=str, default="-4.0,-1.5,0.0,-6.0",
                    help="4 comma-separated per-antenna SNR offsets (dB)")
    ap.add_argument("--ant-phases-deg", type=str, default="0,0,0,0",
                    help="4 comma-separated per-antenna phase offsets (degrees)")
    ap.add_argument("--mac-sa", type=str, default="",
                    help="override 6-byte source address (e.g. 02:11:22:33:44:55); default Falcon SA")
    ap.add_argument("--pa-compress", type=float, default=0.0,
                    help="memoryless Rapp-like AM-AM + AM-PM PA compression drive (>0 enables)")
    ap.add_argument("--data-gain", type=float, default=1.0,
                    help="gain multiplier applied to DATA OFDM symbols relative to LTF")
    args = ap.parse_args()
    if args.synth:
        cmd_synth(args)
    elif args.inspect:
        cmd_inspect(args)
    else:
        ap.print_help()
        sys.exit(2)


if __name__ == "__main__":
    main()
