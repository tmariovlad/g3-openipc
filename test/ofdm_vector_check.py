#!/usr/bin/env python3
"""Host tests for tools/make_ofdm_vectors.py (PHY oracle + FIQ1 layout)."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import importlib.util
import json
import struct
import sys
import math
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


def test_phy_tables(m) -> None:
    _check_interleaver_inv(m, m.INT_48)
    _check_interleaver_inv(m, m.INT_96)
    _check_interleaver_inv(m, m.INT_104)
    _check_interleaver_inv(m, m.INT_208)
    assert m.INT_208[0] == 0 and m.INT_208[1] == 17 and m.INT_208[13] == 1
    assert list(m.PILOT_IDX) == list(m._pilot_bins())
    enc = m.bcc_encode_r12([1, 0, 1, 1, 0, 0, 1])
    assert len(enc) == 14
    assert m.crc32_ieee80211(b"123456789") == 0xCBF43926


def test_wfb_mac(m) -> None:
    hdr = m.build_wfb_mac_header(m.channel_id(0xAABBCC, 0x3D), seq_num=0x20)
    assert hdr[0] == 0x08 and hdr[1] == 0x01
    assert hdr[4:10] == m.BCAST_DA
    assert hdr[10:12] == m.WB_PREFIX
    cid = struct.unpack(">I", hdr[12:16])[0]
    assert cid == m.channel_id(0xAABBCC, 0x3D)
    assert hdr[18:22] == hdr[12:16]
    body = hdr + b"payload"
    psdu = body + struct.pack("<I", m.crc32_ieee80211(body))
    assert m.crc32_ieee80211(psdu[:-4]) == struct.unpack("<I", psdu[-4:])[0]


def test_waveform_oracle(m) -> None:
    air = bytes([0x02, 0x55] * 20)
    psdu = m.build_psdu(air, m.channel_id(0xA1, 0x0B), seq_num=4)
    for mcs in (1, 2, 3, 4):
        sig = m.modulate_ht10_psdu(psdu, mcs, scrambler_seed=0x5D)
        assert len(sig) == m.LSTF_LEN + m.LLTF_LEN + (5 + math.ceil((16 + len(psdu) * 8 + 6) / m.HT_NDBPS[mcs])) * m.OFDM_SYM_SAMPLES
        rms = float(np.sqrt(np.mean(sig.real**2 + sig.imag**2)))
        assert rms > 0.05, f"MCS{mcs} RMS too small"
        if m.reference_demod_ht10_psdu(sig, mcs, 0x5D) != psdu:
            raise AssertionError(f"MCS{mcs} oracle demod failed")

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
    (case_dir / "packets.wfbv").write_bytes(magic + rec + rec2)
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
    fm_by_type = {}
    for fid in index["frames"]:
        meta = json.loads((out / fid / "meta.json").read_text())
        fm_by_type[meta["wfb_packet_type"]] = meta
    assert fm_by_type[WFB_PACKET_DATA]["mcs"] == 3
    assert fm_by_type[WFB_PACKET_SESSION]["mcs"] == 3
    frame_dir = out / index["frames"][0]
    raw = (frame_dir / "capture.fiq1").read_bytes()
    hdr = struct.unpack(FIQ1_HDR_FMT, raw[:64])
    assert hdr[0] == FIQ1_MAGIC
    assert hdr[3] == 15_360_000
    assert hdr[5] == 4
    assert hdr[6] == m.FIQ1_FMT_IQ8
    total = hdr[10]
    body = raw[64:]
    assert len(body) == total * 2
    iq = np.frombuffer(body, dtype=np.uint8).astype(np.int8)
    assert float(np.max(np.abs(iq))) > 20.0
    fmeta = json.loads((frame_dir / "meta.json").read_text())
    air = bytes([WFB_PACKET_DATA]) + bytes(range(2, 82))
    psdu = m.build_psdu(air, m.channel_id(0, 0), 0)
    assert fmeta["psdu_len"] == len(psdu)
    assert fmeta["air_payload_len"] == len(air)


class argparse_namespace:
    def __init__(self, **kw):
        self.__dict__.update(kw)


def main(argv: list[str]) -> int:
    m = _load_tool()
    test_phy_tables(m)
    test_wfb_mac(m)
    test_waveform_oracle(m)
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        test_fiq1_capture(m, Path(td))
    print("ofdm_vector_check passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))