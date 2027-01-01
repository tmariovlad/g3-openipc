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
ROOT = Path(__file__).resolve().parent.parent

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


def data_nonce(pkt: bytes) -> int:
    nonce = struct.unpack(">Q", pkt[WRXFWD_SIZE + 1 : WRXFWD_SIZE + 9])[0]
    return int(nonce)


def fragment_index(pkt: bytes) -> int:
    nonce = data_nonce(pkt)
    return int(nonce & 0xFF)


def block_index(pkt: bytes) -> int:
    return data_nonce(pkt) >> 8


def make_payload(seed: int, length: int) -> bytes:
    rng = np.random.Generator(np.random.PCG64(seed & ((1 << 64) - 1)))
    if length == 0:
        return b""
    return rng.integers(0, 256, length, dtype=np.uint8).tobytes()


def payload_from_specs(specs: list[dict[str, int]]) -> list[bytes]:
    out: list[bytes] = []
    for spec in specs:
        out.append(make_payload(int(spec["seed"]), int(spec["len"])))
    return out


def payload_from_meta(case_dir: Path) -> list[bytes]:
    meta = json.loads((case_dir / "meta.json").read_text())
    return payload_from_specs(meta["payloads"])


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


def stop_proc_with_stderr(proc: subprocess.Popen[bytes]) -> str:
    if proc.poll() is None:
        proc.terminate()
    try:
        _, stderr_data = proc.communicate(timeout=2.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, stderr_data = proc.communicate(timeout=1.0)
    if not stderr_data:
        return ""
    return stderr_data.decode(errors="replace")


def run_feed(
    rx_bin: Path,
    gs_key: Path,
    packets: list[bytes],
    out_port: int,
    *,
    block_timeout_ms: int = 0,
    send_plan: list[tuple[float, bytes]] | None = None,
    post_wait_s: float = 0.25,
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
        str(block_timeout_ms),
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.08)

    if send_plan is None:
        send_plan = [(0.001, pkt) for pkt in packets]

    send_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for delay_s, pkt in send_plan:
        if delay_s > 0:
            time.sleep(delay_s)
        send_sock.sendto(pkt, ("127.0.0.1", agg_port))
    send_sock.close()

    time.sleep(post_wait_s)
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


def assert_expected(case: str, scenario: str, got: list[bytes], expected: list[bytes]) -> None:
    if len(got) != len(expected):
        raise AssertionError(
            f"{case}/{scenario}: expected {len(expected)} payloads got {len(got)}"
        )
    for i, (actual, want) in enumerate(zip(got, expected)):
        if actual != want:
            raise AssertionError(
                f"{case}/{scenario}: payload {i} len {len(actual)} != expected {len(want)}"
            )


def run_scenario(
    case: str,
    scenario: str,
    wfb_rx: Path,
    oipc_rx: Path,
    gs_key: Path,
    packets: list[bytes],
    *,
    expected: list[bytes] | None = None,
    block_timeout_ms: int = 0,
    send_plan: list[tuple[float, bytes]] | None = None,
    post_wait_s: float = 0.25,
) -> None:
    out_sock_wfb, out_port_wfb = bind_ephemeral()
    out_sock_wfb.close()
    out_sock_oipc, out_port_oipc = bind_ephemeral()
    out_sock_oipc.close()

    wfb_out = run_feed(
        wfb_rx,
        gs_key,
        packets,
        out_port_wfb,
        block_timeout_ms=block_timeout_ms,
        send_plan=send_plan,
        post_wait_s=post_wait_s,
    )
    oipc_out = run_feed(
        oipc_rx,
        gs_key,
        packets,
        out_port_oipc,
        block_timeout_ms=block_timeout_ms,
        send_plan=send_plan,
        post_wait_s=post_wait_s,
    )
    compare_outputs(case, scenario, wfb_out, oipc_out)

    if expected is not None:
        assert_expected(case, scenario, wfb_out, expected)
        assert_expected(case, scenario, oipc_out, expected)
    print(f"ok {case}/{scenario} ({len(wfb_out)} payloads)", flush=True)


def capture_wfb_tx_feed(
    wfb_tx: Path,
    drone_key: Path,
    payloads: list[bytes],
    k: int,
    n: int,
    drain_every: int = 1,
) -> tuple[bytes, list[bytes]]:
    """`drain_every`: looking for packets takes 0.2 s each time, too long after each one of a film"""
    guard = ROOT / "tools" / "run_wfb_tx_guard.sh"
    if not guard.is_file():
        raise AssertionError(f"missing guard script: {guard}")

    debug_sock, debug_port = bind_ephemeral()
    input_probe, input_port = bind_ephemeral()
    input_probe.close()
    debug_sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    debug_sock.settimeout(0.2)

    cmd = [
        "bash",
        str(guard),
        str(wfb_tx),
        "-D",
        str(debug_port),
        "-K",
        str(drone_key),
        "-k",
        str(k),
        "-n",
        str(n),
        "-u",
        str(input_port),
        "-e",
        "0",
        "-p",
        "0",
        "-l",
        "60000",
        "vectordummy",
    ]
    tx = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    time.sleep(0.08)
    if tx.poll() is not None:
        err = stop_proc_with_stderr(tx)
        raise AssertionError(f"wfb_tx exited early: {err}")

    expected_data = ((len(payloads) + k - 1) // k) * n
    session_holder: list[bytes | None] = [None]
    data_pkts: list[bytes] = []

    def drain_debug() -> None:
        while True:
            try:
                pkt, _ = debug_sock.recvfrom(65535)
            except (socket.timeout, BlockingIOError, OSError):
                return
            if len(pkt) <= WRXFWD_SIZE:
                continue
            ptype = pkt[WRXFWD_SIZE]
            if ptype == WFB_PACKET_SESSION:
                session_holder[0] = pkt
            elif ptype == WFB_PACKET_DATA:
                data_pkts.append(pkt)

    send_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for sent, payload in enumerate(payloads, 1):
        send_sock.sendto(payload, ("127.0.0.1", input_port))
        if sent % drain_every == 0:
            drain_debug()
        time.sleep(0.001)
    send_sock.close()

    deadline = time.monotonic() + max(8.0, len(payloads) * 0.04)
    while time.monotonic() < deadline:
        if session_holder[0] is not None and len(data_pkts) >= expected_data:
            break
        drain_debug()

    session_pkt = session_holder[0]

    debug_sock.close()
    stop_proc_with_stderr(tx)

    if session_pkt is None:
        raise AssertionError("failed to capture session packet from wfb_tx")
    if len(data_pkts) < expected_data:
        raise AssertionError(
            f"captured {len(data_pkts)} data packets, expected at least {expected_data}"
        )
    return session_pkt, data_pkts[:expected_data]


def split_blocks(data: list[bytes], n: int) -> list[list[bytes]]:
    blocks: dict[int, list[bytes]] = {}
    for pkt in data:
        blocks.setdefault(block_index(pkt), []).append(pkt)
    out: list[list[bytes]] = []
    for idx in sorted(blocks):
        block = sorted(blocks[idx], key=fragment_index)
        if len(block) != n:
            raise AssertionError(f"block {idx} has {len(block)} fragment(s), expected {n}")
        out.append(block)
    return out


def expected_hole_block0(payloads: list[bytes], k: int) -> list[bytes]:
    """Payloads emitted when block 0 has only data fragments 0 and 2 (k >= 3)."""
    if k < 3:
        raise AssertionError("hole block 0 needs k >= 3")
    return [payloads[0], payloads[2]]


def expected_after_hole_block0(payloads: list[bytes], k: int) -> list[bytes]:
    """Hole partial block 0 then every payload from block 1 onward."""
    return expected_hole_block0(payloads, k) + payloads[k:]


def expected_hole_ring_overflow(payloads: list[bytes], k: int) -> list[bytes]:
    """Every block has only data fragments 0 and 2; ring evicts blocks 0 and 1."""
    if k < 3:
        raise AssertionError("hole ring overflow needs k >= 3")
    return [payloads[0], payloads[2], payloads[k], payloads[k + 2]]


def make_payload_batch(seed_base: int, lengths: list[int], count: int) -> list[bytes]:
    out: list[bytes] = []
    for i in range(count):
        out.append(make_payload(seed_base + i, lengths[i % len(lengths)]))
    return out


def run_multiblock_scenarios(
    vectors: Path,
    wfb_rx: Path,
    oipc_rx: Path,
    wfb_tx: Path,
) -> None:
    case_dir = vectors / "k4_n8_s3993"
    meta = json.loads((case_dir / "meta.json").read_text())
    k = int(meta["k"])
    n = int(meta["n"])
    gs_key = case_dir / "gs.key"
    drone_key = case_dir / "drone.key"

    payloads_a = make_payload_batch(90000, [31, 0, 7, 64, 19, 2, 53, 11, 0, 23, 5, 41], k * 3)
    session_a, data_a = capture_wfb_tx_feed(wfb_tx, drone_key, payloads_a, k, n)
    blocks_a = split_blocks(data_a, n)
    if len(blocks_a) < 3:
        raise AssertionError("need at least 3 data blocks for multiblock scenarios")
    b0, b1, b2 = blocks_a[0], blocks_a[1], blocks_a[2]

    run_scenario(
        "multiblock",
        "reorder_across_blocks",
        wfb_rx,
        oipc_rx,
        gs_key,
        [session_a, b0[0], b0[1], b1[0], b1[1], *b0[2:], *b1[2:], *b2],
        expected=payloads_a,
    )

    run_scenario(
        "multiblock",
        "hole_then_b1",
        wfb_rx,
        oipc_rx,
        gs_key,
        [session_a, b0[0], b0[2], *b1, *b2],
        expected=expected_after_hole_block0(payloads_a, k),
    )

    dup_idx = 1 if len(b0) > 1 else 0
    run_scenario(
        "multiblock",
        "duplicate_preclose",
        wfb_rx,
        oipc_rx,
        gs_key,
        [session_a, *b0[: dup_idx + 1], b0[dup_idx], *b0[dup_idx + 1 :], *b1, *b2],
        expected=payloads_a,
    )

    timeout_plan: list[tuple[float, bytes]] = [
        (0.0, session_a),
        (0.001, b0[0]),
        (0.001, b0[2]),
        (0.12, b0[1]),
    ]
    for pkt in b0[3:]:
        timeout_plan.append((0.001, pkt))
    for pkt in b1 + b2:
        timeout_plan.append((0.001, pkt))
    run_scenario(
        "multiblock",
        "hole_timeout",
        wfb_rx,
        oipc_rx,
        gs_key,
        [],
        block_timeout_ms=40,
        send_plan=timeout_plan,
        post_wait_s=0.35,
        expected=expected_after_hole_block0(payloads_a, k),
    )

    payloads_b = make_payload_batch(91000, [13, 29, 0, 47, 5, 9, 33, 1], k * 2)
    session_b, data_b = capture_wfb_tx_feed(wfb_tx, drone_key, payloads_b, k, n)
    if session_a == session_b:
        raise AssertionError("wfb_tx reused the same session packet unexpectedly")
    blocks_b = split_blocks(data_b, n)
    if len(blocks_b) < 2:
        raise AssertionError("need at least 2 blocks for session change scenario")
    run_scenario(
        "multiblock",
        "hole_session_change",
        wfb_rx,
        oipc_rx,
        gs_key,
        [session_a, b0[0], b0[2], session_b, *blocks_b[0], *blocks_b[1]],
        expected=expected_hole_block0(payloads_a, k) + payloads_b,
    )

    ring_blocks = 42
    payloads_ring = make_payload_batch(
        93000, [17, 3, 44, 0, 8, 22, 61, 5, 14, 29], k * ring_blocks
    )
    session_ring, data_ring = capture_wfb_tx_feed(
        wfb_tx, drone_key, payloads_ring, k, n
    )
    blocks_ring = split_blocks(data_ring, n)
    if len(blocks_ring) < ring_blocks:
        raise AssertionError(
            f"need {ring_blocks} blocks for ring overflow, got {len(blocks_ring)}"
        )
    ring_feed: list[bytes] = [session_ring]
    for bi in range(ring_blocks):
        ring_feed.append(blocks_ring[bi][0])
        ring_feed.append(blocks_ring[bi][2])
    run_scenario(
        "multiblock",
        "hole_ring_overflow",
        wfb_rx,
        oipc_rx,
        gs_key,
        ring_feed,
        block_timeout_ms=0,
        expected=expected_hole_ring_overflow(payloads_ring, k),
    )


def check_log_line(vectors: Path, oipc_rx: Path) -> None:
    """After ten seconds the log says what came in, and whether the key is another air unit's."""
    own = vectors / CASES[2]
    others = [vectors / c / "gs.key" for c in CASES]
    own_key = own / "gs.key"
    wrong_key = next((k for k in others if k.read_bytes() != own_key.read_bytes()), None)
    if wrong_key is None:
        raise AssertionError("every vector case has the same key")
    session, data = split_session_data(read_packets(own / "packets.wfbv"))

    runs = []
    for key in (own_key, wrong_key):
        probe, port = bind_ephemeral()
        probe.close()
        out_sock, out_port = bind_ephemeral()
        cmd = [str(oipc_rx), "-a", str(port), "-K", str(key), "-c", "127.0.0.1", "-u", str(out_port)]
        cmd += ["-e", "0", "-i", "0", "-p", "0"]
        proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        runs.append((proc, port, out_sock))
    time.sleep(0.2)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as send_sock:
        for _, port, _ in runs:
            for pkt in [session, *data]:
                send_sock.sendto(pkt, ("127.0.0.1", port))
        time.sleep(10.5)
        for _, port, _ in runs:
            send_sock.sendto(session, ("127.0.0.1", port))
    time.sleep(0.3)
    logs = []
    for proc, _, out_sock in runs:
        logs.append(stop_proc_with_stderr(proc))
        out_sock.close()

    hint = "gs.key does not fit"
    count = len(data) + 1  # the packet that wakes it for the line is not in the line yet
    if f"packets={count} sessions=1 bad_sessions=0 undecryptable=0 " not in logs[0] or hint in logs[0]:
        raise AssertionError(f"log with the right key: {logs[0]!r}")
    if f"packets={count} sessions=0 bad_sessions=1 undecryptable={len(data)} " not in logs[1] or hint not in logs[1]:
        raise AssertionError(f"log with another key: {logs[1]!r}")
    print("ok log line, right and wrong key", flush=True)


def main(argv: list[str]) -> int:
    if len(argv) != 5:
        print(
            f"usage: {argv[0]} VECTORS_DIR WFB_RX_BIN OIPC_RX_BIN WFB_TX_BIN",
            file=sys.stderr,
        )
        return 2
    vectors = Path(argv[1])
    wfb_rx = Path(argv[2])
    oipc_rx = Path(argv[3])
    wfb_tx = Path(argv[4])
    if not wfb_rx.is_file() or not oipc_rx.is_file() or not wfb_tx.is_file():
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
            expect_full = scen_name in {
                "in_order",
                "drop_parity",
                "drop_data",
                "duplicate",
                "reorder",
            }
            run_scenario(
                case,
                scen_name,
                wfb_rx,
                oipc_rx,
                gs_key,
                feed,
                expected=expected if expect_full else None,
            )

    run_multiblock_scenarios(vectors, wfb_rx, oipc_rx, wfb_tx)
    check_log_line(vectors, oipc_rx)

    print(f"parity ok for {len(CASES)} vector case(s) plus multiblock scenarios", flush=True)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv))
    except Exception as exc:
        print(f"oipc_rx_parity: {exc}", flush=True)
        raise