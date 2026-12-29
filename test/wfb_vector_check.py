#!/usr/bin/env python3
"""Verify wfb-ng vector captures decrypt with libsodium (receive-side keys)."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import ctypes
import ctypes.util
import json
import struct
import sys
from pathlib import Path

import numpy as np

WFB_PACKET_DATA = 0x1
WFB_PACKET_SESSION = 0x2
WFB_PACKET_FEC_ONLY = 0x1

WRXFWD_SIZE = 17
WSESSION_HDR_SIZE = 1 + 24
WBLOCK_HDR_SIZE = 1 + 8
WPACKET_HDR_SIZE = 1 + 2

BOX_SK = 32
BOX_PK = 32
BOX_MAC = 16
AEAD_KEY = 32
AEAD_ABYTES = 16

MAGIC = b"WFBV1\x00"


def _load_sodium():
    name = ctypes.util.find_library("sodium")
    if not name:
        raise RuntimeError("libsodium not found")
    lib = ctypes.CDLL(name)
    if lib.sodium_init() < 0:
        raise RuntimeError("sodium_init failed")

    lib.crypto_box_open_easy.argtypes = [
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_ulonglong,
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.POINTER(ctypes.c_uint8),
    ]
    lib.crypto_box_open_easy.restype = ctypes.c_int

    lib.crypto_aead_chacha20poly1305_decrypt.argtypes = [
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.POINTER(ctypes.c_ulonglong),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_ulonglong,
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.c_ulonglong,
        ctypes.POINTER(ctypes.c_uint8),
        ctypes.POINTER(ctypes.c_uint8),
    ]
    lib.crypto_aead_chacha20poly1305_decrypt.restype = ctypes.c_int
    return lib


def _u8buf(data: bytes) -> ctypes.Array:
    return (ctypes.c_uint8 * len(data)).from_buffer_copy(data)


def payload_from_seed(seed: int, length: int) -> bytes:
    rng = np.random.Generator(np.random.PCG64(seed & ((1 << 64) - 1)))
    if length == 0:
        return b""
    return rng.integers(0, 256, length, dtype=np.uint8).tobytes()


def read_packets(path: Path) -> list[bytes]:
    data = path.read_bytes()
    if not data.startswith(MAGIC):
        raise ValueError(f"{path}: bad magic")
    off = len(MAGIC)
    out: list[bytes] = []
    while off < len(data):
        if off + 4 > len(data):
            raise ValueError(f"{path}: truncated length at {off}")
        (ln,) = struct.unpack_from(">I", data, off)
        off += 4
        if off + ln > len(data):
            raise ValueError(f"{path}: truncated payload at {off}")
        out.append(data[off : off + ln])
        off += ln
    return out


def load_rx_keys(gs_key: Path) -> tuple[bytes, bytes]:
    blob = gs_key.read_bytes()
    if len(blob) != BOX_SK + BOX_PK:
        raise ValueError(f"{gs_key}: expected {BOX_SK + BOX_PK} bytes")
    return blob[:BOX_SK], blob[BOX_SK:]


def open_session(lib, pkt: bytes, rx_sk: bytes, tx_pk: bytes) -> bytes:
    if len(pkt) < WRXFWD_SIZE + WSESSION_HDR_SIZE + BOX_MAC:
        raise ValueError("session datagram too short")
    body = pkt[WRXFWD_SIZE:]
    if body[0] != WFB_PACKET_SESSION:
        raise ValueError("not a session packet")
    nonce = _u8buf(body[1 : 1 + 24])
    boxed = body[1 + 24 :]
    mlen = len(boxed) - BOX_MAC
    plain = (ctypes.c_uint8 * mlen)()
    rc = lib.crypto_box_open_easy(
        plain,
        _u8buf(boxed),
        ctypes.c_ulonglong(len(boxed)),
        nonce,
        _u8buf(tx_pk),
        _u8buf(rx_sk),
    )
    if rc != 0:
        raise ValueError("crypto_box_open_easy failed on session packet")
    raw = bytes(plain)
    if len(raw) < 8 + 4 + 3 + AEAD_KEY:
        raise ValueError("session plaintext too short")
    return raw[8 + 4 + 3 : 8 + 4 + 3 + AEAD_KEY]


def decrypt_data(lib, pkt: bytes, session_key: bytes) -> bytes | None:
    if len(pkt) < WRXFWD_SIZE + WBLOCK_HDR_SIZE + AEAD_ABYTES + WPACKET_HDR_SIZE:
        return None
    body = pkt[WRXFWD_SIZE:]
    if body[0] != WFB_PACKET_DATA:
        return None
    block_hdr = body[:WBLOCK_HDR_SIZE]
    nonce = _u8buf(body[1:9])
    ct = body[WBLOCK_HDR_SIZE:]
    out_len = ctypes.c_ulonglong(0)
    plain = (ctypes.c_uint8 * len(ct))()
    rc = lib.crypto_aead_chacha20poly1305_decrypt(
        plain,
        ctypes.byref(out_len),
        None,
        _u8buf(ct),
        ctypes.c_ulonglong(len(ct)),
        _u8buf(block_hdr),
        ctypes.c_ulonglong(WBLOCK_HDR_SIZE),
        nonce,
        _u8buf(session_key),
    )
    if rc != 0:
        return None
    return bytes(plain[: int(out_len.value)])


def cleartext_user_payload(decrypted: bytes) -> bytes | None:
    if len(decrypted) < WPACKET_HDR_SIZE:
        return None
    flags = decrypted[0]
    if flags & WFB_PACKET_FEC_ONLY:
        return None
    psz = struct.unpack(">H", decrypted[1:3])[0]
    if 3 + psz > len(decrypted):
        return None
    return decrypted[3 : 3 + psz]


def verify_case(lib, case_dir: Path) -> None:
    meta = json.loads((case_dir / "meta.json").read_text())
    expected = [
        payload_from_seed(int(p["seed"]), int(p["len"])) for p in meta["payloads"]
    ]
    rx_sk, tx_pk = load_rx_keys(case_dir / "gs.key")
    packets = read_packets(case_dir / "packets.wfbv")
    if not packets:
        raise AssertionError(f"{case_dir.name}: no packets captured")

    session_key: bytes | None = None
    data_packets: list[bytes] = []

    for pkt in packets:
        body = pkt[WRXFWD_SIZE:]
        if not body:
            continue
        if body[0] == WFB_PACKET_SESSION:
            try:
                session_key = open_session(lib, pkt, rx_sk, tx_pk)
            except ValueError:
                continue
        elif body[0] == WFB_PACKET_DATA:
            data_packets.append(pkt)

    if session_key is None:
        raise AssertionError(f"{case_dir.name}: no decrypted session")

    seen: list[bytes] = []
    for pkt in data_packets:
        dec = decrypt_data(lib, pkt, session_key)
        if dec is None:
            continue
        user = cleartext_user_payload(dec)
        if user is not None:
            seen.append(user)

    if not seen:
        raise AssertionError(f"{case_dir.name}: no decrypted data payloads")

    for want in expected:
        if want not in seen:
            raise AssertionError(
                f"{case_dir.name}: missing payload len={len(want)}"
            )


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(f"usage: {argv[0]} OUT_DIR", file=sys.stderr)
        return 2
    out = Path(argv[1])
    index = json.loads((out / "index.json").read_text())
    lib = _load_sodium()
    for name in index["cases"]:
        print(f"verify {name}", flush=True)
        verify_case(lib, out / name)
    print(f"verified {len(index['cases'])} vector case(s)", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv))
    except Exception as exc:
        print(f"wfb_vector_check: {exc}", flush=True)
        raise