#!/usr/bin/env python3
"""Compare oipc_rx output byte-for-byte with wfb_rx -a on perturbed vector feeds."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import json
import random
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import numpy as np

MAGIC = b"WFBV1\x00"
WFB_PACKET_SESSION = 0x2
WFB_PACKET_DATA = 0x1
WRXFWD_SIZE = 17

CASES = [
    "k1_n1_s1",
    "k1_n1_s64",
    "k8_n12_s1448",
    "k4_n8_s3993",
    "k2_n5_s512",
]


def read_packets(path: Path) -> list[bytes]:
    data = path.read_bytes()
    if not data.startswith(MAGIC):
        raise ValueError(f"{path}: bad magic")
    off = len(MAGIC)
    out: list[bytes] = []
    while off < len(data):
        (ln,) = struct.unpack_from(">I", data, off)
        off += 4
        out.append(data[off : off + ln])
        off += ln
    return out


def split_session_data(packets: list[bytes]) -> tuple[bytes | None, list[bytes]]:
    session = None
    data: list[bytes] = []
    for pkt in packets:
        if len(pkt) <= WRXFWD_SIZE:
            continue
        if pkt[WRXFWD_SIZE] == WFB_PACKET_SESSION:
            session = pkt
        elif pkt[WRXFWD_SIZE] == WFB_PACKET_DATA:
            data.append(pkt)
    if session is None:
        raise ValueError("missing session packet")
    return session, data


def fragment_index(pkt: bytes) -> int:
    nonce = struct.unpack(">Q", pkt[WRXFWD_SIZE + 1 : WRXFWD_SIZE + 9])[0]
    return int(nonce & 0xFF)


def payload_from_meta(case_dir: Path) -> list[bytes]:
    meta = json.loads((case_dir / "meta.json").read_text())
    out = []
    for spec in meta["payloads"]:
        seed = int(spec["seed"]) & ((1 << 64) - 1)
        length = int(spec["len"])
        rng = np.random.Generator(np.random.PCG64(seed))
        if length == 0:
            out.append(b"")
        else:
            out.append(rng.integers(0, 256, length, dtype=np.uint8).tobytes())
    return out


def bind_ephemeral() -> tuple[socket.socket, int]:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", 0))
    port = int(sock.getsockname()[1])
    return sock, port


def capture_output(port: int, done: threading.Event, out: list[bytes]) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", port))
    sock.settimeout(0.05)
    while not done.is_set():
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            continue
        out.append(data)
    while True:
        try:
            data, _ = sock.recvfrom(65535)
        except OSError:
            break
        out.append(data)
    sock.close()


def stop_proc(proc: subprocess.Popen[bytes]) -> None:
    if proc.poll() is None:
        proc.terminate()
    try:
        proc.wait(timeout=2.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=1.0)


def run_feed(
    rx_bin: Path,
    gs_key: Path,
    packets: list[bytes],
    out_port: int,
) -> list[bytes]:
    agg_port_sock, agg_port = bind_ephemeral()
    agg_port_sock.close()

    captured: list[bytes] = []
    done = threading.Event()
    cap_thread = threading.Thread(
        target=capture_output, args=(out_port, done, captured), daemon=True
    )
    cap_thread.start()

    cmd = [
        str(rx_bin),
        "-a",
        str(agg_port),
        "-K",
        str(gs_key),
        "-c",
        "127.0.0.1",
        "-u",
        str(out_port),
        "-e",
        "0",
        "-i",
        "0",
        "-p",
        "0",
        "-T",
        "0",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.08)

    send_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for pkt in packets:
        send_sock.sendto(pkt, ("127.0.0.1", agg_port))
        time.sleep(0.001)
    send_sock.close()

    time.sleep(0.25)
    stop_proc(proc)
    done.set()
    cap_thread.join(timeout=2.0)
    return captured


def transform_identity(session: bytes, data: list[bytes]) -> list[bytes]:
    return [session, *data]


def transform_drop_parity(session: bytes, data: list[bytes]) -> list[bytes]:
    if len(data) < 2:
        return transform_identity(session, data)
    max_idx = max(fragment_index(p) for p in data)
    kept = [p for p in data if fragment_index(p) != max_idx]
    return [session, *kept]


def transform_drop_first_data(session: bytes, data: list[bytes]) -> list[bytes]:
    kept = [p for p in data if fragment_index(p) != 0]
    if len(kept) == len(data):
        return transform_identity(session, data)
    return [session, *kept]


def transform_duplicate(session: bytes, data: list[bytes]) -> list[bytes]:
    if not data:
        return [session]
    dup = data[len(data) // 2]
    return [session, *data, dup]


def transform_reorder(session: bytes, data: list[bytes]) -> list[bytes]:
    shuffled = list(data)
    rng = random.Random(42)
    rng.shuffle(shuffled)
    return [session, *shuffled]


SCENARIOS = [
    ("in_order", transform_identity),
    ("drop_parity", transform_drop_parity),
    ("drop_data", transform_drop_first_data),
    ("duplicate", transform_duplicate),
    ("reorder", transform_reorder),
]


def compare_outputs(case: str, scenario: str, wfb: list[bytes], oipc: list[bytes]) -> None:
    if wfb == oipc:
        return
    raise AssertionError(
        f"{case}/{scenario}: output mismatch\n"
        f"  wfb_rx {len(wfb)} datagram(s)\n"
        f"  oipc_rx {len(oipc)} datagram(s)"
        + (f"\n  first wfb: {wfb[0]!r}" if wfb else "")
        + (f"\n  first oipc: {oipc[0]!r}" if oipc else "")
    )


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(f"usage: {argv[0]} VECTORS_DIR WFB_RX_BIN OIPC_RX_BIN", file=sys.stderr)
        return 2
    vectors = Path(argv[1])
    wfb_rx = Path(argv[2])
    oipc_rx = Path(argv[3])
    if not wfb_rx.is_file() or not oipc_rx.is_file():
        raise SystemExit("receiver binaries missing")

    index = json.loads((vectors / "index.json").read_text())
    cases = index.get("cases", [])
    for name in CASES:
        if name not in cases:
            raise AssertionError(f"index missing case {name!r}")

    for case in CASES:
        case_dir = vectors / case
        packets = read_packets(case_dir / "packets.wfbv")
        session, data = split_session_data(packets)
        expected = payload_from_meta(case_dir)
        gs_key = case_dir / "gs.key"

        for scen_name, transform in SCENARIOS:
            if scen_name == "drop_data" and len(data) < 3:
                continue
            feed = transform(session, data)
            out_sock_wfb, out_port_wfb = bind_ephemeral()
            out_sock_wfb.close()
            out_sock_oipc, out_port_oipc = bind_ephemeral()
            out_sock_oipc.close()

            wfb_out = run_feed(wfb_rx, gs_key, feed, out_port_wfb)
            oipc_out = run_feed(oipc_rx, gs_key, feed, out_port_oipc)
            compare_outputs(case, scen_name, wfb_out, oipc_out)

            if scen_name == "in_order":
                if len(wfb_out) != len(expected):
                    raise AssertionError(
                        f"{case}: expected {len(expected)} payloads got {len(wfb_out)}"
                    )
                for i, (got, want) in enumerate(zip(wfb_out, expected)):
                    if got != want:
                        raise AssertionError(
                            f"{case}: payload {i} len {len(got)} != expected {len(want)}"
                        )
            print(f"ok {case}/{scen_name} ({len(wfb_out)} payloads)", flush=True)

    print(f"parity ok for {len(CASES)} case(s)", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv))
    except Exception as exc:
        print(f"oipc_rx_parity: {exc}", flush=True)
        raise