#!/usr/bin/env python3
"""Verify wfb-ng vector captures decrypt with libsodium (receive-side keys)."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import ctypes
import ctypes.util
import json
import os
import struct
import sys
from pathlib import Path

import numpy as np

WFB_PACKET_DATA = 0x1
WFB_PACKET_SESSION = 0x2
WFB_PACKET_FEC_ONLY = 0x1
WFB_FEC_VDM_RS = 0x1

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
ZFEX_SIMD_ALIGNMENT = 16
EXPECTED_CASES = [
    {"name": "k1_n1_s1", "k": 1, "n": 1, "payload_len": 1, "seed_base": 1001},
    {"name": "k1_n1_s64", "k": 1, "n": 1, "payload_len": 64, "seed_base": 1002},
    {"name": "k8_n12_s1448", "k": 8, "n": 12, "payload_len": 1448, "seed_base": 2001},
    {"name": "k4_n8_s3993", "k": 4, "n": 8, "payload_len": 3993, "seed_base": 3001},
    {"name": "k2_n5_s512", "k": 2, "n": 5, "payload_len": 512, "seed_base": 4001},
]
EXPECTED_BY_NAME = {spec["name"]: spec for spec in EXPECTED_CASES}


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


def expected_payload_specs(spec: dict[str, int | str]) -> list[dict[str, int]]:
    base = int(spec["seed_base"])
    length = int(spec["payload_len"])
    k = int(spec["k"])
    return [{"seed": base + i, "len": length} for i in range(k)]


def open_session(lib, pkt: bytes, rx_sk: bytes, tx_pk: bytes) -> dict[str, int | bytes]:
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
    return {
        "epoch": struct.unpack(">Q", raw[:8])[0],
        "channel_id": struct.unpack(">I", raw[8:12])[0],
        "fec_type": raw[12],
        "k": raw[13],
        "n": raw[14],
        "session_key": raw[15 : 15 + AEAD_KEY],
    }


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


def _round_up_simd(size: int) -> int:
    mask = ZFEX_SIMD_ALIGNMENT - 1
    return (size + mask) & ~mask


def _load_zfex():
    path = os.environ.get("WFB_VECTOR_ZFEX_SO")
    if not path:
        raise RuntimeError("WFB_VECTOR_ZFEX_SO not set")
    lib = ctypes.CDLL(path)
    lib.fec_new.argtypes = [
        ctypes.c_uint16,
        ctypes.c_uint16,
        ctypes.POINTER(ctypes.c_void_p),
    ]
    lib.fec_new.restype = ctypes.c_int
    lib.fec_free.argtypes = [ctypes.c_void_p]
    lib.fec_free.restype = ctypes.c_int
    lib.fec_encode_simd.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
        ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
        ctypes.c_size_t,
    ]
    lib.fec_encode_simd.restype = ctypes.c_int
    return lib


def _aligned_block(data: bytes, block_sz: int) -> ctypes.Array:
    buf = (ctypes.c_uint8 * block_sz)()
    if len(data) > block_sz:
        raise ValueError("fec block overflow")
    if data:
        ctypes.memmove(buf, data, len(data))
    return buf


def verify_block0_fec(
    lib,
    k: int,
    n: int,
    shards: dict[int, bytes],
) -> None:
    if set(shards.keys()) != set(range(n)):
        raise AssertionError(f"block 0 missing fragments: have {sorted(shards)} need 0..{n - 1}")

    max_packet_size = max(len(shards[i]) for i in range(k))
    block_sz = _round_up_simd(max_packet_size)

    fec_p = ctypes.c_void_p()
    if lib.fec_new(k, n, ctypes.byref(fec_p)) != 0:
        raise RuntimeError("fec_new failed")

    try:
        prim_ptrs = (ctypes.POINTER(ctypes.c_uint8) * k)()
        prim_bufs = [_aligned_block(shards[i], block_sz) for i in range(k)]
        for i in range(k):
            prim_ptrs[i] = ctypes.cast(prim_bufs[i], ctypes.POINTER(ctypes.c_uint8))

        parity_ptrs = (ctypes.POINTER(ctypes.c_uint8) * (n - k))()
        parity_bufs = [(ctypes.c_uint8 * block_sz)() for _ in range(n - k)]
        for i in range(n - k):
            parity_ptrs[i] = ctypes.cast(parity_bufs[i], ctypes.POINTER(ctypes.c_uint8))

        if lib.fec_encode_simd(fec_p, prim_ptrs, parity_ptrs, block_sz) != 0:
            raise RuntimeError("fec_encode_simd failed")

        for j in range(k, n):
            got = shards[j]
            expect = bytes(parity_bufs[j - k][: len(got)])
            if got != expect:
                raise AssertionError(f"parity fragment {j} does not match zfex encode")
    finally:
        lib.fec_free(fec_p)


def parse_fragment_nonce(pkt: bytes) -> tuple[int, int]:
    body = pkt[WRXFWD_SIZE:]
    if len(body) < WBLOCK_HDR_SIZE:
        raise ValueError("data datagram too short for block header")
    (nonce,) = struct.unpack(">Q", body[1:9])
    return (nonce >> 8), (nonce & 0xFF)


def verify_case(lib, zfex, case_dir: Path, spec: dict[str, int | str]) -> None:
    meta = json.loads((case_dir / "meta.json").read_text())
    if int(meta["k"]) != int(spec["k"]) or int(meta["n"]) != int(spec["n"]):
        raise AssertionError(
            f"{case_dir.name}: meta k/n mismatch got {meta['k']}/{meta['n']} "
            f"expected {spec['k']}/{spec['n']}"
        )
    if int(meta["epoch"]) != 0 or int(meta["link_id"]) != 0 or int(meta["radio_port"]) != 0:
        raise AssertionError(
            f"{case_dir.name}: expected epoch/link_id/radio_port = 0/0/0 in meta"
        )
    for port_key in ("input_port", "debug_port"):
        if port_key not in meta or int(meta[port_key]) <= 0 or int(meta[port_key]) > 65535:
            raise AssertionError(f"{case_dir.name}: invalid or missing {port_key} in meta")

    want_payload_specs = expected_payload_specs(spec)
    if meta.get("payloads") != want_payload_specs:
        raise AssertionError(
            f"{case_dir.name}: payload spec mismatch in meta, got {meta.get('payloads')!r}"
        )
    expected_payloads = [
        payload_from_seed(int(p["seed"]), int(p["len"])) for p in want_payload_specs
    ]
    expected_channel_id = (int(meta["link_id"]) << 8) + int(meta["radio_port"])

    rx_sk, tx_pk = load_rx_keys(case_dir / "gs.key")
    packets = read_packets(case_dir / "packets.wfbv")
    if not packets:
        raise AssertionError(f"{case_dir.name}: no packets captured")

    session_key: bytes | None = None
    saw_session = False
    data_packets: list[bytes] = []

    for pkt in packets:
        if len(pkt) < WRXFWD_SIZE:
            raise AssertionError(f"{case_dir.name}: short datagram ({len(pkt)} bytes)")
        body = pkt[WRXFWD_SIZE:]
        if not body:
            continue
        if body[0] == WFB_PACKET_SESSION:
            session = open_session(lib, pkt, rx_sk, tx_pk)
            saw_session = True
            if int(session["epoch"]) != int(meta["epoch"]):
                raise AssertionError(
                    f"{case_dir.name}: session epoch {session['epoch']} != {meta['epoch']}"
                )
            if int(session["channel_id"]) != expected_channel_id:
                raise AssertionError(
                    f"{case_dir.name}: session channel_id {session['channel_id']} "
                    f"!= {expected_channel_id}"
                )
            if int(session["k"]) != int(spec["k"]) or int(session["n"]) != int(spec["n"]):
                raise AssertionError(
                    f"{case_dir.name}: session k/n {session['k']}/{session['n']} "
                    f"!= {spec['k']}/{spec['n']}"
                )
            if int(session["fec_type"]) != WFB_FEC_VDM_RS:
                raise AssertionError(
                    f"{case_dir.name}: session fec_type {session['fec_type']} != {WFB_FEC_VDM_RS}"
                )
            session_key = session["session_key"]
        elif body[0] == WFB_PACKET_DATA:
            data_packets.append(pkt)

    if not saw_session or session_key is None:
        raise AssertionError(f"{case_dir.name}: no decrypted session")
    if not data_packets:
        raise AssertionError(f"{case_dir.name}: no data packets captured")

    fragments_by_block: dict[int, dict[int, bytes]] = {}
    for pkt in data_packets:
        dec = decrypt_data(lib, pkt, session_key)
        if dec is None:
            raise AssertionError(f"{case_dir.name}: failed to decrypt a data packet")

        block_idx, fragment_idx = parse_fragment_nonce(pkt)
        if fragment_idx >= int(spec["n"]):
            raise AssertionError(
                f"{case_dir.name}: fragment index {fragment_idx} out of range for n={spec['n']}"
            )
        block = fragments_by_block.setdefault(block_idx, {})
        if fragment_idx in block:
            raise AssertionError(
                f"{case_dir.name}: duplicate fragment block={block_idx} idx={fragment_idx}"
            )
        block[fragment_idx] = dec

    full_fragment_set = set(range(int(spec["n"])))
    if not any(set(frags.keys()) == full_fragment_set for frags in fragments_by_block.values()):
        have = sorted(
            (blk, sorted(frags.keys())) for blk, frags in fragments_by_block.items()
        )
        raise AssertionError(
            f"{case_dir.name}: no block has all fragment indices 0..{int(spec['n']) - 1}; got {have}"
        )

    block0 = fragments_by_block.get(0)
    if block0 is None:
        raise AssertionError(f"{case_dir.name}: no block 0 in capture")

    k = int(spec["k"])
    n = int(spec["n"])
    for i in range(k):
        user = cleartext_user_payload(block0[i])
        if user is None:
            raise AssertionError(f"{case_dir.name}: block0 fragment {i} has no user payload")
        if user != expected_payloads[i]:
            raise AssertionError(
                f"{case_dir.name}: block0 fragment {i} payload mismatch "
                f"(len {len(user)} vs expected {len(expected_payloads[i])})"
            )

    verify_block0_fec(zfex, k, n, block0)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(f"usage: {argv[0]} OUT_DIR", file=sys.stderr)
        return 2
    out = Path(argv[1])
    index = json.loads((out / "index.json").read_text())
    got_cases = index.get("cases")
    want_cases = [spec["name"] for spec in EXPECTED_CASES]
    if got_cases != want_cases:
        raise AssertionError(
            f"index.json cases mismatch: got {got_cases!r} expected {want_cases!r}"
        )

    lib = _load_sodium()
    zfex = _load_zfex()
    for name in want_cases:
        print(f"verify {name}", flush=True)
        verify_case(lib, zfex, out / name, EXPECTED_BY_NAME[name])
    print(f"verified {len(want_cases)} vector case(s)", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv))
    except Exception as exc:
        print(f"wfb_vector_check: {exc}", flush=True)
        raise