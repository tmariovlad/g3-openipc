#!/usr/bin/env python3
# Compile C binaries declared in mod.json; oracle for check_build.sh. SPDX-License-Identifier: AGPL-3.0-or-later
import json
import os
import platform
import re
import signal
import subprocess
import sys

HOST_IS_ARM = platform.machine() == "aarch64"


def main() -> int:
    signal.alarm(300)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    mod_path = os.path.join(root, "mod.json")
    mod = json.load(open(mod_path))
    bins = mod["build"]["bins"]
    fetch = mod.get("build", {}).get("fetch", {})

    assert mod["id"] == "openipc" and mod["schema"] == 3

    desc = mod.get("description", "")
    assert re.search(
        r"onboard radio program \(oipc_onboard, service/onboard/\) is compiled for the goggles but has never run on them",
        desc,
        re.I,
    ), "description must state that oipc_onboard has never run on goggles"

    for name in ("devourer", "libusb"):
        ent = fetch.get(name)
        assert ent and re.fullmatch(r"[0-9a-f]{40}", ent.get("commit", "")), name

    assert "oipc_onboard" in bins, "oipc_onboard is the default source: it must be built"
    onb = bins["oipc_onboard"]
    on_disk = sorted("service/onboard/" + f for f in os.listdir(os.path.join(root, "service/onboard"))
                     if f.endswith(".c") and f != "ofdm_bench_main.c")
    assert on_disk == sorted(x for x in onb["src"] if x.startswith("service/onboard/")), "a source of service/onboard/ is not built"
    assert "oipc_usb" not in bins, (
        "oipc_usb must stay out of build.bins until tinkerglass supports C++/fetch (see docs/device-build.md)"
    )

    for rel in ("usb/oipc_usb.cpp", "usb/oipc_usb_devourer.cpp"):
        assert os.path.isfile(os.path.join(root, rel)), (
            f"{rel} must exist while oipc_usb is undeclared in build.bins"
        )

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
    for image in ("openipc_radio_hook.bin", "openipc_radio_cp.bin"):
        assert image in proc.stdout, f"check_build.sh does not look at build.images: {image}"

    work = subprocess.check_output(["mktemp", "-d"], text=True).strip()
    try:
        for name, unit in bins.items():
            if unit.get("language") in ("cxx", "c++"):
                continue
            srcs = [s for s in unit["src"] if "*" not in s]
            for src in srcs:
                assert os.path.isfile(os.path.join(root, src)), src

            includes = unit.get("include") or []
            # the goggles' CPU level means nothing to another host's compiler
            cflags = [f for f in unit.get("cflags") or [] if HOST_IS_ARM or not f.startswith("-march=armv8")]
            libs = list(unit.get("libs") or [])

            out = os.path.join(work, name)
            third_party_srcs = [s for s in srcs if s.startswith("third_party/")]
            project_srcs = [s for s in srcs if s not in third_party_srcs]

            include_flags = []
            for inc in includes:
                include_flags += ["-I", os.path.join(root, inc)]

            objects = []
            for idx, src in enumerate(project_srcs):
                obj = os.path.join(work, f"{name}.project.{idx}.o")
                cmd = ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror"]
                cmd += include_flags + cflags + ["-c", os.path.join(root, src), "-o", obj]
                cc = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
                if cc.returncode != 0:
                    sys.stderr.write(f"compile {name} project source {src} failed:\n{cc.stderr}\n")
                    return cc.returncode
                objects.append(obj)

            for idx, src in enumerate(third_party_srcs):
                obj = os.path.join(work, f"{name}.third_party.{idx}.o")
                cmd = ["cc", "-std=c11", "-Wall", "-Wextra"]
                cmd += include_flags + cflags + ["-Wno-error", "-c", os.path.join(root, src), "-o", obj]
                cc = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
                if cc.returncode != 0:
                    sys.stderr.write(f"compile {name} third_party source {src} failed:\n{cc.stderr}\n")
                    return cc.returncode
                objects.append(obj)

            cmd = ["cc"] + objects + ["-o", out]
            for lib in libs:
                cmd += [f"-l{lib}"]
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

        assert set(bins) >= {"openipc_info", "oipc_session", "oipc_onboard", "oipc_rx", "oipc_view", "oipc_play"}
        for must in ("service/oipc_crypto.c", "service/panel_out.c"):
            rx_view = bins["oipc_rx"]["src"] + bins["oipc_view"]["src"]
            assert must in rx_view, f"{must} must stay listed in mod.json"

        return 0
    finally:
        subprocess.run(["rm", "-rf", work], check=False)


if __name__ == "__main__":
    raise SystemExit(main())