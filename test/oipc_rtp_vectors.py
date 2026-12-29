#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Deterministic RTP cases (loss, reorder, fragmentation) for oipc_rtp_test."""
from __future__ import annotations

import struct
import sys

import numpy as np


def rtp_packet(seq: int, ts: int, marker: bool, payload: bytes, pt: int = 96) -> bytes:
    b1 = (0x80 if marker else 0x00) | (pt & 0x7F)
    return struct.pack(">BBHII", 0x80, b1, seq & 0xFFFF, ts & 0xFFFFFFFF, 0x22334455) + payload


def annexb_au(*nals: bytes) -> bytes:
    out = bytearray()
    for nal in nals:
        out.extend(b"\x00\x00\x00\x01")
        out.extend(nal)
    return bytes(out)


def write_case(
    fh,
    codec: int,
    packets: list[bytes],
    expect: bytes | None,
    keyframe: int = 0,
    ignore_aus: int = 0,
) -> None:
    fh.write(struct.pack(">B3xI", codec, len(packets)))
    for pkt in packets:
        fh.write(struct.pack(">H", len(pkt)))
        fh.write(pkt)
    fh.write(struct.pack(">I", ignore_aus))
    if expect is None:
        fh.write(b"\x00")
    else:
        fh.write(b"\x01")
        fh.write(struct.pack(">B3xI", keyframe, len(expect)))
        fh.write(expect)


def main() -> int:
    out_path = sys.argv[1]
    sps = bytes([0x67, 0x42, 0x00, 0x1F])
    pps = bytes([0x68, 0xCE, 0x38, 0x80])
    idr = bytes([0x65, 0x88, 0xAA, 0xBB])
    p1 = bytes([0x41, 0x9A, 0x01])
    p2 = bytes([0x41, 0x9A, 0x02])

    with open(out_path, "wb") as fh:
        fh.write(b"ORTP")
        fh.write(struct.pack(">II", 1, 3))

        # Case 0: numpy reorder — three fragments of one P-frame, permuted.
        pkts_ordered = [
            rtp_packet(0, 100, True, idr),
            rtp_packet(1, 200, False, p1),
            rtp_packet(2, 200, True, p2),
        ]
        idx = np.array([0, 2, 1], dtype=np.int64)
        permuted = [pkts_ordered[int(i)] for i in idx]
        write_case(
            fh,
            0,
            permuted,
            annexb_au(p1, p2),
            keyframe=0,
            ignore_aus=1,
        )

        # Case 1: loss — middle RTP packet of a two-part P-frame missing.
        write_case(
            fh,
            0,
            [
                rtp_packet(0, 1, True, idr),
                rtp_packet(1, 2, False, p1),
                rtp_packet(3, 2, True, p2),
            ],
            None,
            ignore_aus=1,
        )

        # Case 2: H.264 FU-A split across three RTP packets (single IDR NAL).
        body = bytes([0x10, 0x20, 0x30, 0x40, 0x50, 0x60])
        idr_nal = bytes([0x65]) + body
        fu = []
        fu.append(
            rtp_packet(
                0,
                9,
                False,
                bytes([0x7C, 0x85]) + body[:2],
            )
        )
        fu.append(
            rtp_packet(
                1,
                9,
                False,
                bytes([0x7C, 0x05]) + body[2:5],
            )
        )
        fu.append(
            rtp_packet(
                2,
                9,
                True,
                bytes([0x7C, 0x45]) + body[5:],
            )
        )
        write_case(fh, 0, fu, annexb_au(idr_nal), keyframe=1)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())