#!/usr/bin/env python3
"""One FIQ1 from make_ofdm_vectors through service/onboard OFDM bench (squelch + decode)."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import argparse
import importlib.util
import json
import re
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_TIMEOUT = 300


def _load_ofdm_tool():
    spec = importlib.util.spec_from_file_location("make_ofdm_vectors", ROOT / "tools" / "make_ofdm_vectors.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main(argv: list[str] | None = None) -> int:
    signal.alarm(TEST_TIMEOUT)
    ap = argparse.ArgumentParser()
    ap.add_argument("bench_bin", type=Path)
    ap.add_argument("emit_bin", type=Path)
    ap.add_argument("keygen_bin", type=Path)
    args = ap.parse_args(argv)

    m = _load_ofdm_tool()
    with tempfile.TemporaryDirectory() as td:
        work = Path(td)
        case = work / "case"
        case.mkdir()
        subprocess.check_call([str(args.keygen_bin)], cwd=case)
        payloads = bytes(range(64))
        (case / "payloads.bin").write_bytes(payloads)
        subprocess.check_call(
            [
                str(args.emit_bin),
                "-o",
                str(case / "packets.wfbv"),
                "-K",
                "drone.key",
                "-k",
                "2",
                "-n",
                "5",
                "-i",
                "0",
                "-p",
                "0",
                "--payload-len",
                "64",
                "--payload-count",
                "1",
                "--payload-bin",
                "payloads.bin",
            ],
            cwd=case,
        )
        (case / "meta.json").write_text(
            json.dumps({"k": 2, "n": 5, "link_id": 0, "radio_port": 0, "mcs": 2}) + "\n"
        )
        ofdm_out = work / "ofdm"
        ns = argparse.Namespace(
            seed=11,
            link_id=0,
            radio_port=0,
            mcs=2,
            freq_mhz=5745,
            fmt=m.FIQ1_FMT_IQ8X4,
            snr_db=28.0,
            cfo_hz=0.0,
            amp_scale=36.0,
            lead_gap=640,
            trail_gap=320,
            scrambler_seed=0x5D,
        )
        m.process_wfb_dir(case, ofdm_out, ns)
        index = json.loads((ofdm_out / "index.json").read_text())
        # First wfb data packet frame (skip session-only ordering if both exist).
        frame_id = None
        for fid in index["frames"]:
            meta = json.loads((ofdm_out / fid / "meta.json").read_text())
            if int(meta.get("wfb_packet_type", 0)) == m.WFB_PACKET_DATA:
                frame_id = fid
                break
        if frame_id is None:
            frame_id = index["frames"][0]
        cap = ofdm_out / frame_id / "capture.fiq1"

        out = subprocess.check_output(
            [str(args.bench_bin), str(cap), "--phy", "auto", "--ant", "best", "--threads", "1"],
            stderr=subprocess.STDOUT,
            text=True,
            timeout=TEST_TIMEOUT,
        )
        sys.stdout.write(out)
        m_fcs = re.search(r"fcs_ok=(\d+)", out)
        m_burst = re.search(r"bursts=(\d+)", out)
        fcs_ok = int(m_fcs.group(1)) if m_fcs else 0
        bursts = int(m_burst.group(1)) if m_burst else 0
        if bursts < 1 or fcs_ok < 1:
            raise AssertionError(f"onboard bench: bursts={bursts} fcs_ok={fcs_ok} (need both >= 1)")
    print("oipc_onboard_vector_decode passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())