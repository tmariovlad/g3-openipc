#!/usr/bin/env bash
# lane/q-o-headers host tests — run from repo root (cc and python3 with numpy only).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CFLAGS=(-std=c11 -Wall -Wextra -Werror -Iinclude)
TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

WIRE_TEST="$TMPDIR/oipc_wire_test"
WIRE_PROBE="$TMPDIR/oipc_wire_probe"

cc "${CFLAGS[@]}" test/oipc_wire_test.c service/oipc_wire.c -o "$WIRE_TEST"
cc "${CFLAGS[@]}" test/oipc_wire_probe.c service/oipc_wire.c -o "$WIRE_PROBE"

"$WIRE_TEST"

export WIRE_PROBE
python3 - <<'PY'
import os
import struct
import subprocess

import numpy as np

probe = os.environ["WIRE_PROBE"]


def run_probe(*args: str) -> dict[str, str]:
    out = subprocess.check_output([probe, *args], text=True)
    fields: dict[str, str] = {}
    for line in out.splitlines():
        key, _, value = line.partition("=")
        fields[key] = value
    return fields


WLAN = 1
ANT = (0, 1, 255, 255)
RSSI = (-50, -127, -127, -127)
NOISE = (10, 127, 127, 127)
FREQ = 5180
MCS = 7
BW = 80

wire = struct.pack(
    ">B4B4b4bHBB",
    WLAN,
    *ANT,
    *RSSI,
    *NOISE,
    FREQ,
    MCS,
    BW,
)
assert len(wire) == 17

decoded = run_probe("wrxfwd", wire.hex())
assert decoded["status"] == "OK"
assert int(decoded["wlan_idx"]) == WLAN
assert int(decoded["freq_mhz"]) == FREQ
assert int(decoded["mcs_index"]) == MCS
assert int(decoded["bandwidth"]) == BW
assert int(decoded["rssi0"]) == RSSI[0]

arr = np.frombuffer(wire, dtype=np.uint8)
assert arr.shape == (17,)
freq_be = (int(arr[13]) << 8) | int(arr[14])
assert freq_be == FREQ

link_id = 0x12345
port = 0x78
ch = run_probe("channel_id", hex(link_id), hex(port))
assert int(ch["channel_id"], 16) == ((link_id << 8) | port)

# wfb-ng wifibroadcast.hpp: channel_id at ether offsets 0x0c and 0x12
channel_id = (link_id << 8) | port
frame = bytearray(28)
frame[0:2] = bytes([0x08, 0x01])
frame[4:10] = b"\xff\xff\xff\xff\xff\xff"
frame[10:12] = bytes([0x57, 0x42])
frame[12:16] = struct.pack(">I", channel_id)
frame[16:18] = bytes([0x57, 0x42])
frame[18:22] = struct.pack(">I", channel_id)
frame[24:28] = b"pyok"

m = run_probe("ieee_match", hex(channel_id), frame.hex())
assert m["status"] == "OK"

frame_rts = bytearray(frame)
frame_rts[0] = 0xB4
assert run_probe("ieee_match", hex(channel_id), frame_rts.hex())["status"] == "OK"

bad_dst = bytearray(frame)
bad_dst[18:22] = struct.pack(">I", channel_id + 1)
assert run_probe("ieee_match", hex(channel_id), bad_dst.hex())["status"] == "BAD_CHANNEL"

bad_mac2 = bytearray(frame)
bad_mac2[11] = 0x00
assert run_probe("ieee_match", hex(channel_id), bad_mac2.hex())["status"] == "BAD_MAC"

bad_fc1 = bytearray(frame)
bad_fc1[1] = 0x02
assert run_probe("ieee_match", hex(channel_id), bad_fc1.hex())["status"] == "BAD_FRAME"

foreign = bytearray(frame)
foreign[0] = 0xAA
assert run_probe("ieee_match", hex(channel_id), foreign.hex())["status"] == "BAD_FRAME"

hdr_only = bytes(frame[:24])
assert run_probe("ieee_match", hex(channel_id), hdr_only.hex())["status"] == "OK"
assert run_probe("ieee_payload", hex(channel_id), hdr_only.hex())["status"] == "BAD_FRAME"

p = run_probe("ieee_payload", hex(channel_id), frame.hex())
assert p["status"] == "OK"
assert int(p["payload_len"]) == 4

print("oipc_wire_py: ok")
PY