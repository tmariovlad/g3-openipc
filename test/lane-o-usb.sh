#!/usr/bin/env bash
# lane/q-o-usb host tests — run from repo root (cc and python3 only).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

CFLAGS=(-std=c11 -Wall -Wextra -Werror -Iinclude -Iusb)
CXXFLAGS=(-std=c++17 -Wall -Wextra -Werror -Iinclude -Iusb)
TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

LAYOUT_TEST="$TMPDIR/oipc_usb_wire_layout_test"
WIRE_TEST="$TMPDIR/oipc_usb_wire_test"
FWD_TEST="$TMPDIR/oipc_usb_fwd_test"
META_TEST="$TMPDIR/oipc_usb_meta_test"
PKT_TEST="$TMPDIR/oipc_usb_pkt_test"
OPTS_TEST="$TMPDIR/oipc_usb_opts_test"
RUNNER_TEST="$TMPDIR/oipc_usb_runner_test"
MAIN_TEST="$TMPDIR/oipc_usb_main_test"
DEVOURER_TEST="$TMPDIR/oipc_usb_devourer_test"
USB_PKT=(usb/oipc_usb_wire.c usb/oipc_usb_meta.c usb/oipc_usb_pkt.c usb/oipc_usb_fwd.c)

cc "${CFLAGS[@]}" test/oipc_usb_wire_layout_test.c usb/oipc_usb_wire.c service/oipc_wire.c -o "$LAYOUT_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_wire_test.c usb/oipc_usb_wire.c -o "$WIRE_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_fwd_test.c usb/oipc_usb_wire.c usb/oipc_usb_fwd.c service/oipc_wire.c -o "$FWD_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_meta_test.c usb/oipc_usb_meta.c -o "$META_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_pkt_test.c "${USB_PKT[@]}" -o "$PKT_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_opts_test.c usb/oipc_usb_opts.c -o "$OPTS_TEST"
cc "${CFLAGS[@]}" test/oipc_usb_runner_test.c usb/oipc_usb_runner.c usb/oipc_usb_opts.c -o "$RUNNER_TEST"
cc -x c++ "${CXXFLAGS[@]}" usb/oipc_usb.cpp usb/oipc_usb_runner.c usb/oipc_usb_opts.c \
  test/oipc_usb_main_stub.cpp -lstdc++ -o "$MAIN_TEST"
cc -x c++ "${CXXFLAGS[@]}" -Itest/devourer_stubs test/oipc_usb_devourer_test.cpp \
  test/devourer_stubs/stubs.cpp usb/oipc_usb_devourer.cpp usb/oipc_usb_meta.c \
  -pthread -lstdc++ -o "$DEVOURER_TEST"

"$LAYOUT_TEST"
"$WIRE_TEST"
"$FWD_TEST"
"$META_TEST"
"$PKT_TEST"
"$OPTS_TEST"
"$RUNNER_TEST"
"$MAIN_TEST" --device /dev/null --channel-id 1234abcd --wifi-channel 44 --width 40 --udp-port 5602
"$DEVOURER_TEST"

# Receive only: no devourer TX, libusb transfer submission, or suffixed/cased variants.
TX_RE='send_packet|send_packets|InitWrite|StartBeacon|UpdateBeaconPayload|SendTrigger|StartCwTone|StopCwTone|SetAckResponder|WriteTsf|Inject|pcap_inject|pcap_sendpacket|txdemo|libusb_bulk_transfer|libusb_interrupt_transfer|libusb_control_transfer|libusb_submit_transfer|[Ss]end_[Pp]acket|[Ss]end_[Pp]ackets'
if grep -rniE "$TX_RE" usb/; then
  echo "transmit or injection call referenced in usb sources" >&2
  exit 1
fi

echo "oipc_usb: ok"