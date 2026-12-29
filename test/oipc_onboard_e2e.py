#!/usr/bin/env python3
"""End-to-end: OFDM vector -> oipc_onboard -> oipc_rx payload oracle."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import argparse
import importlib.util
import json
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
WRXFWD_SIZE = 17
WFB_PACKET_DATA = 0x1
FIQ1_HDR_FMT = "<IHHIIBBBBiQQQQ8s"
FIQ1_HDR_SIZE = 64
TEST_TIMEOUT = 300
ONBOARD_WAIT_TIMEOUT = 60
ONBOARD_WIFI_CH = 149
ONBOARD_FREQ_MHZ = 5745
WFB_CASE_NAME = "k2_n5_s512"


def _load_ofdm_tool():
    spec = importlib.util.spec_from_file_location("make_ofdm_vectors", ROOT / "tools" / "make_ofdm_vectors.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def parse_onboard_stats(log: str) -> tuple[int, int]:
    m_fwd = re.search(r"forwarded=(\d+)", log)
    m_flt = re.search(r"filtered=(\d+)", log)
    forwarded = int(m_fwd.group(1)) if m_fwd else -1
    filtered = int(m_flt.group(1)) if m_flt else -1
    return forwarded, filtered


def transport_stats_line(log: str) -> str:
    for line in log.splitlines():
        if "transport" in line and "bursts=" in line:
            return line.strip()
    m = re.search(r"sdr: ch=\d+.*bursts=\d+", log)
    return m.group(0).strip() if m else ""


def emit_onboard_diagnostics(log: str) -> None:
    if not log.strip():
        return
    transport = transport_stats_line(log)
    if transport:
        sys.stderr.write(transport + "\n")
    for line in log.splitlines():
        if "forwarded=" in line or "send_fail=" in line:
            sys.stderr.write(line.strip() + "\n")


def fail_e2e(message: str, onb_log: str) -> None:
    emit_onboard_diagnostics(onb_log)
    extra = transport_stats_line(onb_log)
    if extra:
        raise AssertionError(f"{message}; {extra}")
    raise AssertionError(message)


def expected_payloads_from_meta(meta_path: Path) -> list[bytes]:
    meta = json.loads(meta_path.read_text())
    out: list[bytes] = []
    for spec in meta["payloads"]:
        seed = int(spec["seed"])
        plen = int(spec["len"])
        rng = np.random.Generator(np.random.PCG64(seed & ((1 << 64) - 1)))
        if plen == 0:
            out.append(b"")
        else:
            out.append(rng.integers(0, 256, plen, dtype=np.uint8).tobytes())
    return out


def read_packets(path: Path) -> list[bytes]:
    magic = b"WFBV1\x00"
    data = path.read_bytes()
    if not data.startswith(magic):
        raise ValueError("bad wfbv")
    off = len(magic)
    out: list[bytes] = []
    while off < len(data):
        (ln,) = struct.unpack_from(">I", data, off)
        off += 4
        out.append(data[off : off + ln])
        off += ln
    return out


def fragment_index(pkt: bytes) -> int:
    body = pkt[WRXFWD_SIZE:]
    (nonce,) = struct.unpack(">Q", body[1:9])
    return int(nonce & 0xFF)


def merge_fiq1(frame_paths: list[Path], out_path: Path) -> None:
    if not frame_paths:
        raise ValueError("no frames")
    first = frame_paths[0].read_bytes()
    if len(first) < FIQ1_HDR_SIZE:
        raise ValueError("short fiq1")
    hdr = first[:FIQ1_HDR_SIZE]
    body_parts = [first[FIQ1_HDR_SIZE:]]
    # FIQ1 index 10 is total_samples; index 9 is gain_db (20); index 7 is antenna mask.
    # Summing index 9 as total_samples caused bursts=0 in e2e.
    total_samples = struct.unpack(FIQ1_HDR_FMT, hdr)[10]
    for fp in frame_paths[1:]:
        blob = fp.read_bytes()
        if len(blob) <= FIQ1_HDR_SIZE:
            continue
        body_parts.append(blob[FIQ1_HDR_SIZE:])
        total_samples += struct.unpack(FIQ1_HDR_FMT, blob[:FIQ1_HDR_SIZE])[10]
    merged_hdr = bytearray(hdr)
    struct.pack_into("<Q", merged_hdr, 24, total_samples)
    out_path.write_bytes(bytes(merged_hdr) + b"".join(body_parts))


def bind_ephemeral() -> tuple[socket.socket, int]:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", 0))
    return sock, int(sock.getsockname()[1])


def ephemeral_port() -> int:
    sock, port = bind_ephemeral()
    sock.close()
    return port


def distinct_ports() -> tuple[int, int]:
    a = ephemeral_port()
    b = ephemeral_port()
    while b == a:
        b = ephemeral_port()
    return a, b


def capture_udp(port: int, done: threading.Event, out: list[bytes]) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", port))
    sock.settimeout(0.05)
    while not done.is_set():
        try:
            out.append(sock.recvfrom(65535)[0])
        except socket.timeout:
            continue
    while True:
        try:
            out.append(sock.recvfrom(65535)[0])
        except OSError:
            break
    sock.close()


def stop_proc(proc: subprocess.Popen[bytes]) -> None:
    if proc.poll() is None:
        proc.terminate()
    try:
        proc.wait(timeout=3.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=1.0)


def run_pipeline(
    *,
    onboard: Path,
    oipc_rx: Path,
    gs_key: Path,
    iq_path: Path,
    channel_id: int,
    link_id: int,
    radio_port: int,
    agg_port: int,
    client_port: int,
    wrong_key: bool,
) -> tuple[list[bytes], str]:
    key = gs_key
    if wrong_key:
        key = gs_key.parent / "bad_gs.key"
        if not key.is_file():
            junk = gs_key.read_bytes()
            key.write_bytes(junk[::-1])

    captured: list[bytes] = []
    done = threading.Event()
    cap_t = threading.Thread(target=capture_udp, args=(client_port, done, captured), daemon=True)
    cap_t.start()

    rx = subprocess.Popen(
        [
            str(oipc_rx),
            "-a",
            str(agg_port),
            "-K",
            str(key),
            "-c",
            "127.0.0.1",
            "-u",
            str(client_port),
            "-e",
            "0",
            "-i",
            str(link_id),
            "-p",
            str(radio_port),
            "-T",
            "0",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    onb_log = ""
    try:
        time.sleep(0.25)
        if rx.poll() is not None:
            err = rx.stderr.read() if rx.stderr else b""
            raise AssertionError(f"oipc_rx exited early: {err.decode(errors='replace')}")

        ch_hex = f"{channel_id:08x}"
        onb = subprocess.Popen(
            [
                str(onboard),
                "--channel-id",
                ch_hex,
                "--wifi-channel",
                str(ONBOARD_WIFI_CH),
                "--width",
                "10",
                "--udp-port",
                str(agg_port),
                "--iq-file",
                str(iq_path),
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        try:
            rc = onb.wait(timeout=ONBOARD_WAIT_TIMEOUT)
        except subprocess.TimeoutExpired:
            stop_proc(onb)
            err = onb.stderr.read() if onb.stderr else b""
            onb_log = err.decode(errors="replace")
            fail_e2e("oipc_onboard wait timed out", onb_log)
        err = onb.stderr.read() if onb.stderr else b""
        onb_log = err.decode(errors="replace")
        if rc != 0:
            fail_e2e(f"oipc_onboard exit {rc}", onb_log)

        time.sleep(0.35)
    finally:
        stop_proc(rx)
        done.set()
        cap_t.join(timeout=2.0)
    return captured, onb_log


def build_case(
    work: Path,
    wfb_case: Path,
    *,
    drop_data_frag: int | None,
    foreign_cid: int | None,
) -> tuple[Path, list[bytes]]:
    work.mkdir(parents=True, exist_ok=True)
    meta_path = wfb_case / "meta.json"
    meta = json.loads(meta_path.read_text())
    ofdm_out = work / "ofdm"
    m = _load_ofdm_tool()
    argv = argparse.Namespace(
        seed=42,
        link_id=int(meta["link_id"]),
        radio_port=int(meta["radio_port"]),
        mcs=2,
        freq_mhz=ONBOARD_FREQ_MHZ,
        fmt=4,
        snr_db=28.0,
        cfo_hz=0.0,
        amp_scale=100.0,
        lead_gap=640,
        trail_gap=320,
        scrambler_seed=0x5D,
    )
    m.process_wfb_dir(wfb_case, ofdm_out, argv)

    index = json.loads((ofdm_out / "index.json").read_text())
    frame_ids = index["frames"]
    pkts = read_packets(wfb_case / "packets.wfbv")
    drop_idxs: set[int] = set()
    if drop_data_frag is not None:
        for i, pkt in enumerate(pkts):
            if len(pkt) > WRXFWD_SIZE and pkt[WRXFWD_SIZE] == WFB_PACKET_DATA:
                if fragment_index(pkt) == drop_data_frag:
                    drop_idxs.add(i)
        if not drop_idxs:
            raise ValueError(f"no wfb data fragment index {drop_data_frag} to drop")

    paths: list[Path] = []
    for fid in frame_ids:
        fmeta = json.loads((ofdm_out / fid / "meta.json").read_text())
        pkt_i = int(fmeta["packet_index"])
        if pkt_i in drop_idxs:
            continue
        paths.append(ofdm_out / fid / "capture.fiq1")

    if foreign_cid is not None:
        foreign_air = bytes(range(16, 16 + 48))
        psdu = m.build_psdu(foreign_air, foreign_cid, 99)
        iq, total, _, _ = m.synthesize_capture(
            psdu,
            2,
            scrambler_seed=0x5D,
            snr_db=28.0,
            cfo_hz=0.0,
            amp_scale=100.0,
            fmt=4,
            lead_gap=640,
            trail_gap=320,
            rng=np.random.default_rng(99),
        )
        foreign = work / "foreign.fiq1"
        m.write_fiq1(foreign, iq, total, ONBOARD_FREQ_MHZ, 4, m.FIQ1_FLAG_SYNTH | m.FIQ1_FLAG_HT10)
        paths.insert(1, foreign)

    if not paths:
        raise ValueError("no OFDM frames for wfb packets")
    merged = work / "stream.fiq1"
    merge_fiq1(paths, merged)
    expected = expected_payloads_from_meta(meta_path)
    return merged, expected


def main() -> int:
    signal.alarm(TEST_TIMEOUT)
    ap = argparse.ArgumentParser()
    ap.add_argument("work_dir")
    ap.add_argument("onboard_bin")
    ap.add_argument("oipc_rx_bin")
    ap.add_argument("vectors_dir", help="make_vectors.sh output tree")
    args = ap.parse_args()
    work = Path(args.work_dir)
    wfb_case = Path(args.vectors_dir) / WFB_CASE_NAME
    if not wfb_case.is_dir():
        raise SystemExit(f"missing {WFB_CASE_NAME} under {args.vectors_dir}")

    iq, expected = build_case(
        work,
        wfb_case,
        drop_data_frag=None,
        foreign_cid=None,
    )
    agg_port1, client_port = distinct_ports()
    got, onb_log = run_pipeline(
        onboard=Path(args.onboard_bin),
        oipc_rx=Path(args.oipc_rx_bin),
        gs_key=wfb_case / "gs.key",
        iq_path=iq,
        channel_id=0,
        link_id=0,
        radio_port=0,
        agg_port=agg_port1,
        client_port=client_port,
        wrong_key=False,
    )
    if got != expected:
        fail_e2e(f"in_order: expected {len(expected)} payloads got {len(got)}", onb_log)
    print("ok in_order", flush=True)

    iq2, expected2 = build_case(
        work / "fec",
        wfb_case,
        drop_data_frag=1,
        foreign_cid=None,
    )
    agg_port2, client_port2 = distinct_ports()
    got2, _onb2 = run_pipeline(
        onboard=Path(args.onboard_bin),
        oipc_rx=Path(args.oipc_rx_bin),
        gs_key=wfb_case / "gs.key",
        iq_path=iq2,
        channel_id=0,
        link_id=0,
        radio_port=0,
        agg_port=agg_port2,
        client_port=client_port2,
        wrong_key=False,
    )
    if got2 != expected2:
        fail_e2e("fec recovery payload mismatch", _onb2)
    print("ok fec_recovery", flush=True)

    iq3, expected3 = build_case(
        work / "foreign",
        wfb_case,
        drop_data_frag=None,
        foreign_cid=0x00FF00FF,
    )
    agg_port3, client_port3 = distinct_ports()
    got3, onb3 = run_pipeline(
        onboard=Path(args.onboard_bin),
        oipc_rx=Path(args.oipc_rx_bin),
        gs_key=wfb_case / "gs.key",
        iq_path=iq3,
        channel_id=0,
        link_id=0,
        radio_port=0,
        agg_port=agg_port3,
        client_port=client_port3,
        wrong_key=False,
    )
    fwd3, flt3 = parse_onboard_stats(onb3)
    if got3 != expected3:
        fail_e2e("foreign frame changed accepted payloads", onb3)
    if flt3 < 1:
        fail_e2e(f"foreign MPDU should be filtered at oipc_onboard (filtered={flt3})", onb3)
    if fwd3 < 5:
        fail_e2e(f"k2_n5 FEC block should forward data MPDUs (forwarded={fwd3})", onb3)
    print("ok foreign_dropped", flush=True)

    iq4, _ = build_case(
        work / "badkey",
        wfb_case,
        drop_data_frag=None,
        foreign_cid=None,
    )
    agg_port4, client_port4 = distinct_ports()
    got4, onb4 = run_pipeline(
        onboard=Path(args.onboard_bin),
        oipc_rx=Path(args.oipc_rx_bin),
        gs_key=wfb_case / "gs.key",
        iq_path=iq4,
        channel_id=0,
        link_id=0,
        radio_port=0,
        agg_port=agg_port4,
        client_port=client_port4,
        wrong_key=True,
    )
    fwd4, _flt4 = parse_onboard_stats(onb4)
    if got4:
        fail_e2e("wrong key should emit no payloads from oipc_rx", onb4)
    if fwd4 < 1:
        fail_e2e(f"wrong key: onboard should still forward datagrams (forwarded={fwd4})", onb4)
    print("ok wrong_key", flush=True)
    print("oipc_onboard_e2e passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())