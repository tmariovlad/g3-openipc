#!/usr/bin/env python3
# Manifest and check_build.sh oracle for lane-o-build. SPDX-License-Identifier: AGPL-3.0-or-later
import json
import os
import re
import signal
import subprocess
import sys


def main() -> int:
    signal.alarm(120)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    mod = json.load(open(os.path.join(root, "mod.json")))
    bins = mod["build"]["bins"]

    assert mod["id"] == "openipc" and mod["schema"] == 3
    for name in ("oipc_session", "oipc_rx", "oipc_view", "oipc_usb", "openipc_info"):
        assert name in bins, name

    rx = bins["oipc_rx"]["src"]
    assert "service/oipc_rx.c" in rx
    assert "third_party/wfb-ng/src/zfex.c" in rx
    assert "third_party/tweetnacl/tweetnacl.c" in rx

    view = bins["oipc_view"]["src"]
    assert "service/oipc_view.c" in view
    assert "service/video_out.c" in view
    assert bins["oipc_view"].get("libs") == ["dl", "m"]

    usb = bins["oipc_usb"]
    assert usb.get("language") == "cxx"
    assert "usb/oipc_usb.cpp" in usb["src"]
    assert "usb/oipc_usb_devourer.cpp" in usb["src"]
    assert "oipc_onboard" not in bins

    fetch = mod["build"]["fetch"]
    assert fetch["devourer"]["commit"] == "8bb97044b9d59fd167ec3f3cd0c84fd76f72b816"
    assert fetch["libusb"]["commit"] == "d52e355daa09f17ce64819122cb067b8a2ee0d4b"

    wf = os.path.join(root, ".github/workflows/ci.yml")
    if os.path.isfile(wf):
        text = open(wf).read()
        assert "uses: tinkerglass-org/tinkerglass/.github/workflows/mod-build.yaml" in text
        assert not re.search(r"^\s+release:\s*$", text, re.M)

    proc = subprocess.run(
        ["bash", "tools/check_build.sh", "--manifest"],
        cwd=root,
        check=False,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        return proc.returncode

    assert "manifest ok" in proc.stdout
    return 0


if __name__ == "__main__":
    raise SystemExit(main())