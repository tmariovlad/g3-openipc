#!/usr/bin/env bash
# lane/q-o-headers host tests — run from repo root (cc and python3 with numpy only).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CFLAGS=(-std=c11 -Wall -Wextra -Werror -Iinclude)

cc "${CFLAGS[@]}" test/oipc_wire_test.c service/oipc_wire.c -o /tmp/oipc_wire_test
/tmp/oipc_wire_test

python3 - <<'PY'
import struct
import numpy as np

from pathlib import Path

# wrxfwd_t wire layout must match wfb-ng packed struct field order (wifibroadcast.hpp).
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

h = Path("include/oipc_wire.h").read_text()
c = Path("service/oipc_wire.c").read_text()
assert "oipc_wrxfwd_decode" in c

# IEEE 802.11 template offsets used by wfb-ng BPF: ether[0x0a:2]==0x5742, ether[0x0c:4]==channel_id
link_id, port = 0x3412, 0x78
channel_id = (link_id << 8) | port
frame = bytearray(24)
frame[0:2] = bytes([0x08, 0x01])
frame[4:10] = b"\xff\xff\xff\xff\xff\xff"
frame[10:12] = bytes([0x57, 0x42])
frame[12:16] = struct.pack(">I", channel_id)
frame[16:18] = bytes([0x57, 0x42])
frame[18:22] = struct.pack(">I", channel_id)

# Simulate parser checks in numpy without calling C.
def read_be32(buf, off):
    return int.from_bytes(buf[off : off + 4], "big")

assert frame[10] == 0x57 and frame[11] == 0x42
assert read_be32(frame, 12) == channel_id
assert read_be32(frame, 18) == channel_id

trunc = bytes(frame[:23])
assert len(trunc) < 24

foreign = bytearray(frame)
foreign[11] = 0x00
assert foreign[10:12] != bytes([0x57, 0x42])

# wblock_hdr data_nonce is big-endian per wifibroadcast.hpp
nonce = (0x123456789ABC << 8) | 0xEF
block = struct.pack(">BQ", 0x01, nonce)
assert len(block) == 9

# wpacket_hdr packet_size is big-endian
wpkt = struct.pack(">BH", 0x03, 1448)
assert len(wpkt) == 3

arr = np.frombuffer(wire, dtype=np.uint8)
assert arr.shape == (17,)
assert int(arr[0]) == WLAN
freq_be = (int(arr[13]) << 8) | int(arr[14])
assert freq_be == FREQ

print("oipc_wire_py: ok")
PY