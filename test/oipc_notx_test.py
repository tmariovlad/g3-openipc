#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Nothing that mod.json builds, and nothing in fw/, has the names or the registers a transmitter needs.

After test/walk_notx_test.py of https://github.com/wdunn001/g3-walksnail (AGPL-3.0-or-later, commit 50cd2e8). Changed: every
include directory of a unit is followed, every file under fw/ is read whether it is built or not, and register addresses are
compared as numbers, so that a decimal one is found too.

A check on the source text only: it finds a transmitter that somebody copies in, not one that somebody hides.

usage: oipc_notx_test.py [root of the tree to check]
"""
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).parent.parent).resolve()

# names of what transmits on the radio, and the packet injection calls of a PC
BANNED = re.compile(
    r"txdfe|afe_tx|tx_stage|stream_duplex|sched_start|fpvos_sched|rfc_splice|tx_pwr|tx_cal|tx_loopback|loopback_enter|"
    r"tx_bank_seq|ar8030|open8030|live[-_]tx|AFE_BASE\s*\+\s*0x(?:1[4-7][0-9a-f]{2}|00a[0-9a-f])|"
    r"\bwrite_shm\b|CMD_WRITE_SHM|CMD_WRSHM|CMD_TX_|"
    r"\b(?:pcap_inject|pcap_sendpacket|send_packet|AF_PACKET|PF_PACKET)\b", re.I)

# First and last address, and what is there. The transmitter's block starts at 0x52080000; that address alone is let through
# because it is also the lower bound of a rule that refuses writes to the block.
REGISTERS = (
    (0x52080001, 0x5209ffff, "digital transmit front end"),
    (0x480580a0, 0x480580af, "clock gates of the transmit DACs"),
    (0x48059400, 0x480597ff, "transmit DACs"),
    (0x5200c814, 0x5200c814, "amplifier switches"),
)
NUMBER = re.compile(r"\b(0x[0-9a-f]+|[1-9][0-9]{8,9})(?:u|l)*\b", re.I)
INCLUDE = re.compile(r'^\s*#\s*include\s+(?:"([^"]+)"|<([^>]+)>|(\w+))', re.M)


def code(f):
    """Without comments, the lines kept."""
    text = f.read_text(encoding="utf-8", errors="replace")
    return re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: "\n" * m.group(0).count("\n") or " ", text, flags=re.S)


def units(build):
    """(source, include directories) of everything the manifest compiles."""
    preload = build.get("preload")
    for unit in ([preload] if preload else []) + list(build.get("bins", {}).values()) + list(build.get("images", {}).values()):
        src = unit["src"]
        for s in [src] if isinstance(src, str) else src:
            found = sorted(ROOT.glob(s))
            if not found:
                sys.exit(f"oipc_notx_test: mod.json names {s}, which is not there")
            for f in found:
                yield f, [ROOT / d for d in unit.get("include", [])]


todo = list(units(json.loads((ROOT / "mod.json").read_text(encoding="utf-8"))["build"]))
todo += [(f, [ROOT / "include"]) for f in sorted((ROOT / "fw").rglob("*")) if f.is_file() and f.suffix != ".md"]

bad, seen, read = set(), set(), set()
while todo:
    f, dirs = todo.pop()
    f = f.resolve()
    if (f, tuple(dirs)) in seen:
        continue
    seen.add((f, tuple(dirs)))
    text = code(f)
    name = f.relative_to(ROOT) if f.is_relative_to(ROOT) else f
    for quoted, angled, macro in INCLUDE.findall(text):
        inc = quoted or angled
        hit = next((d / inc for d in [f.parent] + dirs + [ROOT] if inc and (d / inc).is_file()), None)
        if hit:
            todo.append((hit, dirs))
        elif quoted or macro:
            bad.add(f"{name}: cannot follow #include {quoted or macro}")
    if f in read:
        continue
    read.add(f)
    for n, line in enumerate(text.split("\n"), 1):
        for m in BANNED.finditer(line):
            bad.add(f"{name}:{n}: {m.group(0)}")
        for m in NUMBER.finditer(line):
            v = int(m.group(1), 0)
            bad.update(f"{name}:{n}: {m.group(0)}: {what}" for lo, hi, what in REGISTERS if lo <= v <= hi)

if bad:
    print("\n".join(sorted(bad)))
    sys.exit(f"oipc_notx_test: {len(bad)} finding(s) in {len(read)} files")
print(f"oipc_notx_test: ok ({len(read)} files)")
