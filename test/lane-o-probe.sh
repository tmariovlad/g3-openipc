#!/usr/bin/env bash
# USB probe script tests against a fake sysfs tree.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Run from repo root:
#   bash test/lane-o-probe.sh
#
# Exact commands exercised (no compiler):
#   sh -n tools/usb_probe.sh
#   OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=1 OIPC_SYS_CLASS=... OIPC_USB_DEVICES=... \
#     sh tools/usb_probe.sh --duration 1 --log ...
#   OIPC_PROBE_FOREGROUND=1 ... sh tools/usb_probe.sh --host --duration 1 --log ...
#   python3 -c 'import numpy as np; assert np.int64(1)+np.int64(2)==3'
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

PROBE="sh tools/usb_probe.sh"
export OIPC_PROBE_FOREGROUND=1
export OIPC_PROBE_INTERVAL=1

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

sh -n tools/usb_probe.sh

setup_sysfs() {
	local n="${1:-one}"
	rm -rf "$work/sys"
	mkdir -p "$work/sys/class/net/wlan0" "$work/sys/bus/usb/devices/2-1"
	echo up >"$work/sys/class/net/wlan0/operstate"
	echo 1 >"$work/sys/class/net/wlan0/type"
	echo 0bda >"$work/sys/bus/usb/devices/2-1/idVendor"
	echo a81a >"$work/sys/bus/usb/devices/2-1/idProduct"
	echo RTL8812AU >"$work/sys/bus/usb/devices/2-1/product"
	echo 480 >"$work/sys/bus/usb/devices/2-1/speed"
	echo 500mA >"$work/sys/bus/usb/devices/2-1/bMaxPower"
	if [ "$n" = one ]; then
		mkdir -p "$work/sys/class/typec_usb_0/typec_usb"
		echo 3 >"$work/sys/class/typec_usb_0/typec_usb/otg_state"
		echo peripheral >"$work/sys/class/typec_usb_0/typec_usb/otg_state_str"
		echo as_ufp >"$work/sys/class/typec_usb_0/typec_usb/attach_state"
		echo off >"$work/sys/class/typec_usb_0/typec_usb/vbus_state"
	elif [ "$n" = two ]; then
		mkdir -p "$work/sys/class/typec_usb_0/typec_usb" "$work/sys/class/typec_usb_1/typec_usb"
		echo 3 >"$work/sys/class/typec_usb_0/typec_usb/otg_state"
		echo 3 >"$work/sys/class/typec_usb_1/typec_usb/otg_state"
	else
		:
	fi
}

export OIPC_SYS_CLASS="$work/sys/class"
export OIPC_USB_DEVICES="$work/sys/bus/usb/devices"

setup_sysfs one
log_ro="$work/ro.log"
$PROBE --duration 1 --log "$log_ro"
grep -q 'target rtl8812eu' "$log_ro"
grep -q 'otg_state=3' "$log_ro"
if ! grep -qE 'iw list begin|net wlan0' "$log_ro"; then
	echo "expected Wi-Fi section in log" >&2
	exit 1
fi
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "3" ]

setup_sysfs one
log_host="$work/host.log"
$PROBE --host --duration 1 --log "$log_host"
grep -q 'otg_state before host: 3' "$log_host"
grep -q 'restore otg_state peripheral' "$log_host"
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "1" ]

setup_sysfs one
$PROBE --host --duration 30 --log "$work/term.log" &
pid=$!
sleep 1
kill -TERM "$pid"
wait "$pid" || true
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "1" ]

unset OIPC_TYPEC_USB
setup_sysfs two
if $PROBE --duration 1 --log "$work/amb.log" 2>"$work/amb.err"; then
	echo "expected failure on ambiguous typec_usb" >&2
	exit 1
fi
grep -qi ambiguous "$work/amb.err"

unset OIPC_TYPEC_USB
setup_sysfs none
if $PROBE --duration 1 --log "$work/miss.log" 2>"$work/miss.err"; then
	echo "expected failure on missing typec_usb" >&2
	exit 1
fi
grep -qi 'no typec_usb' "$work/miss.err"

export OIPC_TYPEC_USB="$work/sys/class/typec_usb_0/typec_usb"
setup_sysfs two
$PROBE --duration 1 --log "$work/override.log"

python3 - <<'PY'
import numpy as np
# Lane requires numpy importable; trivial sanity check.
assert np.int64(1) + np.int64(2) == 3
PY

echo "lane-o-probe passed"