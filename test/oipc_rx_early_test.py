#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""oipc_rx -E: every packet as soon as it comes, what the repair brings back later, and none twice.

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
