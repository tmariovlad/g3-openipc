#!/usr/bin/env python3
# The radio hook's two images: mod.json, the linker scripts, the loader's constants and, if there is one, a linked file agree.
# usage: oipc_hook_image_test.py [ELF BIN]      SPDX-License-Identifier: AGPL-3.0-or-later
import json
import os
import re
import struct
import sys

NAME = "openipc_radio_hook.bin"
CP_NAME = "openipc_radio_cp.bin"      # the second core's
COMBINING = {f"ap_mrc4_loop{shift}" for shift in range(3, 9)}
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
    assert set(images) == {NAME, CP_NAME}, f"mod.json: build.images has {sorted(images)}, not {NAME} and {CP_NAME}"
    for img in images.values():
        assert set(img) == {"src", "ld", "max"}, "the builder's own flags are the ones that were tested"
    return {NAME: hook(images[NAME]), CP_NAME: second(images[CP_NAME])}


def hook(img):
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
    return img["src"], at, room, define(safety, "IQCAP_HOOK_MIN_BYTES"), {"iqp_pack_loop"} | COMBINING


def second(img):
    ld, fw = read(img["ld"]), "fw/hook/g3_fw.h"
    part = lambda name: re.search(name + r"\s*\(\w+\)\s*:\s*ORIGIN\s*=\s*(\w+),\s*LENGTH\s*=\s*(\w+)", ld).groups()
    at, room = (int(x, 0) for x in part("CP_ITCM"))
    assert at == define(fw, "G3_CP_HOOK_AT") and define(fw, "G3_CP_HOOK_LOAD") == 0x70000000 + at, "the second core's program lies elsewhere"
    assert img["max"] == room == define(fw, "G3_CP_HOOK_ROOM"), "the most bytes: mod.json, cp_hook.ld and g3_fw.h"
    safety = "service/onboard/iq_cap_safety.h"
    for ours, theirs in (("IQCAP_CP_HOOK_LOAD", "G3_CP_HOOK_LOAD"), ("IQCAP_CP_HOOK_MAX_BYTES", "G3_CP_HOOK_ROOM"),
                         ("IQCAP_CP_CTRL", "G3_CP_CTRL"), ("IQCAP_CP_IDLE_PATCH_GLOB", "G3_CP_IDLE_AT"),
                         ("IQCAP_CP_IDLE_OURS", "G3_CP_IDLE_OURS")):
        assert define(safety, ours) == define(fw, theirs), f"the loader's {ours} is not {theirs}"
    stock = re.search(r"IQCAP_CP_IDLE_ORIG_WORD\s+\(\((0x\w+?)u << 16\) \| (0x\w+?)u\)", read(safety))
    assert int(stock[1], 0) << 16 | int(stock[2], 0) == define(fw, "G3_CP_IDLE_STOCK"), "the loader's idle word is not DJI's"
    data = define(fw, "G3_CP_DATA")
    assert part("CP_RAM") == (f"0x{data:08x}", "4K") and data + 4096 == define(fw, "G3_CP_CTRL"), "its data and the page after it"
    # the word that takes the place of the idle loop: b.w, forwards by less than 4 MiB
    word, idle = define(fw, "G3_CP_IDLE_OURS"), define(fw, "G3_CP_IDLE_AT") - 0x70000000
    first, last = word & 0xFFFF, word >> 16
    assert first >> 10 == 0x3C and last >> 11 == 0x17 and idle + 4 + ((first & 0x3FF) << 12 | (last & 0x7FF) << 1) == at, "the jump leads elsewhere"
    assert re.search(r"ENTRY\(cp_hook_idle\)", ld), "entry"
    return img["src"], at, room, define(safety, "IQCAP_CP_HOOK_MIN_BYTES"), COMBINING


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


def image(elf_path, bin_path, at, room, least, want):
    with open(elf_path, "rb") as f:
        e = f.read()
    with open(bin_path, "rb") as f:
        size = len(f.read())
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
    loops = {}
    for s in symtab:
        for off in range(s[4] + 16, s[4] + s[5], 16):
            name, value, _, _, _, shndx = struct.unpack_from("<IIIBBH", e, off)
            name = text(s[6], name)
            assert shndx != 0 or not name, f"undefined symbol {name}"
            assert not re.match(r"__aeabi_[dfil]|__\w+[sd]f\d|mem(cpy|set|move)$", name), f"{name}: from a library"
            if name in want:
                assert name not in loops, f"{name}: more than one"
                loops[name] = value
    assert set(loops) == want, f"no {sorted(want - set(loops))}"
    for name, value in loops.items():
        assert value % 8 == 0 and closes_at(halfword, value), f"no loop starts at {name}, 0x{value:x}, or that is not a multiple of 8"
    return size


def main():
    images = manifest()
    if len(sys.argv) == 3:
        src, at, room, least, want = images[os.path.basename(sys.argv[2])]
        size = image(sys.argv[1], sys.argv[2], at, room, least, want)
        print(f"oipc_hook_image_test: ok, {src}: {size} of {room} bytes")
    else:
        print("oipc_hook_image_test: ok")


if __name__ == "__main__":
    main()
