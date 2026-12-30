#!/usr/bin/env python3
"""oipc_onboard rejects wifi-channel / width values the Sparrow2 path cannot honour."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import argparse
import signal
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TEST_TIMEOUT = 120
FIQ1_HDR_FMT = "<IHHIIBBBBiQQQQ8s"
FIQ1_MAGIC = 0x31514946
FIQ1_VERSION = 1
FIQ1_HDR_SIZE = 64
FIQ1_RATE_SPARROW2 = 15360000
FIQ1_FMT_IQ8X4 = 4
FIQ1_FLAGS_SYNTH_HT10 = 0x03
ONBOARD_FREQ_MHZ = 5745


def run_expect_fail(bin_path: Path, extra: list[str], says: str = "") -> None:
    base = [
        str(bin_path),
        "--channel-id",
        "00000000",
        "--udp-port",
        "19000",
    ]
    proc = subprocess.run(
        base + extra,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        timeout=30,
    )
    err = proc.stderr.decode(errors="replace")
    if proc.returncode == 2 and says in err:
        return
    raise AssertionError(
        f"expected exit 2 for {' '.join(extra)} got {proc.returncode}: {err.strip()}"
    )


def write_fiq1(path: Path, *, total_samples: int, sample_bytes: bytes) -> None:
    hdr = struct.pack(
        FIQ1_HDR_FMT,
        FIQ1_MAGIC,
        FIQ1_VERSION,
        FIQ1_HDR_SIZE,
        FIQ1_RATE_SPARROW2,
        ONBOARD_FREQ_MHZ,
        4,  # bw_code: 10 MHz
        FIQ1_FMT_IQ8X4,
        0x0F,  # 4-ant capture
        FIQ1_FLAGS_SYNTH_HT10,
        0,  # gain_db
        total_samples,
        0,  # lost_samples
        0,  # paused_samples
        0,  # capture_unix_s
        b"\x00" * 8,
    )
    path.write_bytes(hdr + sample_bytes)


def run_onboard(bin_path: Path, *, wifi_ch: int, iq: Path, port: int, width: int = 10) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(
        [
            str(bin_path),
            "--channel-id",
            "00000000",
            "--wifi-channel",
            str(wifi_ch),
            "--width",
            str(width),
            "--udp-port",
            str(port),
            "--iq-file",
            str(iq),
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        timeout=30,
    )


def main(argv: list[str] | None = None) -> int:
    signal.alarm(TEST_TIMEOUT)
    ap = argparse.ArgumentParser()
    ap.add_argument("onboard_bin", type=Path)
    args = ap.parse_args(argv)

    with tempfile.TemporaryDirectory() as td:
        iq = Path(td) / "empty.fiq1"
        iq_short = Path(td) / "short.fiq1"
        write_fiq1(iq, total_samples=0, sample_bytes=b"")
        # Header is valid but body is shorter than declared, which must fail as a read error.
        write_fiq1(iq_short, total_samples=64, sample_bytes=b"")
        for width in ("5", "0", "21", "40", "80", "20x", ""):
            run_expect_fail(args.onboard_bin, ["--wifi-channel", "149", "--width", width, "--iq-file", str(iq)])
        for ch in ("36", "93", "194", "200"):
            run_expect_fail(args.onboard_bin, ["--wifi-channel", ch, "--width", "10", "--iq-file", str(iq)])
        for antennas in ("0", "2", "3", "44", "1x", ""):
            run_expect_fail(args.onboard_bin, ["--wifi-channel", "149", "--width", "20", "--antennas", antennas, "--iq-file", str(iq)],
                            says="--antennas is 1 or 4")
        # Band-4 in-range channel must be accepted and passed through transport config.
        smoke = run_onboard(args.onboard_bin, wifi_ch=169, iq=iq, port=19001)
        if smoke.returncode != 0:
            err = smoke.stderr.decode(errors="replace")
            raise AssertionError(f"channel 169 should succeed, got {smoke.returncode}: {err.strip()}")
        # 94 is the lowest accepted channel; the help text in mod.json names it.
        lowest = run_onboard(args.onboard_bin, wifi_ch=94, iq=iq, port=19003)
        if lowest.returncode != 0:
            err = lowest.stderr.decode(errors="replace")
            raise AssertionError(f"channel 94 should succeed, got {lowest.returncode}: {err.strip()}")
        smoke_err = smoke.stderr.decode(errors="replace")
        if "ch=169" not in smoke_err:
            raise AssertionError(f"transport stats should report channel 169, got: {smoke_err.strip()}")

        wide = run_onboard(args.onboard_bin, wifi_ch=149, iq=iq, port=19004, width=20)
        wide_err = wide.stderr.decode(errors="replace")
        if wide.returncode != 0 or "bw=5" not in wide_err:
            raise AssertionError(f"width 20 should succeed, got {wide.returncode}: {wide_err.strip()}")

        # A transport read failure must propagate as a nonzero process exit.
        fail = run_onboard(args.onboard_bin, wifi_ch=149, iq=iq_short, port=19002)
        fail_err = fail.stderr.decode(errors="replace")
        if fail.returncode == 0:
            raise AssertionError(f"short FIQ1 stream should fail (stderr: {fail_err.strip()})")
        if "read error" not in fail_err:
            raise AssertionError(f"expected read error diagnostics, got: {fail_err.strip()}")
    print("oipc_onboard_cli_test passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())