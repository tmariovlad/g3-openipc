#!/usr/bin/env python3
"""oipc_onboard rejects wifi-channel / width values the Sparrow2 path cannot honour."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import argparse
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

TEST_TIMEOUT = 120


def run_expect_fail(bin_path: Path, extra: list[str]) -> None:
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
    if proc.returncode == 2:
        return
    err = proc.stderr.decode(errors="replace")
    raise AssertionError(
        f"expected exit 2 for {' '.join(extra)} got {proc.returncode}: {err.strip()}"
    )


def main(argv: list[str] | None = None) -> int:
    signal.alarm(TEST_TIMEOUT)
    ap = argparse.ArgumentParser()
    ap.add_argument("onboard_bin", type=Path)
    args = ap.parse_args(argv)

    with tempfile.NamedTemporaryFile(suffix=".fiq1") as tf:
        iq = Path(tf.name)
        iq.write_bytes(b"\x00" * 128)
        ok_ch = [
            "--wifi-channel",
            "149",
            "--width",
            "10",
            "--iq-file",
            str(iq),
        ]
        for width in ("20", "40"):
            run_expect_fail(args.onboard_bin, ["--wifi-channel", "149", "--width", width, "--iq-file", str(iq)])
        for ch in ("36", "200"):
            run_expect_fail(args.onboard_bin, ["--wifi-channel", ch, "--width", "10", "--iq-file", str(iq)])
        # Band-4 in-range channel must not be rejected (smoke: exits before hang).
        smoke = subprocess.run(
            [
                str(args.onboard_bin),
                "--channel-id",
                "00000000",
                "--wifi-channel",
                "169",
                "--width",
                "10",
                "--udp-port",
                "19001",
                "--iq-file",
                str(iq),
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            timeout=30,
        )
        if smoke.returncode == 2:
            err = smoke.stderr.decode(errors="replace")
            raise AssertionError(f"channel 169 should be accepted: {err.strip()}")
    print("oipc_onboard_cli_test passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())