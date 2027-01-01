#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Packets handed on as soon as they come, what the repair brings back later, and none twice: with oipc_rx -E all of them, without
it those of pictures in strips.

usage: oipc_rx_early_test.py VECTORS_DIR OIPC_RX WFB_TX
"""
import json
import random
import sys
import tempfile
from pathlib import Path

import oipc_rx_parity as parity

vectors, oipc_rx, wfb_tx = (Path(a) for a in sys.argv[1:4])
case = vectors / "k4_n8_s3993"
meta = json.loads((case / "meta.json").read_text())
K, N = int(meta["k"]), int(meta["n"])
BLOCKS = 6
# all different, so that a packet which came twice or never is seen
payloads = [bytes([i]) * (3 + 7 * i) for i in range(K * BLOCKS)]
session, data = parity.capture_wfb_tx_feed(wfb_tx, case / "drone.key", payloads, K, N)
blocks = parity.split_blocks(data, N)[:BLOCKS]

early_rx = Path(tempfile.mkdtemp()) / "oipc_rx_early"
early_rx.write_text(f'#!/bin/sh\nexec "{oipc_rx.resolve()}" -E "$@"\n')
early_rx.chmod(0o755)


def run(program, packets, **options):
    sock, port = parity.bind_ephemeral()
    sock.close()
    return [payloads.index(x) for x in parity.run_feed(program, case / "gs.key", [session, *packets], port, **options)]


def without(lost):
    """All packets in the order of the air, but not those: (block, fragment)"""
    return [p for b, block in enumerate(blocks) for f, p in enumerate(block) if (b, f) not in lost]


def check(name, packets, want):
    got = run(early_rx, packets)
    assert got == want, f"{name}: got {got}, expected {want}"
    usual = run(oipc_rx, packets)
    assert sorted(got) == sorted(usual), f"{name}: not the same packets as without -E: {got}, {usual}"
    print(f"ok early/{name}", flush=True)
    return usual


every = list(range(K * BLOCKS))
assert check("nothing lost", without(set()), every) == every

# Block 1 loses its second packet: the third and fourth do not wait, and it comes with the first repair packet.
repaired = [0, 1, 2, 3, 4, 6, 7, 5] + every[8:]
usual = check("one lost", without({(1, 1)}), repaired)
assert usual == every, "without -E they wait, and come in order"

check("two lost", without({(1, 0), (1, 2)}), [0, 1, 2, 3, 5, 7, 4, 6] + every[8:])
check("too many lost", without({(1, 0), (1, 2), (1, 4), (1, 5), (1, 6)}), [0, 1, 2, 3, 5, 7] + every[8:])
check("a whole block lost", without({(1, f) for f in range(N)}), [0, 1, 2, 3] + every[8:])

twice = [p for p in without({(1, 1)}) for _ in range(2)]
check("every packet twice", twice, repaired)

# The first packet of block 1 comes behind those of block 2, before either is whole
swapped = [*blocks[0], *blocks[1][1:3], *blocks[2][:3], blocks[1][0], *blocks[1][3:], *blocks[2][3:]]
check("across blocks", swapped, [0, 1, 2, 3, 5, 6, 8, 9, 10, 4, 7, 11])

rng = random.Random(3)
for i in range(6):
    lost = {(b, f) for b in range(BLOCKS) for f in range(N) if rng.random() < 0.3}
    packets = without(lost)
    got, usual = run(early_rx, packets), run(oipc_rx, packets)
    assert len(got) == len(set(got)) and sorted(got) == sorted(usual), (i, got, usual)
print("ok early/30 % lost at random", flush=True)

# A hole that is given up after the time of -T: nothing that went out comes again with it
plan = [(0.001, p) for p in [session, blocks[0][0], blocks[0][2], blocks[0][3]]] + [(0.15, p) for p in blocks[1][:1]]
sock, port = parity.bind_ephemeral()
sock.close()
got = [payloads.index(x) for x in parity.run_feed(early_rx, case / "gs.key", [], port, block_timeout_ms=40, send_plan=plan)]
assert got == [0, 2, 3, 4], got
print("ok early/given up", flush=True)

# Without -E: packets of pictures in strips come as soon as they can, and all others in order, as from wfb_rx.
# The header extension is that of the example in docs/strips.md.
STRIPS = bytes.fromhex("5153000414220000000703800000" "00e001c002a0")


def rtp(i, extension=b"", csrc=b"", first=0x80):
    return bytes([first | (0x10 if extension else 0) | len(csrc) // 4, 96, 0, i]) + bytes(8) + csrc + extension + b"\x02\x01" + bytes([i]) * (9 * i + 1)


def through(make):
    """-> what came before oipc_rx told the block (None: it did not), and the order in which the packets of make() come, with the second
    one of block 1 lost; each must be as it was sent"""
    global payloads, session
    payloads = [make(i) for i in range(2 * K)]
    session, sent = parity.capture_wfb_tx_feed(wfb_tx, case / "drone.key", payloads, K, N)
    first, second = parity.split_blocks(sent, N)[:2]
    sock, port = parity.bind_ephemeral()
    sock.close()
    got = parity.run_feed(oipc_rx, case / "gs.key", [session, *first[:1], *first[2:], *second], port)
    # oipc_view is told how many packets a repair block has, in front of the first packet of a strip. No RTP: the version is wrong.
    told = [x for x in got if x[:7] == b"OIPCFEC"]
    assert set(told) <= {b"OIPCFEC" + bytes([K])}, told
    at = got.index(told[0]) if told else None
    return at, [payloads.index(x) for x in got if x not in told]


def changed(at, value):
    return STRIPS[:at] + bytes([value]) + STRIPS[at + 1:]


in_order, early = (None, list(range(2 * K))), (0, [0, 2, 3, 1] + list(range(K, 2 * K)))
cases = {
    "strips": (lambda i: rtp(i, STRIPS), early),
    "two strips, and sources in the header": (lambda i: rtp(i, changed(4, 0x12), b"abcdefgh"), early),
    "the closing packet": (lambda i: rtp(i, STRIPS)[:32] if i == 2 else rtp(i, STRIPS), early),
    "whole pictures": (rtp, in_order),
    "whole pictures, which say so": (lambda i: rtp(i, changed(4, 0x11)), in_order),
    "five strips, which there cannot be": (lambda i: rtp(i, changed(4, 0x15)), in_order),
    "another version": (lambda i: rtp(i, changed(4, 0x24)), in_order),
    "another extension": (lambda i: rtp(i, changed(1, 0x54)), in_order),
    "another length of it": (lambda i: rtp(i, changed(3, 5) + bytes(4)), in_order),
    "the extension's bytes without the bit for it": (lambda i: rtp(i) [:12] + STRIPS + bytes([i]), in_order),
    "no RTP": (lambda i: rtp(i, STRIPS, first=0x40), in_order),
    "cut off": (lambda i: rtp(i, STRIPS)[:31 - i], in_order),
    "only some of them strips": (lambda i: rtp(i, STRIPS if i == 3 else b""), (1, [0, 3, 1, 2] + list(range(K, 2 * K)))),
}
for name, (make, want) in cases.items():
    got = through(make)
    assert got == want, f"{name}: got {got}, expected {want}"
    print(f"ok strips/{name}", flush=True)
