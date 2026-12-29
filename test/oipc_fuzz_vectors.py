#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Deterministic fuzz corpus (wire / forwarder / RTP) for oipc_fuzz."""
from __future__ import annotations

import struct
import sys

import numpy as np

CORPUS_MAGIC = 0x4F46435A  # OFCZ


def be32(x: int) -> bytes:
    return struct.pack(">I", x & 0xFFFFFFFF)


def chunk(kind: int, body: bytes) -> bytes:
    blob = bytes([kind & 0xFF]) + body
    return be32(len(blob)) + blob


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <corpus.bin>", file=sys.stderr)
        return 2
    out_path = sys.argv[1]
    rng = np.random.default_rng(0x243F6A88)

    chunks: list[bytes] = []
    for _ in range(48):
        n = int(rng.integers(1, 400))
        frame = rng.integers(0, 256, size=n, dtype=np.uint8).tobytes()
        chunks.append(chunk(1, frame))

    for _ in range(32):
        n = int(rng.integers(1, 200))
        dg = rng.integers(0, 256, size=n, dtype=np.uint8).tobytes()
        chunks.append(chunk(2, dg))

    def rtp_pack(seq: int, ts: int, marker: bool, payload: bytes) -> bytes:
        b1 = 0x80 | (96 if marker else 0)
        return struct.pack(">BBHII", 0x80, b1, seq & 0xFFFF, ts & 0xFFFFFFFF, 0xA1B2C3D4) + payload

    idr = bytes([0x65, 0x01, 0x02])
    p_pkt = rtp_pack(100, 90000, True, idr)
    chunks.append(chunk(3, bytes([0]) + p_pkt))
    h265 = bytes([0x26, 0x01, 0xAF, 0x00])
    chunks.append(chunk(3, bytes([1]) + rtp_pack(200, 180000, True, h265)))

    with open(out_path, "wb") as fh:
        fh.write(struct.pack(">I", CORPUS_MAGIC))
        fh.write(be32(1) + be32(len(chunks)))
        for c in chunks:
            fh.write(c)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())