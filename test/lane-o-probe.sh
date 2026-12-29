#!/usr/bin/env bash
# USB probe script tests against a fake sysfs tree.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Run from repo root:
#   bash test/lane-o-probe.sh
#
# Exact commands exercised (no compiler):
#   sh -n tools/usb_probe.sh
#   OIPC_PROBE_TEST_PROC_START_PID=$$ OIPC_PROBE_FOREGROUND=1 sh tools/usb_probe.sh --duration 0 --log "$work/proc_ticks.log"
#   OIPC_PROBE_OTG_READ="$work/otg_readback" ... sh tools/usb_probe.sh --host ... (readback 9 stable-drift test)
#   python3 - "$before" "$after" "$allowed" <<'PY' ... PY
#   OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=1 OIPC_SYS_CLASS="$work/sys/class" OIPC_USB_DEVICES="$work/sys/bus/usb/devices" \
#     sh tools/usb_probe.sh --duration 3 --log "$work/ro.log"
#   OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=10 OIPC_SYS_CLASS="$work/sys/class" OIPC_USB_DEVICES="$work/sys/bus/usb/devices" \
#     sh tools/usb_probe.sh --host --duration 5 --log "$work/host.log"
#   PATH="$work/fake-bin:$PATH" OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=5 OIPC_SYS_CLASS="$work/sys/class" OIPC_USB_DEVICES="$work/sys/bus/usb/devices" \
#     sh tools/usb_probe.sh --duration 2 --log "$work/slow_iw.log"   (fake iw list sleeps 2 s, dev sleeps 4 s)
#   PATH="$work/fake-bin:$PATH" OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=5 OIPC_SYS_CLASS="$work/sys/class" OIPC_USB_DEVICES="$work/sys/bus/usb/devices" \
#     OIPC_IW_STATE_FILE="$work/iw.state" sh tools/usb_probe.sh --host --duration 6 --log "$work/slow_iw_host.log"   (fake iw list sleeps 4 s)
#   OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=0 ... sh tools/usb_probe.sh --duration 1 --log "$work/zero_int.log"
#   OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_INTERVAL=1 OIPC_PROBE_WATCHDOG_GRACE=1 ... sh tools/usb_probe.sh --host --duration 2 --log "$work/sigkill.log" (then kill -9)
#   OIPC_PROBE_FOREGROUND=1 OIPC_PROBE_TEST_HANG=1 OIPC_PROBE_INTERVAL=1 OIPC_PROBE_WATCHDOG_GRACE=1 ... sh tools/usb_probe.sh --host --duration 2 --log "$work/watchdog_live.log"
#   OIPC_PROBE_TEST_HANG=1 OIPC_PROBE_TEST_HOLD_SLEEP=8 OIPC_PROBE_TEST_HOLD_MARK="$work/hold_stall.mark" OIPC_PROBE_HOLD_INTERVAL=1 OIPC_PROBE_WATCHDOG_GRACE=1 ... sh tools/usb_probe.sh --host --duration 4 --log "$work/hold_stall.log"
#   sh tools/usb_probe.sh --duration 5 --log "$work/detach.log"   (detach / HUP)
#   sh tools/usb_probe.sh --host --duration 1 --log "$work/miss.log"   (detach refusal, missing typec)
#   sh tools/usb_probe.sh --duration 1 --log "$work/norole.log"   (read-only run without a role directory)
set -euo pipefail

unset OIPC_PROBE_TEST_HANG OIPC_PROBE_TEST_PROC_START_PID OIPC_PROBE_OTG_READ OIPC_PROBE_TEST_HOLD_SLEEP OIPC_PROBE_TEST_HOLD_MARK

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

PROBE="sh tools/usb_probe.sh"
export OIPC_PROBE_FOREGROUND=1
export OIPC_PROBE_INTERVAL=1

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

mkdir -p "$work/fast-bin"
cat >"$work/fast-bin/iw" <<'EOF'
#!/bin/sh
case "$1" in
list) printf 'Wiphy phy0\n' ;;
dev) printf 'Interface wlan0\n' ;;
*) exit 1 ;;
esac
EOF
chmod +x "$work/fast-bin/iw"
PATH="$work/fast-bin:$PATH"

sh -n tools/usb_probe.sh

proc_ticks_self=$$
proc_ticks_want=$(
	python3 - "$proc_ticks_self" <<'PY'
import sys
line = open(f"/proc/{sys.argv[1]}/stat").read()
i = line.rfind(")")
rest = line[i + 2 :].split()
print(rest[19])
PY
)
proc_ticks_got=$(
	OIPC_PROBE_TEST_PROC_START_PID="$proc_ticks_self" OIPC_PROBE_FOREGROUND=1 \
		sh tools/usb_probe.sh --duration 0 --log "$work/proc_ticks.log"
)
[ "$proc_ticks_got" = "$proc_ticks_want" ] || {
	echo "proc_start_ticks mismatch: got $proc_ticks_got want $proc_ticks_want" >&2
	exit 1
}

assert_tree_changes() {
	local before="$1"
	local after="$2"
	local allowed="${3:-}"
	python3 - "$before" "$after" "$allowed" <<'PY'
import hashlib
import os
import stat
import sys

before, after, allowed = sys.argv[1:]
allowed_set = set(filter(None, allowed.split(",")))

def snapshot(root):
    out = {}
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        filenames.sort()
        rel_dir = os.path.relpath(dirpath, root)
        for name in filenames:
            path = os.path.join(dirpath, name)
            rel = os.path.normpath(os.path.join(rel_dir, name))
            if rel == ".":
                rel = name
            st = os.lstat(path)
            with open(path, "rb") as f:
                out[rel] = (stat.S_IMODE(st.st_mode), hashlib.sha256(f.read()).hexdigest())
    return out

before_map = snapshot(before)
after_map = snapshot(after)
changed = sorted(rel for rel in (set(before_map) | set(after_map)) if before_map.get(rel) != after_map.get(rel))
unexpected = [rel for rel in changed if rel not in allowed_set]
if unexpected:
    print("unexpected sysfs changes: " + ", ".join(unexpected), file=sys.stderr)
    sys.exit(1)
PY
}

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
	mkdir -p "$work/sys/bus/usb/devices/3-1"
	echo 1234 >"$work/sys/bus/usb/devices/3-1/idVendor"
	echo 5678 >"$work/sys/bus/usb/devices/3-1/idProduct"
	echo NonTarget >"$work/sys/bus/usb/devices/3-1/product"
	echo 12 >"$work/sys/bus/usb/devices/3-1/speed"
	echo 250mA >"$work/sys/bus/usb/devices/3-1/bMaxPower"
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
cp -a "$work/sys" "$work/sys_before_ro"
$PROBE --duration 3 --log "$log_ro"
grep -q 'target rtl8812eu' "$log_ro"
grep -q 'otg_state=3' "$log_ro"
grep -q 'attach_state=as_ufp' "$log_ro"
grep -q 'vbus_state=off' "$log_ro"
grep -q 'usb 2-1 .* speed=480 bMaxPower=500mA' "$log_ro"
grep -q 'usb 3-1 idVendor=1234 idProduct=5678' "$log_ro"
if grep -q 'usb 3-1 .*target rtl8812eu' "$log_ro"; then
	echo "non-target USB device was incorrectly flagged as rtl8812eu target" >&2
	exit 1
fi
if ! grep -qE 'iw list begin|net wlan0' "$log_ro"; then
	echo "expected Wi-Fi section in log" >&2
	exit 1
fi
assert_tree_changes "$work/sys_before_ro" "$work/sys"
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "3" ]

setup_sysfs one
log_host="$work/host.log"
cp -a "$work/sys" "$work/sys_before_host"
echo 9 >"$work/otg_readback"
export OIPC_PROBE_OTG_READ="$work/otg_readback"
export OIPC_PROBE_INTERVAL=10
$PROBE --host --duration 5 --log "$log_host" &
host_pid=$!
for _ in $(seq 1 50); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected otg_state host (2) while probe runs" >&2
	exit 1
}
sleep 2.5
hold_spam=$(grep -c 'host hold:' "$log_host" 2>/dev/null || true)
hold_spam=${hold_spam:-0}
[ "$hold_spam" -eq 0 ] || {
	echo "expected no host hold log when readback stays 9 after writes, got $hold_spam" >&2
	exit 1
}
t_hold=$SECONDS
echo 1 >"$work/otg_readback"
echo 1 >"$work/sys/class/typec_usb_0/typec_usb/otg_state"
for _ in $(seq 1 25); do
	grep -q 'host hold: otg_state read 1 drifted from post-write 9, rewrote 2' "$log_host" 2>/dev/null && break
	sleep 0.1
done
grep -q 'host hold: otg_state read 1 drifted from post-write 9, rewrote 2' "$log_host" || {
	echo "expected host hold log after external peripheral rewrite (readback drift)" >&2
	exit 1
}
[ $((SECONDS - t_hold)) -lt 3 ] || {
	echo "hold loop did not reassert host within ~2 s of log interval 10" >&2
	exit 1
}
for _ in $(seq 1 25); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected hold loop to restore host value (2) after external overwrite" >&2
	exit 1
}
wait "$host_pid"
grep -q 'otg_state before host: 3' "$log_host"
grep -q 'restore otg_state peripheral' "$log_host"
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "1" ]
assert_tree_changes "$work/sys_before_host" "$work/sys" "class/typec_usb_0/typec_usb/otg_state"
unset OIPC_PROBE_OTG_READ
export OIPC_PROBE_INTERVAL=1

setup_sysfs one
$PROBE --host --duration 5 --log "$work/term.log" &
pid=$!
for _ in $(seq 1 50); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected otg_state host (2) before TERM" >&2
	exit 1
}
t0=$SECONDS
kill -TERM "$pid"
if wait "$pid"; then
	term_status=0
else
	term_status=$?
fi
[ "$term_status" -eq 143 ] || {
	echo "expected exit 143 after TERM, got $term_status" >&2
	exit 1
}
grep -q 'signal: restoring otg_state' "$work/term.log"
[ $((SECONDS - t0)) -lt 10 ] || {
	echo "probe did not exit promptly after TERM" >&2
	exit 1
}
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "1" ]

setup_sysfs one
$PROBE --host --duration 5 --log "$work/restore_fail.log" &
rf_pid=$!
for _ in $(seq 1 50); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected otg_state host (2) before forced restore failure" >&2
	exit 1
}
rm "$work/sys/class/typec_usb_0/typec_usb/otg_state"
mkdir "$work/sys/class/typec_usb_0/typec_usb/otg_state"
kill -TERM "$rf_pid"
if wait "$rf_pid"; then
	rf_status=0
else
	rf_status=$?
fi
[ "$rf_status" -eq 143 ] || {
	echo "expected exit 143 after TERM in restore-failure case, got $rf_status" >&2
	exit 1
}
rf_errors="$(grep -c 'error: restore otg_state peripheral (write 1) failed' "$work/restore_fail.log" || true)"
[ "$rf_errors" -ge 2 ] || {
	echo "expected repeated restore failure logs to prove host-active flag is kept" >&2
	exit 1
}
[ -d "$work/sys/class/typec_usb_0/typec_usb/otg_state" ] || {
	echo "expected forced restore failure setup to persist" >&2
	exit 1
}
sleep 1

setup_sysfs one
export OIPC_PROBE_WATCHDOG_GRACE=1
export OIPC_PROBE_TEST_HANG=1
set +e
set +m
$PROBE --host --duration 2 --log "$work/watchdog_live.log" &
wd_live_pid=$!
for _ in $(seq 1 50); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected otg_state host (2) before watchdog-live-main test" >&2
	exit 1
}
restored=0
wd_live_status=255
for _ in $(seq 1 80); do
	if [ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state" 2>/dev/null || echo -)" = "1" ]; then
		restored=1
		wait "$wd_live_pid"
		wd_live_status=$?
		break
	fi
	if ! kill -0 "$wd_live_pid" 2>/dev/null; then
		wait "$wd_live_pid"
		wd_live_status=$?
		break
	fi
	sleep 0.1
done
[ "$restored" -eq 1 ] || {
	echo "watchdog did not force otg_state restore for hung main probe" >&2
	set -e
	set -m
	exit 1
}
if [ "$wd_live_status" -eq 255 ]; then
	wait "$wd_live_pid"
	wd_live_status=$?
fi
set -e
set -m
if [ "$wd_live_status" -ne 137 ]; then
	echo "expected watchdog to SIGKILL live main process (exit 137), got $wd_live_status" >&2
	exit 1
fi
if ! grep -q 'watchdog: forced restore otg_state peripheral (write 1)' "$work/watchdog_live.log"; then
	echo "expected watchdog forced restore log for hung main probe" >&2
	exit 1
fi
unset OIPC_PROBE_TEST_HANG
unset OIPC_PROBE_WATCHDOG_GRACE

setup_sysfs one
mkdir -p "$work/fake-bin"
cat >"$work/fake-bin/iw" <<'EOF'
#!/bin/sh
case "$1" in
list) sleep 2; printf 'Wiphy phy0\n' ;;
dev) sleep 4; printf 'Interface wlan0\n' ;;
*) exit 1 ;;
esac
EOF
chmod +x "$work/fake-bin/iw"
export OIPC_PROBE_INTERVAL=5
PATH="$work/fake-bin:$PATH" $PROBE --duration 2 --log "$work/slow_iw.log"
grep -q 'oipc_usb_probe done' "$work/slow_iw.log"

setup_sysfs one
cat >"$work/fake-bin/iw" <<'EOF'
#!/bin/sh
case "$1" in
list)
	echo list >"$OIPC_IW_STATE_FILE"
	sleep 4
	printf 'Wiphy phy0\n'
	;;
dev)
	printf 'Interface wlan0\n'
	;;
*)
	exit 1
	;;
esac
EOF
chmod +x "$work/fake-bin/iw"
PATH="$work/fake-bin:$PATH" OIPC_IW_STATE_FILE="$work/iw.state" $PROBE --host --duration 6 --log "$work/slow_iw_host.log" &
slow_host_pid=$!
for _ in $(seq 1 60); do
	[ -f "$work/iw.state" ] && break
	sleep 0.1
done
[ -f "$work/iw.state" ] || {
	echo "expected fake iw list to start in host/slow-iw hold test" >&2
	exit 1
}
echo 1 >"$work/sys/class/typec_usb_0/typec_usb/otg_state"
t_slow_hold=$SECONDS
for _ in $(seq 1 20); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected host hold reassertion during slow iw execution" >&2
	exit 1
}
[ $((SECONDS - t_slow_hold)) -lt 3 ] || {
	echo "host hold did not reassert within ~2 s during slow iw execution" >&2
	exit 1
}
wait "$slow_host_pid"
grep -q 'host hold: otg_state read 1 drifted' "$work/slow_iw_host.log"
grep -q 'oipc_usb_probe done' "$work/slow_iw_host.log"
grep -q 'restore otg_state peripheral' "$work/slow_iw_host.log"

export OIPC_PROBE_INTERVAL=1
if OIPC_PROBE_INTERVAL=0 $PROBE --duration 1 --log "$work/zero_int.log" 2>"$work/zero_int.err"; then
	echo "expected failure for zero sampling interval" >&2
	exit 1
fi
grep -q 'invalid OIPC_PROBE_INTERVAL: 0' "$work/zero_int.err"

setup_sysfs one
export OIPC_PROBE_WATCHDOG_GRACE=1
$PROBE --host --duration 2 --log "$work/sigkill.log" &
sk_pid=$!
for _ in $(seq 1 50); do
	[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] && break
	sleep 0.1
done
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "2" ] || {
	echo "expected otg_state host (2) before SIGKILL watchdog test" >&2
	exit 1
}
kill -9 "$sk_pid" 2>/dev/null || true
sk_restored=0
for _ in $(seq 1 60); do
	if [ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state" 2>/dev/null || echo -)" = "1" ]; then
		sk_restored=1
		break
	fi
	sleep 0.1
done
[ "$sk_restored" -eq 1 ] || {
	echo "watchdog did not restore otg_state after SIGKILL of main probe" >&2
	exit 1
}
grep -q 'watchdog: forced restore otg_state peripheral (write 1)' "$work/sigkill.log"
unset OIPC_PROBE_WATCHDOG_GRACE

setup_sysfs one
export OIPC_PROBE_TEST_HANG=1
export OIPC_PROBE_TEST_HOLD_SLEEP=8
export OIPC_PROBE_TEST_HOLD_MARK="$work/hold_stall.mark"
export OIPC_PROBE_WATCHDOG_GRACE=1
export OIPC_PROBE_HOLD_INTERVAL=1
$PROBE --host --duration 4 --log "$work/hold_stall.log" &
hold_stall_pid=$!
for _ in $(seq 1 50); do
	[ -f "$work/hold_stall.log.holderpid" ] && break
	sleep 0.1
done
[ -f "$work/hold_stall.log.holderpid" ] || {
	echo "expected holder pid file in stalled-holder watchdog test" >&2
	exit 1
}
holder_pid="$(cat "$work/hold_stall.log.holderpid" 2>/dev/null || true)"
case "$holder_pid" in
'' | *[!0-9]*)
	echo "expected numeric holder pid in stalled-holder watchdog test" >&2
	exit 1
	;;
esac
kill -0 "$holder_pid" 2>/dev/null || {
	echo "expected holder process to be running in stalled-holder watchdog test" >&2
	exit 1
}
for _ in $(seq 1 80); do
	[ -f "$work/hold_stall.mark" ] && break
	sleep 0.1
done
[ -f "$work/hold_stall.mark" ] || {
	echo "expected holder to enter stall hook before watchdog fired" >&2
	exit 1
}
hold_stall_restored=0
hold_stall_restored_while_stalled=0
for _ in $(seq 1 80); do
	if [ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state" 2>/dev/null || echo -)" = "1" ]; then
		hold_stall_restored=1
		[ -f "$work/hold_stall.mark" ] && hold_stall_restored_while_stalled=1
		break
	fi
	sleep 0.1
done
[ "$hold_stall_restored" -eq 1 ] || {
	echo "watchdog did not restore otg_state before stalled holder hold completed" >&2
	exit 1
}
[ "$hold_stall_restored_while_stalled" -eq 1 ] || {
	echo "watchdog restored otg_state without evidence of holder stall in progress" >&2
	exit 1
}
sleep 6
[ "$(cat "$work/sys/class/typec_usb_0/typec_usb/otg_state")" = "1" ] || {
	echo "stalled holder rewrote otg_state to host after watchdog restore" >&2
	exit 1
}
hold_stall_status=0
wait "$hold_stall_pid" || hold_stall_status=$?
[ "$hold_stall_status" -eq 137 ] || {
	echo "expected watchdog to SIGKILL stalled-holder probe main process (exit 137), got $hold_stall_status" >&2
	exit 1
}
unset OIPC_PROBE_TEST_HANG OIPC_PROBE_TEST_HOLD_SLEEP OIPC_PROBE_TEST_HOLD_MARK OIPC_PROBE_WATCHDOG_GRACE

if $PROBE --host --duration 0 --log "$work/host_zero.log" 2>"$work/host_zero.err"; then
	echo "expected failure for --host with --duration 0" >&2
	exit 1
fi
grep -q 'invalid --host with --duration 0' "$work/host_zero.err"

unset OIPC_TYPEC_USB
setup_sysfs two
if $PROBE --duration 1 --log "$work/amb.log" 2>"$work/amb.err"; then
	echo "expected failure on ambiguous typec_usb" >&2
	exit 1
fi
grep -qi ambiguous "$work/amb.err"

unset OIPC_TYPEC_USB
setup_sysfs none
if $PROBE --host --duration 1 --log "$work/miss.log" 2>"$work/miss.err"; then
	echo "expected failure on missing typec_usb" >&2
	exit 1
fi
grep -qi 'no typec_usb' "$work/miss.err"

# Without the role directory a read-only run still lists what is there.
mkdir -p "$work/sys/class/typec/port0" "$work/sys/class/dual_role_usb/otg_default"
cp -a "$work/sys" "$work/sys_before_norole"
$PROBE --duration 1 --log "$work/norole.log" 2>"$work/norole.err"
grep -qi 'no typec_usb' "$work/norole.err"
grep -qi 'no typec_usb' "$work/norole.log"
grep -q 'class typec: port0' "$work/norole.log"
grep -q 'class dual_role_usb: otg_default' "$work/norole.log"
grep -q 'target rtl8812eu' "$work/norole.log"
assert_tree_changes "$work/sys_before_norole" "$work/sys"

export OIPC_TYPEC_USB="$work/sys/class/typec_usb_0/typec_usb"
setup_sysfs two
$PROBE --duration 1 --log "$work/override.log"

unset OIPC_PROBE_FOREGROUND
unset OIPC_TYPEC_USB
setup_sysfs one
log_detach="$work/detach.log"
detach_pid=$($PROBE --duration 5 --log "$log_detach")
case "$detach_pid" in
'' | *[!0-9]*) echo "detach did not print a PID" >&2; exit 1 ;;
esac
sleep 1
kill -0 "$detach_pid" 2>/dev/null || {
	echo "detached probe exited early" >&2
	exit 1
}
kill -HUP "$detach_pid" 2>/dev/null || true
sleep 1
kill -0 "$detach_pid" 2>/dev/null || {
	echo "detached probe died on HUP" >&2
	exit 1
}
grep -q 'oipc_usb_probe start' "$log_detach"
kill -TERM "$detach_pid" 2>/dev/null || true
wait "$detach_pid" 2>/dev/null || true

unset OIPC_TYPEC_USB
setup_sysfs none
if $PROBE --host --duration 1 --log "$work/det_miss.log" 2>"$work/det_miss.err"; then
	echo "expected detach refusal on missing typec_usb" >&2
	exit 1
fi
grep -qi 'no typec_usb' "$work/det_miss.err"
norole_pid=$($PROBE --duration 1 --log "$work/det_norole.log" 2>/dev/null)
case "$norole_pid" in
'' | *[!0-9]*) echo "detach without a role directory did not print a PID" >&2; exit 1 ;;
esac
for _ in $(seq 50); do
	grep -q 'oipc_usb_probe done' "$work/det_norole.log" 2>/dev/null && break
	sleep 0.1
done
grep -q 'target rtl8812eu' "$work/det_norole.log"
grep -q 'oipc_usb_probe done' "$work/det_norole.log"

export OIPC_PROBE_FOREGROUND=1

echo "lane-o-probe passed"