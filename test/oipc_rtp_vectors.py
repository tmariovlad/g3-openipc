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
    expect_au_count: int = 0,
) -> None:
    fh.write(struct.pack(">B3xI", codec, len(packets)))
    for pkt in packets:
        fh.write(struct.pack(">H", len(pkt)))
        fh.write(pkt)
    fh.write(struct.pack(">I", ignore_aus))
    fh.write(struct.pack(">I", expect_au_count))
    if expect is None:
        fh.write(b"\x00")
    else:
        fh.write(b"\x01")
        fh.write(struct.pack(">B3xI", keyframe, len(expect)))
        fh.write(expect)


def main() -> int:
    out_path = sys.argv[1]
    idr = bytes([0x65, 0x88, 0xAA, 0xBB])
    p1 = bytes([0x41, 0x9A, 0x01])
    p2 = bytes([0x41, 0x9A, 0x02])
    p3 = bytes([0x41, 0x9A, 0x03])
    idr2 = bytes([0x65, 0x90, 0x91])

    with open(out_path, "wb") as fh:
        fh.write(b"ORTP")
        fh.write(struct.pack(">II", 1, 6))

        # Case 0: numpy reorder — IDR then a two-packet P picture, permuted.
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
            expect_au_count=2,
        )

        # Case 1: loss and gap recovery — drop non-key until next keyframe.
        write_case(
            fh,
            0,
            [
                rtp_packet(0, 1, True, idr),
                rtp_packet(1, 2, False, p1),
                rtp_packet(3, 2, True, p2),
                rtp_packet(4, 3, True, p3),
                rtp_packet(5, 4, True, idr2),
            ],
            annexb_au(idr2),
            keyframe=1,
            ignore_aus=1,
            expect_au_count=2,
        )

        # Case 2: H.264 FU-A over 4 KiB.
        h264_body = bytearray((i & 0xFF) for i in range(5000))
        h264_body[0] = 0x80
        h264_nal = bytes([0x65]) + bytes(h264_body)
        write_case(
            fh,
            0,
            [
                rtp_packet(0, 9, False, bytes([0x7C, 0x85]) + h264_body[:1700]),
                rtp_packet(1, 9, False, bytes([0x7C, 0x05]) + h264_body[1700:3400]),
                rtp_packet(2, 9, True, bytes([0x7C, 0x45]) + h264_body[3400:]),
            ],
            annexb_au(h264_nal),
            keyframe=1,
        )

        # Case 3: H.265 FU over 4 KiB.
        h265_body = bytearray(((i * 3) & 0xFF) for i in range(5000))
        h265_body[0] = 0x80
        h265_nal = bytes([0x26, 0x01]) + bytes(h265_body)
        write_case(
            fh,
            1,
            [
                rtp_packet(0, 11, False, bytes([0x62, 0x01, 0x93]) + h265_body[:1700]),
                rtp_packet(1, 11, False, bytes([0x62, 0x01, 0x13]) + h265_body[1700:3400]),
                rtp_packet(2, 11, True, bytes([0x62, 0x01, 0x53]) + h265_body[3400:]),
            ],
            annexb_au(h265_nal),
            keyframe=1,
        )

        # Case 4: H.265 depayload error requires waiting for keyframe.
        h265_idr = bytes([0x26, 0x01, 0x80, 0x10])
        h265_p = bytes([0x02, 0x01, 0x55, 0x66])
        bad_ap = bytes([0x60, 0x01, 0x00, 0xFF])
        write_case(
            fh,
            1,
            [
                rtp_packet(0, 20, True, h265_idr),
                rtp_packet(1, 21, True, bad_ap),
                rtp_packet(2, 22, True, h265_p),
                rtp_packet(3, 23, True, h265_idr),
            ],
            annexb_au(h265_idr),
            keyframe=1,
            ignore_aus=1,
            expect_au_count=2,
        )

        # Case 5: lose one packet, keep a keyframe inside the reorder window,
        # then send >64 more packets so old full-window skipping would discard it.
        idr_mid = bytes([0x65, 0xf7, 0x88])
        tail = bytes([0x41, 0x20, 94])
        pkts = [rtp_packet(0, 1, True, idr)]  # seq 1 intentionally missing
        for seq in range(2, 95):
            if seq == 8:
                payload = idr_mid
            else:
                payload = bytes([0x41, 0x20, seq & 0xFF])
            pkts.append(rtp_packet(seq, 100 + seq, True, payload))
        write_case(
            fh,
            0,
            pkts,
            annexb_au(tail),
            keyframe=0,
            ignore_aus=1,
            expect_au_count=88,
        )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())