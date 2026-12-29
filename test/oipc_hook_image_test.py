#!/usr/bin/env python3
# The radio hook's image: mod.json, the linker script, the loader's constants and, if there is one, the linked file agree.
# usage: oipc_hook_image_test.py [ELF BIN]      SPDX-License-Identifier: AGPL-3.0-or-later
import json
import os
import re
import struct
import sys

NAME = "openipc_radio_hook.bin"
LOOP = "iqp_pack_loop"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


def define(rel, name):
    m = re.search(r"^#define\s+" + name + r"\s+\(?(0x[0-9a-fA-F]+|\d+)[uU]?\)?", read(rel), re.M)
    assert m, f"{rel}: no {name}"
    return int(m.group(1), 0)


def manifest():
    images = json.loads(read("mod.json"))["build"].get("images", {})
    assert set(images) == {NAME}, f"mod.json: build.images has {sorted(images)}, not {NAME}"
    img = images[NAME]
    assert set(img) == {"src", "ld", "max"}, "the builder's own flags are the ones that were tested"
    ld = read(img["ld"])
    itcm = re.search(r"HOOK_ITCM\s*\(rx\)\s*:\s*ORIGIN\s*=\s*(\w+),\s*LENGTH\s*=\s*(\d+)K", ld)
    assert itcm, "hook.ld: no HOOK_ITCM"
    at, room = int(itcm.group(1), 0), int(itcm.group(2)) * 1024

    safety = "service/onboard/iq_cap_safety.h"
    assert at == define(safety, "IQCAP_HOOK_AT"), "the loader puts the hook elsewhere"
    assert img["max"] == room == define(safety, "IQCAP_HOOK_MAX_BYTES"), "the most bytes: mod.json, hook.ld and the loader"
    start = define("fw/hook/g3_fw.h", "TG_SYMBOLS_OMC_INIT")
    assert start == define(safety, "IQCAP_START_WORD"), "the start function the loader replaces is not the one the hook calls"
    assert re.search(r"ENTRY\(odji_omc_hook\)", ld), "entry"
    return img["src"], at, room


def closes_at(halfword, start):
    """The first conditional branch backwards from here on leads here: this is where the loop begins."""
    at = start
    while at < start + 256:
        h = halfword(at)
        if h >> 12 == 13 and (h >> 8 & 15) < 14 and h & 0x80:       # b<cond>, 16 bits
            return at + 4 + 2 * ((h & 0xFF) - 256) == start
        if h >> 11 == 30 and h & 0x400 and (h >> 6 & 15) < 14 and halfword(at + 2) >> 14 == 2 and not halfword(at + 2) & 0x1000:
            low = halfword(at + 2)                                  # the same, 32 bits
            return at + 4 + ((h & 63) << 12 | (low & 0x7FF) << 1 | (low >> 13 & 1) << 18 | (low >> 11 & 1) << 19) - (1 << 20) == start
        at += 4 if h >> 11 in (29, 30, 31) else 2
    return False


def image(elf_path, bin_path, at, room):
    with open(elf_path, "rb") as f:
        e = f.read()
    with open(bin_path, "rb") as f:
        size = len(f.read())
    least = define("service/onboard/iq_cap_safety.h", "IQCAP_HOOK_MIN_BYTES")
    assert least <= size <= room, f"{size} bytes, {least} to {room} allowed"
    assert e[:6] == b"\x7fELF\x01\x01" and struct.unpack_from("<H", e, 18)[0] == 40, "not a 32-bit ARM file"
    entry, _, shoff = struct.unpack_from("<III", e, 24)
    assert entry == at | 1, f"the start is 0x{entry:x}, the loader jumps to 0x{at | 1:x}"
    shnum, shstr = struct.unpack_from("<HH", e, 48)
    sec = [struct.unpack_from("<10I", e, shoff + 40 * i) for i in range(shnum)]
    text = lambda table, off: e[sec[table][4] + off:].split(b"\0", 1)[0].decode()
    for s in sec:
        name = text(shstr, s[0])
        if s[2] & 2 and s[1] != 8 and s[5]:     # in memory, in the file, not empty
            assert at <= s[3] and s[3] + s[5] <= at + room, f"{name} lies outside the hook's place"
            assert not s[2] & 1, f"{name}: initialised data would never be copied to where it is read"
    halfword = lambda a: next(struct.unpack_from("<H", e, s[4] + a - s[3])[0] for s in sec if s[1] == 1 and s[3] <= a < s[3] + s[5])
    symtab = [s for s in sec if s[1] == 2]
    assert symtab, "no symbols to look at"
    loops = []
    for s in symtab:
        for off in range(s[4] + 16, s[4] + s[5], 16):
            name, value, _, _, _, shndx = struct.unpack_from("<IIIBBH", e, off)
            name = text(s[6], name)
            assert shndx != 0 or not name, f"undefined symbol {name}"
            assert not re.match(r"__aeabi_[dfil]|__\w+[sd]f\d|mem(cpy|set|move)$", name), f"{name}: from a library"
            if name == LOOP:
                loops.append(value)
    assert len(loops) == 1, f"{LOOP}: {len(loops)} of them"
    assert loops[0] % 8 == 0 and closes_at(halfword, loops[0]), f"the packer's loop does not start at {LOOP}, 0x{loops[0]:x}, or that is not a multiple of 8"
    return size


def main():
    src, at, room = manifest()
    if len(sys.argv) == 3:
        size = image(sys.argv[1], sys.argv[2], at, room)
        print(f"oipc_hook_image_test: ok, {src}: {size} of {room} bytes")
    else:
        print("oipc_hook_image_test: ok")


if __name__ == "__main__":
    main()
