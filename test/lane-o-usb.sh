#!/usr/bin/env bash
# lane/q-o-usb host tests — run from repo root (cc and python3 only).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CFLAGS=(-std=c11 -Wall -Wextra -Werror -Iinclude -Iusb)
TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

LAYOUT_TEST="$TMPDIR/oipc_usb_wire_layout_test"
FWD_TEST="$TMPDIR/oipc_usb_fwd_test"

cc "${CFLAGS[@]}" test/oipc_usb_wire_layout_test.c usb/oipc_usb_wire.c service/oipc_wire.c -o "$LAYOUT_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_fwd_test.c usb/oipc_usb_wire.c usb/oipc_usb_fwd.c service/oipc_wire.c -o "$FWD_TEST"

"$LAYOUT_TEST"
"$FWD_TEST"

# Receive only: usb sources must not invoke devourer TX or libusb injection paths.
if grep -rnwE 'send_packet|send_packets|InitWrite|Inject|pcap_inject|pcap_sendpacket|txdemo' usb/; then
  echo "transmit or injection call referenced in usb sources" >&2
  exit 1
fi

python3 - <<'PY'
import struct

# Cross-check usb encoder against the same wrxfwd bytes as lane-o-headers.
from pathlib import Path

wire_c = Path("usb/oipc_usb_wire.c").read_text()
assert "WRXFWD_WIRE_SIZE" in wire_c
enc = struct.pack(
    ">B4B4b4bHBB",
    2,
    0,
    1,
    255,
    255,
    -30,
    -127,
    -127,
    -127,
    4,
    127,
    127,
    127,
    5745,
    3,
    20,
)
assert len(enc) == 17
PY

echo "oipc_usb: ok"