#!/usr/bin/env python3
# Compile C binaries declared in mod.json; oracle for check_build.sh. SPDX-License-Identifier: AGPL-3.0-or-later
import json
import os
import re
import signal
import subprocess
import sys


def main() -> int:
    signal.alarm(300)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    mod_path = os.path.join(root, "mod.json")
    mod = json.load(open(mod_path))
    bins = mod["build"]["bins"]
    fetch = mod.get("build", {}).get("fetch", {})

    assert mod["id"] == "openipc" and mod["schema"] == 3

    desc = mod.get("description", "")
    assert "onboard" in desc.lower() and "not" in desc.lower(), (
        "description must state onboard path is not available yet"
    )

    for name in ("devourer", "libusb"):
        ent = fetch.get(name)
        assert ent and re.fullmatch(r"[0-9a-f]{40}", ent.get("commit", "")), name

    assert "oipc_onboard" not in bins, "oipc_onboard only when service/oipc_onboard.c exists"
    assert "oipc_usb" not in bins, (
        "oipc_usb must stay out of build.bins until tinkerglass supports C++/fetch (see docs/device-build.md)"
    )

    if "oipc_usb" in bins:
        for src in bins["oipc_usb"]["src"]:
            if "*" in src:
                continue
            assert src.startswith("usb/"), f"oipc_usb source must live under usb/: {src}"

    wf = os.path.join(root, ".github/workflows/ci.yml")
    if os.path.isfile(wf):
        text = open(wf).read()
        assert "uses: tinkerglass-org/tinkerglass/.github/workflows/mod-build.yaml" in text
        assert not re.search(r"^\s+release:\s*$", text, re.M), "do not add a publishing release job"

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

    work = subprocess.check_output(["mktemp", "-d"], text=True).strip()
    try:
        stub = os.path.join(root, "test/mod_build_link_stub.c")
        assert os.path.isfile(stub)

        for name, unit in bins.items():
            if unit.get("language") in ("cxx", "c++"):
                continue
            srcs = [s for s in unit["src"] if "*" not in s]
            for src in srcs:
                assert os.path.isfile(os.path.join(root, src)), src

            includes = unit.get("include") or []
            cflags = list(unit.get("cflags") or [])
            libs = list(unit.get("libs") or [])
            extra_srcs: list[str] = []
            defines: list[str] = []

            if name == "oipc_session":
                defines.append("-DOIPC_SESSION_TEST_BUILD")
                extra_srcs.append(stub)
            elif name == "oipc_view":
                defines.append("-DOIPC_VIEW_TEST")
                extra_srcs.append(stub)

            out = os.path.join(work, name)
            cmd = [
                "cc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                *defines,
            ]
            for inc in includes:
                cmd += ["-I", os.path.join(root, inc)]
            cmd += cflags
            cmd += [os.path.join(root, s) for s in srcs]
            cmd += extra_srcs
            cmd += ["-o", out]
            for lib in libs:
                cmd += [f"-l{lib}"]
            if name == "oipc_rx":
                cmd.append("-lrt")

            link = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
            if link.returncode != 0:
                sys.stderr.write(f"link {name} failed:\n{link.stderr}\n")
                return link.returncode

            elf_chk = subprocess.run(
                ["bash", "tools/check_build.sh", "--host", out],
                cwd=root,
                capture_output=True,
                text=True,
            )
            if elf_chk.returncode != 0:
                sys.stderr.write(elf_chk.stdout)
                sys.stderr.write(elf_chk.stderr)
                return elf_chk.returncode

        assert set(bins) >= {"openipc_info", "oipc_session", "oipc_rx", "oipc_view"}
        for must in ("service/oipc_crypto.c", "service/panel_out.c"):
            rx_view = bins["oipc_rx"]["src"] + bins["oipc_view"]["src"]
            assert must in rx_view, f"{must} must stay listed in mod.json"

        return 0
    finally:
        subprocess.run(["rm", "-rf", work], check=False)


if __name__ == "__main__":
    raise SystemExit(main())