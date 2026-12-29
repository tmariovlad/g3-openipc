#!/usr/bin/env python3
"""Host tests for tools/make_ofdm_vectors.py (PHY oracle + FIQ1 layout)."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import importlib.util
import json
import math
import signal
import struct
import sys
import zlib
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "make_ofdm_vectors.py"

FIQ1_MAGIC = 0x31514946
FIQ1_HDR_FMT = "<IHHIIBBBBiQQQQ8s"
WRXFWD_SIZE = 17
WFB_PACKET_DATA = 0x1
WFB_PACKET_SESSION = 0x2
WFBV_MAGIC = b"WFBV1\x00"


def _load_tool():
    spec = importlib.util.spec_from_file_location("make_ofdm_vectors", TOOL)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _check_interleaver_inv(m, perm: np.ndarray) -> None:
    if len(set(int(x) for x in perm)) != len(perm):
        raise AssertionError("interleaver destination indices not unique")
    src = [(k ^ (k >> 1)) & 1 for k in range(len(perm))]
    enc = m.interleave_bits(src, perm)
    dec = m.deinterleave_bits(enc, perm)
    if dec != src:
        raise AssertionError("interleaver round-trip failed")


# HT interleaver destination indices worked out from IEEE 802.11 equations (20.3.11.8); not the tool formula.
_INT_48_ANCHORS = {0: 0, 1: 3, 16: 1, 31: 46, 47: 47}
_INT_104_ANCHORS = {0: 0, 1: 8, 13: 1, 52: 4, 103: 103}
_INT_208_ANCHORS = {0: 0, 1: 17, 13: 1, 26: 2, 52: 4, 207: 207}

# Legacy/HT data subcarrier FFT bins (k=-26..26 / -28..28 excluding DC and pilots at ±21, ±7).
_EXPECT_DATA_IDX_48 = [
    38, 39, 40, 41, 42, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 58, 59, 60, 61, 62, 63,
    1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 22, 23, 24, 25, 26,
]
_EXPECT_DATA_IDX_52 = [
    36, 37, 38, 39, 40, 41, 42, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 58, 59, 60, 61, 62, 63,
    1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 22, 23, 24, 25, 26, 27, 28,
]
# IEEE 802.11 L-LTF / HT-LTF frequency chips (Table 17-7 / HT training), indexed by k (- to +), DC omitted.
_EXPECT_LLTF_CHIP = [
    1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, -1, -1,
    1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1,
]
_EXPECT_HTLTF_CHIP = [
    1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1, 1, -1, -1, 1, 1, -1, 1, -1, 1, 1, 1, 1, 1,
    -1, -1, 1, 1, -1, 1, -1, 1, -1, -1, -1, -1, -1, 1, 1, -1, -1, 1, -1, 1, -1, 1, 1, 1, 1, -1, -1,
]
_SQRT2_INV = 1.0 / math.sqrt(2.0)
_EXPECT_QPSK_WAVE = (
    (36, -_SQRT2_INV, -_SQRT2_INV),
    (37, -_SQRT2_INV, _SQRT2_INV),
    (38, _SQRT2_INV, -_SQRT2_INV),
    (39, -_SQRT2_INV, _SQRT2_INV),
)
_SQRT10_INV = 1.0 / math.sqrt(10.0)
_EXPECT_16QAM_WAVE = (
    (37, -_SQRT10_INV, 3.0 * _SQRT10_INV),
    (40, -3.0 * _SQRT10_INV, 3.0 * _SQRT10_INV),
    (42, _SQRT10_INV, -3.0 * _SQRT10_INV),
)


def _iq8_to_complex(body: bytes) -> np.ndarray:
    raw = np.frombuffer(body, dtype=np.uint8).astype(np.int8).astype(np.float64)
    return raw[0::2] + 1j * raw[1::2]


def _downsample_linear(sig: np.ndarray, fs_in: int, fs_out: int) -> np.ndarray:
    n_out = int(round(len(sig) * fs_out / float(fs_in)))
    x = np.arange(len(sig), dtype=np.float64)
    pos = np.arange(n_out, dtype=np.float64) * (fs_in / float(fs_out))
    re = np.interp(pos, x, sig.real)
    im = np.interp(pos, x, sig.imag)
    return re + 1j * im


def test_phy_tables(m) -> None:
    _check_interleaver_inv(m, m.INT_48)
    _check_interleaver_inv(m, m.INT_96)
    _check_interleaver_inv(m, m.INT_104)
    _check_interleaver_inv(m, m.INT_208)
    for k, v in _INT_48_ANCHORS.items():
        assert int(m.INT_48[k]) == v, f"INT_48[{k}]"
    for k, v in _INT_104_ANCHORS.items():
        assert int(m.INT_104[k]) == v, f"INT_104[{k}]"
    for k, v in _INT_208_ANCHORS.items():
        assert int(m.INT_208[k]) == v, f"INT_208[{k}]"
    assert list(int(x) for x in m.DATA_IDX_48) == _EXPECT_DATA_IDX_48
    assert list(int(x) for x in m.DATA_IDX_52) == _EXPECT_DATA_IDX_52

    def _ltf_chip_table(freq: np.ndarray, k_lo: int, k_hi: int, expect: list[int]) -> None:
        ks = [k for k in range(k_lo, k_hi + 1) if k != 0]
        got = [int(freq[m._fft_bin(k)]) for k in ks]
        assert got == expect, "LTF chip sequence mismatch"

    _ltf_chip_table(m.LLTF_FREQ, -26, 26, _EXPECT_LLTF_CHIP)
    _ltf_chip_table(m.HTLTF_FREQ, -28, 28, _EXPECT_HTLTF_CHIP)
    sq10 = 1.0 / math.sqrt(10.0)
    for bits, re, im in (
        ((0, 0, 0, 0), -3 * sq10, -3 * sq10),
        ((1, 1, 1, 1), sq10, sq10),
        ((0, 0, 1, 0), -3 * sq10, 3 * sq10),
        ((0, 1, 1, 0), -sq10, 3 * sq10),
        ((1, 1, 0, 0), sq10, -3 * sq10),
    ):
        pt = next(c for c, b in m._CONSTELLATION_16QAM if b == bits)
        assert abs(pt.real - re) < 1e-9 and abs(pt.imag - im) < 1e-9
    assert list(int(x) for x in m.PILOT_IDX) == [43, 57, 7, 21]
    assert m.PILOT_POL[:16] == [1, 1, 1, 1, -1, -1, -1, 1, -1, -1, -1, -1, 1, 1, -1, 1]
    assert np.array_equal(
        m.HT_PSI,
        np.array([[1, 1, 1, -1], [1, 1, -1, 1], [1, -1, 1, 1], [-1, 1, 1, 1]], dtype=np.int8),
    )
    assert m.scramble_bits([0] * 32, seed=0x5D) == [
        0, 1, 1, 0, 1, 1, 0, 0, 0, 0, 0, 1, 1, 0, 0, 1,
        1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 0, 0, 1, 1, 1, 1,
    ]
    # Impulse response for K=7 convolutional encoder with generators 0x6d / 0x4f.
    assert m.bcc_encode_r12([1] + [0] * 6) == [1, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 1]
    assert m.puncture_r34([1, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 1]) == [1, 1, 0, 1, 1, 1, 0, 0]
    assert m.crc32_ieee80211(b"123456789") == 0xCBF43926


def test_wfb_mac(m) -> None:
    hdr = m.build_wfb_mac_header(m.channel_id(0xAABBCC, 0x3D), seq_num=0x20)
    assert hdr[0] == 0x08 and hdr[1] == 0x01
    assert hdr[4:10] == m.BCAST_DA
    assert hdr[10:12] == m.WB_PREFIX
    cid = struct.unpack(">I", hdr[12:16])[0]
    assert cid == m.channel_id(0xAABBCC, 0x3D)
    assert hdr[18:22] == hdr[12:16]
    assert hdr[22] == 0x20 and hdr[23] == 0x00
    hdr2 = m.build_wfb_mac_header(m.channel_id(0xAABBCC, 0x3D), seq_num=0x30)
    assert hdr2[22] == 0x30 and hdr2[23] == 0x00
    body = hdr + b"payload"
    psdu = m.build_psdu(b"payload", m.channel_id(0xAABBCC, 0x3D), seq_num=0x20)
    assert psdu[:-4] == body
    fcs = struct.unpack("<I", psdu[-4:])[0]
    assert fcs == m.crc32_ieee80211(psdu[:-4])
    assert fcs == (zlib.crc32(psdu[:-4]) & 0xFFFFFFFF)


def test_waveform_oracle(m) -> None:
    air = bytes([0x02, 0x55] * 20)
    psdu = m.build_psdu(air, m.channel_id(0xA1, 0x0B), seq_num=4)
    lstf, lltf = m.build_lstf_lltf()
    assert len(lstf) == m.LSTF_LEN and len(lltf) == m.LLTF_LEN
    # IEEE 802.11 time-domain anchors (not repetition-only checks).
    assert abs(lstf[0].real - 0.0459985) < 1e-5 and abs(lstf[0].imag - 0.0459985) < 1e-5
    assert abs(lstf[1].real - (-0.1324437)) < 1e-5
    assert abs(lltf[0].real - (-0.15625)) < 1e-6 and abs(lltf[0].imag) < 1e-12
    assert abs(lltf[32].real - 0.15625) < 1e-6
    assert abs(lltf[33].real - (-0.00512125)) < 1e-5 and abs(lltf[33].imag - (-0.12032513)) < 1e-5
    assert abs(lltf[96].real - 0.15625) < 1e-6
    for i in range(1, 10):
        assert np.allclose(lstf[0:16], lstf[i * 16 : (i + 1) * 16], atol=1e-10)
    assert np.allclose(lltf[32:96], lltf[96:160], atol=1e-10)
    sig_qpsk = m.modulate_ht10_psdu(psdu, 2, scrambler_seed=0x5D)
    h_ht = m._channel_from_htltf(sig_qpsk)
    y0 = m._equalize_symbol(sig_qpsk[m._preamble_data_start() : m._preamble_data_start() + m.OFDM_SYM_SAMPLES], h_ht)
    for fft_bin, re_e, im_e in _EXPECT_QPSK_WAVE:
        z = y0[fft_bin]
        assert abs(z.real - re_e) < 1e-5 and abs(z.imag - im_e) < 1e-5
    sig_16qam = m.modulate_ht10_psdu(psdu, 3, scrambler_seed=0x5D)
    h16 = m._channel_from_htltf(sig_16qam)
    y16_0 = m._equalize_symbol(
        sig_16qam[m._preamble_data_start() : m._preamble_data_start() + m.OFDM_SYM_SAMPLES],
        h16,
    )
    for fft_bin, re_e, im_e in _EXPECT_16QAM_WAVE:
        z = y16_0[fft_bin]
        assert abs(z.real - re_e) < 1e-5 and abs(z.imag - im_e) < 1e-5
    base = m.LSTF_LEN + m.LLTF_LEN
    h_ll = m._channel_from_lltf(sig_qpsk)
    for sym_n in (1, 2):
        y = m._equalize_symbol(sig_qpsk[base + sym_n * m.OFDM_SYM_SAMPLES : base + (sym_n + 1) * m.OFDM_SYM_SAMPLES], h_ll)
        for idx in m.DATA_IDX_48:
            assert abs(y[idx].real) < 0.05 * (abs(y[idx].imag) + 1.0), f"HT-SIG sym{sym_n} bin{idx} not on imag axis"

    for mcs in (1, 2, 3, 4):
        sig = m.modulate_ht10_psdu(psdu, mcs, scrambler_seed=0x5D)
        assert len(sig) == m.LSTF_LEN + m.LLTF_LEN + (5 + math.ceil((16 + len(psdu) * 8 + 6) / m.HT_NDBPS[mcs])) * m.OFDM_SYM_SAMPLES
        rms = float(np.sqrt(np.mean(sig.real**2 + sig.imag**2)))
        assert rms > 0.05, f"MCS{mcs} RMS too small"
        if m.reference_demod_ht10_psdu(sig, mcs, 0x5D) != psdu:
            raise AssertionError(f"MCS{mcs} oracle demod failed")
    large_psdu = m.build_psdu(bytes(1100), m.channel_id(0xA1, 0x0B), 0)
    assert len(large_psdu) >= 1024
    large_sig = m.modulate_ht10_psdu(large_psdu, 2, scrambler_seed=0x5D)
    if m.reference_demod_ht10_psdu(large_sig, 2, 0x5D) != large_psdu:
        raise AssertionError("large PSDU oracle demod failed")
    rate, _ = m._decode_lsig_fields(
        m._equalize_symbol(
            sig[m.LSTF_LEN + m.LLTF_LEN : m.LSTF_LEN + m.LLTF_LEN + m.OFDM_SYM_SAMPLES],
            m._channel_from_lltf(sig),
        )
    )
    assert rate == m.LSIG_RATE_6MBPS
    iq, _, _, _ = m.synthesize_capture(
        psdu,
        2,
        scrambler_seed=0x5D,
        snr_db=None,
        cfo_hz=0.0,
        amp_scale=100.0,
        fmt=m.FIQ1_FMT_IQ8,
        lead_gap=0,
        trail_gap=0,
        rng=np.random.default_rng(0),
    )
    raw = np.frombuffer(iq, dtype=np.uint8).astype(np.int8)
    iq_rms = float(np.sqrt(np.mean(raw.astype(np.float64) ** 2)))
    assert iq_rms > 5.0, "int8 IQ RMS too small after upsample (signal level)"
    assert float(np.max(np.abs(raw))) > 20.0


def test_resampler_timing(m) -> None:
    for n_in in (0, 10, 37):
        sig = np.zeros(256, dtype=np.complex128)
        sig[n_in] = 1.0
        out = m.resample_10_to_1536(sig)
        peak = int(np.argmax(np.abs(out)))
        expect = int(round(n_in * m.RESAMPLE_UP / float(m.RESAMPLE_DOWN)))
        assert abs(peak - expect) <= 1, f"impulse@{n_in} peak {peak} vs {expect}"


def write_minimal_wfb_case(case_dir: Path) -> None:
    case_dir.mkdir(parents=True)
    air_body = bytes(range(2, 82))
    wrxfwd = bytes(
        [
            0,
            0xFF,
            0xFF,
            0xFF,
            0xFF,
            206,
            206,
            206,
            206,
            166,
            166,
            166,
            166,
            0x16,
            0x6D,
            2,
            4,
        ]
    )
    pkt = wrxfwd + bytes([WFB_PACKET_DATA]) + air_body
    magic = WFBV_MAGIC
    rec = struct.pack(">I", len(pkt)) + pkt
    session_air = bytes([WFB_PACKET_SESSION]) + bytes(range(40, 72))
    sess_pkt = wrxfwd + session_air
    rec2 = struct.pack(">I", len(sess_pkt)) + sess_pkt
    truncated = struct.pack(">I", 99) + b"\x00\x01"
    (case_dir / "packets.wfbv").write_bytes(magic + rec + rec2 + truncated)
    (case_dir / "meta.json").write_text(
        json.dumps(
            {
                "k": 1,
                "n": 1,
                "epoch": 0,
                "link_id": 0,
                "radio_port": 0,
                "mcs": 3,
                "wlan_label": "test",
            },
            indent=2,
        )
        + "\n"
    )
    (case_dir.parent / "index.json").write_text(
        json.dumps({"cases": [case_dir.name]}, indent=2) + "\n"
    )


def test_fiq1_capture(m, tmp: Path) -> None:
    wfb_root = tmp / "wfb"
    case = wfb_root / "mini"
    write_minimal_wfb_case(case)
    out = tmp / "ofdm"
    m.process_wfb_dir(
        wfb_root,
        out,
        argparse_namespace(
            mcs=4,
            link_id=0,
            radio_port=0,
            freq_mhz=5745,
            fmt=m.FIQ1_FMT_IQ8,
            snr_db=None,
            cfo_hz=0.0,
            amp_scale=100.0,
            scrambler_seed=0x5D,
            seed=1,
            lead_gap=320,
            trail_gap=160,
        ),
    )
    index = json.loads((out / "index.json").read_text())
    assert len(index["frames"]) == 2, "expected data + session FIQ1 frames"
    assert any(x.get("reason") == "declared_length_exceeds_file" for x in index.get("skipped_packets", []))
    fm_by_type = {}
    for fid in index["frames"]:
        meta = json.loads((out / fid / "meta.json").read_text())
        fm_by_type[meta["wfb_packet_type"]] = meta
    assert fm_by_type[WFB_PACKET_DATA]["mcs"] == 3
    assert fm_by_type[WFB_PACKET_SESSION]["mcs"] == 3
    for fid in index["frames"]:
        frame_dir = out / fid
        raw = (frame_dir / "capture.fiq1").read_bytes()
        hdr = struct.unpack(FIQ1_HDR_FMT, raw[:64])
        assert hdr[0] == FIQ1_MAGIC
        assert hdr[3] == 15_360_000
        assert hdr[5] == 4
        assert hdr[6] == m.FIQ1_FMT_IQ8
        total = hdr[10]
        body = raw[64:]
        assert len(body) == total * 2
        iq = _iq8_to_complex(body)
        assert float(np.max(np.abs(np.frombuffer(body, dtype=np.uint8).astype(np.int8)))) > 20.0
        fmeta = json.loads((frame_dir / "meta.json").read_text())
        if fmeta["wfb_packet_type"] == WFB_PACKET_DATA:
            air = bytes([WFB_PACKET_DATA]) + bytes(range(2, 82))
        else:
            air = bytes([WFB_PACKET_SESSION]) + bytes(range(40, 72))
        seq_ctrl = int(fmeta["packet_index"]) * 16
        psdu = m.build_psdu(air, m.channel_id(0, 0), seq_ctrl)
        assert fmeta["psdu_len"] == len(psdu)
        assert fmeta["air_payload_len"] == len(air)
        n10 = m.LSTF_LEN + m.LLTF_LEN + (5 + math.ceil((16 + len(psdu) * 8 + 6) / m.HT_NDBPS[fmeta["mcs"]])) * m.OFDM_SYM_SAMPLES
        n15_expect = int(round(n10 * (m.RATE_IN / float(m.RATE_10M))))
        assert abs((fmeta["end_sample"] - fmeta["start_sample"]) - n15_expect) <= 1
        pkt15 = iq[fmeta["start_sample"] : fmeta["end_sample"]]
        pkt10 = _downsample_linear(pkt15, m.RATE_IN, m.RATE_10M)
        rec_psdu = m.reference_demod_ht10_psdu(pkt10, fmeta["mcs"], fmeta["scrambler_seed"])
        assert rec_psdu == psdu
        rec_seq = rec_psdu[22] | (rec_psdu[23] << 8)
        assert rec_seq == seq_ctrl


def test_capture_options(m, tmp: Path) -> None:
    air = bytes([0x02, 0x55] * 24)
    psdu = m.build_psdu(air, m.channel_id(0x12, 0x34), 0)
    rng0 = np.random.default_rng(7)
    iq0, total0, p0, p1 = m.synthesize_capture(
        psdu,
        2,
        scrambler_seed=0x5D,
        snr_db=None,
        cfo_hz=0.0,
        amp_scale=60.0,
        fmt=m.FIQ1_FMT_IQ8,
        lead_gap=96,
        trail_gap=64,
        rng=rng0,
    )
    rng1 = np.random.default_rng(7)
    cfo_hz = 2500.0
    iq1, total1, c0, c1 = m.synthesize_capture(
        psdu,
        2,
        scrambler_seed=0x5D,
        snr_db=None,
        cfo_hz=cfo_hz,
        amp_scale=60.0,
        fmt=m.FIQ1_FMT_IQ8,
        lead_gap=96,
        trail_gap=64,
        rng=rng1,
    )
    assert total0 == total1 and p0 == c0 and p1 == c1
    s0 = _iq8_to_complex(iq0)[p0:p1]
    s1 = _iq8_to_complex(iq1)[c0:c1]
    delta = s1 * np.conj(s0)
    ph = np.unwrap(np.angle(delta))
    slope, _ = np.polyfit(np.arange(len(ph), dtype=np.float64), ph, 1)
    cfo_est = float(slope * m.RATE_IN / (2.0 * math.pi))
    assert abs(cfo_est - cfo_hz) < 150.0

    iq4, total4, q0, q1 = m.synthesize_capture(
        psdu,
        2,
        scrambler_seed=0x5D,
        snr_db=10.0,
        cfo_hz=0.0,
        amp_scale=60.0,
        fmt=m.FIQ1_FMT_IQ8X4,
        lead_gap=80,
        trail_gap=80,
        rng=np.random.default_rng(9),
    )
    raw4 = np.frombuffer(iq4, dtype=np.uint8).astype(np.int8).reshape(total4, 4, 2).astype(np.float64)
    assert raw4.shape[0] == total4
    assert np.std(raw4[:q0]) > 0.1
    pkt_i = raw4[q0:q1, :, 0]
    pkt_q = raw4[q0:q1, :, 1]
    assert np.std(pkt_i[:, 0] - pkt_i[:, 1]) > 0.2
    assert np.std(pkt_q[:, 2] - pkt_q[:, 3]) > 0.2

    # Exercise process_wfb_dir option plumbing for --fmt 4, --snr-db and --cfo-hz.
    wfb_root = tmp / "wfb4"
    case = wfb_root / "mini"
    write_minimal_wfb_case(case)
    out = tmp / "ofdm4"
    m.process_wfb_dir(
        wfb_root,
        out,
        argparse_namespace(
            mcs=2,
            link_id=0,
            radio_port=0,
            freq_mhz=5745,
            fmt=m.FIQ1_FMT_IQ8X4,
            snr_db=10.0,
            cfo_hz=2000.0,
            amp_scale=70.0,
            scrambler_seed=0x5D,
            seed=3,
            lead_gap=64,
            trail_gap=64,
        ),
    )
    idx = json.loads((out / "index.json").read_text())
    frame = out / idx["frames"][0] / "capture.fiq1"
    raw = frame.read_bytes()
    hdr = struct.unpack(FIQ1_HDR_FMT, raw[:64])
    assert hdr[6] == m.FIQ1_FMT_IQ8X4
    assert hdr[7] == 0x0F
    assert len(raw) == 64 + hdr[10] * 8


class argparse_namespace:
    def __init__(self, **kw):
        self.__dict__.update(kw)


def _install_test_timeout(seconds: int = 300) -> None:
    def _on_alarm(_signum, _frame) -> None:
        raise TimeoutError(f"ofdm_vector_check exceeded {seconds}s")

    signal.signal(signal.SIGALRM, _on_alarm)
    signal.alarm(seconds)


def main(argv: list[str]) -> int:
    _install_test_timeout()
    m = _load_tool()
    test_phy_tables(m)
    test_wfb_mac(m)
    test_waveform_oracle(m)
    test_resampler_timing(m)
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        test_fiq1_capture(m, Path(td))
        test_capture_options(m, Path(td))
    print("ofdm_vector_check passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))