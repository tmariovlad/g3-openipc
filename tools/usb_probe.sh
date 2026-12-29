#!/bin/sh
# USB-C OTG host probe for OpenIPC adapter bring-up on DJI Goggles 3 userland.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Verified (host lane tests with fake sysfs only): read-only sampling and tree
# stability; --host rewrites otg_state to hold host on a ~1 s cadence against
# another writer, logs when readback drifts from the last post-write value,
# and writes no other sysfs node; restore writes peripheral
# command 1 on exit/TERM (failed restore is logged while host-active stays set);
# ambiguous typec_usb roots, and a missing one with --host, are refused before
# detach; without --host a missing one is only reported; detach prints a
# background PID and the child survives HUP; sampling ends on a wall-clock
# deadline from /proc/uptime so a slow finishing tool is not cut off by the
# watchdog; an independent watchdog caps host duration and restores peripheral
# even if the main process was SIGKILLed.
#
# Assumed (from sibling-model static analysis in project notes, NOT live on G3 1600):
#   - External Type-C stack exposes .../typec_usb_{0}/typec_usb/{otg_state,...}.
#   - otg_state accepts writes 0=idle 1=peripheral 2=host; reads may show 1/3/9.
#   - After host probing, peripheral is restored by writing 1, never the read value.
#   - Target adapter presents as USB id 0bda:a81a (RTL8812EU class device).
#
# Not verified in tests: INT delivery in a detached non-interactive child (normally
# ignored). Live goggles behaviour of the sysfs nodes.
#
# Writes exactly one sysfs file when --host is used: otg_state (host=2, restore=1).
# Does not touch debugfs, /system, /vendor, or any other node.

LOG=/data/local/tmp/oipc_usb_probe.log
DURATION=120
HOST_MODE=0
INTERVAL="${OIPC_PROBE_INTERVAL:-5}"
HOLD_INTERVAL="${OIPC_PROBE_HOLD_INTERVAL:-1}"
IW_LIST_DONE=0
PROBE_END=
WATCHDOG_PID=
WATCHDOG_GRACE="${OIPC_PROBE_WATCHDOG_GRACE:-2}"
MAIN_PID=$$
HOLDER_PID=
HOLDER_PID_FILE=

OIPC_SYS_CLASS="${OIPC_SYS_CLASS:-/sys/class}"
OIPC_USB_DEVICES="${OIPC_USB_DEVICES:-/sys/bus/usb/devices}"

usage() {
	echo "usage: $0 [--host] [--duration SEC] [--log FILE]" >&2
	echo "  --host          force USB OTG host (writes otg_state only; restores on exit)" >&2
	echo "  --duration SEC  sample period (default 120)" >&2
	echo "  --log FILE      log path (default /data/local/tmp/oipc_usb_probe.log)" >&2
	exit 2
}

parse_uinteger() {
	# parse_uinteger VALUE — print VALUE as base-10 integer (leading zeros ok).
	_n=$1
	case "$_n" in
	'' | *[!0-9]*) return 1 ;;
	esac
	while [ "${_n#0}" != "$_n" ]; do
		_n=${_n#0}
	done
	[ -n "$_n" ] || _n=0
	echo "$_n"
}

while [ $# -gt 0 ]; do
	case "$1" in
	--host) HOST_MODE=1; shift ;;
	--duration)
		shift
		[ $# -gt 0 ] || usage
		DURATION="$1"
		shift
		;;
	--log)
		shift
		[ $# -gt 0 ] || usage
		LOG="$1"
		shift
		;;
	-h | --help) usage ;;
	*) echo "unknown option: $1" >&2; usage ;;
	esac
done

if ! DURATION=$(parse_uinteger "$DURATION"); then
	echo "invalid --duration: $DURATION" >&2
	exit 2
fi
if ! INTERVAL=$(parse_uinteger "$INTERVAL" 2>/dev/null); then
	INTERVAL=5
fi
if [ "$INTERVAL" -eq 0 ]; then
	echo "invalid OIPC_PROBE_INTERVAL: 0" >&2
	exit 2
fi
if ! HOLD_INTERVAL=$(parse_uinteger "$HOLD_INTERVAL" 2>/dev/null); then
	HOLD_INTERVAL=1
fi
if [ "$HOLD_INTERVAL" -eq 0 ]; then
	echo "invalid OIPC_PROBE_HOLD_INTERVAL: 0" >&2
	exit 2
fi
if [ "$HOST_MODE" -eq 1 ] && [ "$DURATION" -eq 0 ]; then
	echo "invalid --host with --duration 0" >&2
	exit 2
fi
if ! WATCHDOG_GRACE=$(parse_uinteger "$WATCHDOG_GRACE" 2>/dev/null); then
	WATCHDOG_GRACE=2
fi

timestamp() {
	date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || date
}

log_msg() {
	# shellcheck disable=SC2129
	printf '%s %s\n' "$(timestamp)" "$1" >>"$LOG"
}

read_sf() {
	# read_sf FILE — print trimmed content or "-"
	if [ -r "$1" ]; then
		tr -d '\n' <"$1" 2>/dev/null || echo "-"
	else
		echo "-"
	fi
}

uptime_sec() {
	if [ -r /proc/uptime ]; then
		read -r up _ </proc/uptime
		echo "${up%%.*}"
	else
		date +%s
	fi
}

find_typec_usb_dirs() {
	# Prints one path per line: .../typec_usb (directory containing otg_state).
	set -- "$OIPC_SYS_CLASS"/typec_usb_*/typec_usb
	if [ ! -d "$1" ]; then
		return 0
	fi
	for d in "$@"; do
		if [ -d "$d" ] && [ -e "$d/otg_state" ]; then
			echo "$d"
		fi
	done
}

resolve_typec_usb() {
	if [ -n "${OIPC_TYPEC_USB:-}" ]; then
		if [ ! -d "$OIPC_TYPEC_USB" ] || [ ! -e "$OIPC_TYPEC_USB/otg_state" ]; then
			echo "OIPC_TYPEC_USB is not a typec_usb role directory: $OIPC_TYPEC_USB" >&2
			exit 1
		fi
		echo "$OIPC_TYPEC_USB"
		return
	fi
	count=0
	chosen=
	for d in $(find_typec_usb_dirs); do
		count=$((count + 1))
		chosen="$d"
	done
	if [ "$count" -eq 0 ]; then
		echo "no typec_usb role directory under $OIPC_SYS_CLASS (set OIPC_TYPEC_USB)" >&2
		# Only --host needs it; a read-only run still lists the USB devices.
		[ "$HOST_MODE" -eq 0 ] || exit 1
		return
	fi
	if [ "$count" -gt 1 ]; then
		echo "ambiguous: $count typec_usb role directories (set OIPC_TYPEC_USB)" >&2
		exit 1
	fi
	echo "$chosen"
}

TYPEC_USB=
OTG_PREV=
HOST_ACTIVE=0

watchdog_stop() {
	if [ -n "$WATCHDOG_PID" ]; then
		kill -TERM "$WATCHDOG_PID" 2>/dev/null || true
		_wd_wait=0
		while [ "$_wd_wait" -lt 30 ]; do
			if kill -0 "$WATCHDOG_PID" 2>/dev/null; then
				sleep 0.1 || true
				_wd_wait=$((_wd_wait + 1))
			else
				break
			fi
		done
		kill -KILL "$WATCHDOG_PID" 2>/dev/null || true
		wait "$WATCHDOG_PID" 2>/dev/null || true
		WATCHDOG_PID=
	fi
}

_pid_gone() {
	# _pid_gone PID — wait until PID is not running or bound elapsed.
	_pg=$1
	_pg_i=0
	while [ "$_pg_i" -lt 30 ]; do
		if kill -0 "$_pg" 2>/dev/null; then
			sleep 0.1 || true
			_pg_i=$((_pg_i + 1))
		else
			return 0
		fi
	done
	return 1
}

holder_stop() {
	_hs=
	if [ -n "$HOLDER_PID" ]; then
		_hs=$HOLDER_PID
	elif [ -n "$HOLDER_PID_FILE" ] && [ -r "$HOLDER_PID_FILE" ]; then
		_hs=$(read_sf "$HOLDER_PID_FILE")
		case "$_hs" in
		'' | *[!0-9]*) _hs= ;;
		esac
	fi
	if [ -n "$_hs" ]; then
		kill -TERM "$_hs" 2>/dev/null || true
		if ! _pid_gone "$_hs"; then
			kill -KILL "$_hs" 2>/dev/null || true
			_pid_gone "$_hs" || true
		fi
		if [ -n "$HOLDER_PID" ] && [ "$_hs" = "$HOLDER_PID" ]; then
			wait "$HOLDER_PID" 2>/dev/null || true
		fi
		HOLDER_PID=
	fi
	if [ -n "$HOLDER_PID_FILE" ] && [ -f "$HOLDER_PID_FILE" ]; then
		rm -f "$HOLDER_PID_FILE"
	fi
}

proc_start_ticks() {
	_pid=$1
	_stat="/proc/$_pid/stat"
	[ -r "$_stat" ] || return 1
	IFS= read -r _line <"$_stat" || return 1
	_rest=${_line#*) }
	[ "$_rest" != "$_line" ] || return 1
	set -- $_rest
	[ $# -ge 20 ] || return 1
	echo "${20}"
}

if [ -n "${OIPC_PROBE_TEST_PROC_START_PID:-}" ]; then
	proc_start_ticks "$OIPC_PROBE_TEST_PROC_START_PID" || exit 1
	exit 0
fi

read_otg_state() {
	if [ -n "${OIPC_PROBE_TEST_READ_SLEEP:-}" ]; then
		sleep "$OIPC_PROBE_TEST_READ_SLEEP" 2>/dev/null || sleep "$OIPC_PROBE_TEST_READ_SLEEP" || true
	fi
	if [ -n "${OIPC_PROBE_OTG_READ:-}" ] && [ -r "$OIPC_PROBE_OTG_READ" ]; then
		read_sf "$OIPC_PROBE_OTG_READ"
	else
		read_sf "$TYPEC_USB/otg_state"
	fi
}

watchdog_start() {
	watchdog_stop
	if [ "$DURATION" -eq 0 ]; then
		return
	fi
	(
		wd_limit=$((DURATION + WATCHDOG_GRACE))
		trap 'exit 0' INT TERM
		trap '' HUP
		wd_main_start=
		wd_main_start=$(proc_start_ticks "$MAIN_PID" 2>/dev/null || true)
		_wd_i=0
		while [ "$_wd_i" -lt "$wd_limit" ]; do
			sleep 1 || break
			_wd_i=$((_wd_i + 1))
		done
		wd_still_main=0
		wd_now_start=$(proc_start_ticks "$MAIN_PID" 2>/dev/null || true)
		if [ -n "$wd_main_start" ] && [ "$wd_now_start" = "$wd_main_start" ]; then
			wd_still_main=1
		fi
		if [ "$wd_still_main" -eq 1 ]; then
			kill -KILL "$MAIN_PID" 2>/dev/null || true
		fi
		if [ -n "$HOLDER_PID_FILE" ] && [ -r "$HOLDER_PID_FILE" ]; then
			_wd_hp=$(read_sf "$HOLDER_PID_FILE")
			case "$_wd_hp" in
			'' | *[!0-9]*) ;;
			*)
				kill -TERM "$_wd_hp" 2>/dev/null || true
				if ! _pid_gone "$_wd_hp"; then
					kill -KILL "$_wd_hp" 2>/dev/null || true
					_pid_gone "$_wd_hp" || true
				fi
				;;
			esac
		fi
		if [ "$HOST_MODE" -eq 1 ] && [ -n "$TYPEC_USB" ]; then
			if { echo 1 >"$TYPEC_USB/otg_state"; } 2>/dev/null; then
				log_msg "watchdog: forced restore otg_state peripheral (write 1)"
			else
				log_msg "watchdog: forced restore otg_state peripheral (write 1) failed"
			fi
		fi
		exit 0
	) &
	WATCHDOG_PID=$!
}

restore_otg() {
	if [ "$HOST_ACTIVE" -eq 1 ] && [ -n "$TYPEC_USB" ]; then
		if { echo 1 >"$TYPEC_USB/otg_state"; } 2>/dev/null; then
			log_msg "restore otg_state peripheral (write 1)"
			HOST_ACTIVE=0
		else
			log_msg "error: restore otg_state peripheral (write 1) failed"
		fi
	fi
}

host_shutdown() {
	holder_stop
	restore_otg
	if [ "$HOST_ACTIVE" -eq 0 ]; then
		watchdog_stop
	fi
}

on_term() {
	host_shutdown
	log_msg "signal: restoring otg_state"
	exit 143
}

log_typec_classes() {
	# What the kernel offers for the port, under whatever names it uses.
	for c in "$OIPC_SYS_CLASS"/typec* "$OIPC_SYS_CLASS"/dual_role_usb "$OIPC_SYS_CLASS"/usb_role; do
		[ -d "$c" ] || continue
		names=
		for e in "$c"/*; do
			[ -e "$e" ] && names="$names $(basename "$e")"
		done
		log_msg "class $(basename "$c"):$names"
	done
}

log_typec() {
	if [ -z "$TYPEC_USB" ]; then
		return
	fi
	log_msg "typec otg_state=$(read_otg_state) otg_state_str=$(read_sf "$TYPEC_USB/otg_state_str") attach_state=$(read_sf "$TYPEC_USB/attach_state") vbus_state=$(read_sf "$TYPEC_USB/vbus_state")"
}

log_usb_devices() {
	if [ ! -d "$OIPC_USB_DEVICES" ]; then
		log_msg "usb devices: (missing $OIPC_USB_DEVICES)"
		return
	fi
	for dev in "$OIPC_USB_DEVICES"/*; do
		[ -d "$dev" ] || continue
		[ -f "$dev/idVendor" ] || continue
		vendor=$(read_sf "$dev/idVendor")
		product=$(read_sf "$dev/idProduct")
		prodname=$(read_sf "$dev/product")
		speed=$(read_sf "$dev/speed")
		power=$(read_sf "$dev/bMaxPower")
		flag=""
		case "$vendor:$product" in
		0bda:a81a | 0bda:A81A) flag=" ** target rtl8812eu **" ;;
		esac
		base=$(basename "$dev")
		log_msg "usb $base idVendor=$vendor idProduct=$product product=$prodname speed=$speed bMaxPower=$power$flag"
	done
}

log_wifi_sysfs() {
	for n in "$OIPC_SYS_CLASS"/net/*; do
		[ -d "$n" ] || continue
		name=$(basename "$n")
		oper=$(read_sf "$n/operstate")
		wtype="-"
		if [ -f "$n/type" ]; then
			wtype=$(read_sf "$n/type")
		fi
		log_msg "net $name type=$wtype operstate=$oper"
	done
}

iw_scratch() {
	printf '%s.iwtmp\n' "$LOG"
}

run_until_deadline() {
	_deadline=$1
	shift
	"$@" &
	_run_pid=$!
	_run_rc=0
	while kill -0 "$_run_pid" 2>/dev/null; do
		if [ "$(uptime_sec)" -ge "$_deadline" ]; then
			kill -TERM "$_run_pid" 2>/dev/null || true
			kill -KILL "$_run_pid" 2>/dev/null || true
			wait "$_run_pid" 2>/dev/null || true
			return 124
		fi
		sleep 0.1 || true
	done
	wait "$_run_pid" || _run_rc=$?
	return "$_run_rc"
}

log_wifi_iw() {
	if ! command -v iw >/dev/null 2>&1; then
		log_wifi_sysfs
		return
	fi
	tmp=$(iw_scratch)
	_iw_dead=$PROBE_END
	if [ "$IW_LIST_DONE" -eq 0 ]; then
		IW_LIST_DONE=1
		if run_until_deadline "$_iw_dead" iw list >"$tmp" 2>/dev/null; then
			log_msg "iw list begin"
			while IFS= read -r line; do
				if [ "$(uptime_sec)" -ge "$_iw_dead" ]; then
					log_msg "iw list end (probe deadline)"
					rm -f "$tmp"
					return
				fi
				log_msg "iw-list: $line"
			done <"$tmp"
			log_msg "iw list end"
		elif [ "$(uptime_sec)" -ge "$_iw_dead" ]; then
			log_msg "iw list: skipped (probe deadline)"
			rm -f "$tmp"
			return
		else
			log_msg "iw list: failed"
			rm -f "$tmp"
			log_wifi_sysfs
			return
		fi
	fi
	if run_until_deadline "$_iw_dead" iw dev >"$tmp" 2>/dev/null; then
		log_msg "iw dev begin"
		while IFS= read -r line; do
			if [ "$(uptime_sec)" -ge "$_iw_dead" ]; then
				log_msg "iw dev end (probe deadline)"
				rm -f "$tmp"
				return
			fi
			log_msg "iw-dev: $line"
		done <"$tmp"
		log_msg "iw dev end"
	elif [ "$(uptime_sec)" -ge "$_iw_dead" ]; then
		log_msg "iw dev: skipped (probe deadline)"
		rm -f "$tmp"
		return
	else
		log_msg "iw dev: failed"
		log_wifi_sysfs
	fi
	rm -f "$tmp"
}

holder_start() {
	holder_stop
	if [ "$HOST_MODE" -ne 1 ] || [ -z "$TYPEC_USB" ]; then
		return
	fi
	(
		trap 'rm -f "$HOLDER_PID_FILE"; exit 0' INT TERM
		trap '' HUP
		_hold_last=
		if [ -r "${LOG}.holdbase" ]; then
			_hold_last=$(read_sf "${LOG}.holdbase")
		fi
		_hold_drift_msg=
		hold_once() {
			if [ "$HOST_MODE" -ne 1 ] || [ -z "$TYPEC_USB" ]; then
				return 0
			fi
			if [ "$(uptime_sec)" -ge "$PROBE_END" ]; then
				return 1
			fi
			_before=$(read_otg_state)
			# Test-only hook: stall holder between read and write without
			# delaying the main process read path.
			if [ -n "${OIPC_PROBE_TEST_HOLD_SLEEP:-}" ]; then
				if [ -n "${OIPC_PROBE_TEST_HOLD_MARK:-}" ]; then
					: >"$OIPC_PROBE_TEST_HOLD_MARK"
				fi
				sleep "$OIPC_PROBE_TEST_HOLD_SLEEP" 2>/dev/null || sleep "$OIPC_PROBE_TEST_HOLD_SLEEP" || true
				if [ -n "${OIPC_PROBE_TEST_HOLD_MARK:-}" ]; then
					rm -f "$OIPC_PROBE_TEST_HOLD_MARK"
				fi
			fi
			_hold_drift_msg=
			if [ -n "$_hold_last" ] && [ "$_before" != "$_hold_last" ]; then
				_hold_drift_msg="host hold: otg_state read $_before drifted from post-write $_hold_last, rewrote 2"
			fi
			if [ "$(uptime_sec)" -ge "$PROBE_END" ]; then
				return 1
			fi
			if ! echo 2 >"$TYPEC_USB/otg_state" 2>/dev/null; then
				log_msg "error: hold host rewrite to otg_state (2) failed"
				return 1
			fi
			_hold_last=$(read_otg_state)
			if [ -n "$_hold_drift_msg" ]; then
				log_msg "$_hold_drift_msg"
			fi
			return 0
		}
		while [ "$(uptime_sec)" -lt "$PROBE_END" ]; do
			if ! kill -0 "$MAIN_PID" 2>/dev/null; then
				exit 0
			fi
			sleep "$HOLD_INTERVAL" || exit 0
			if [ "$(uptime_sec)" -ge "$PROBE_END" ]; then
				exit 0
			fi
			if ! kill -0 "$MAIN_PID" 2>/dev/null; then
				exit 0
			fi
			hold_once || exit 0
		done
	) &
	HOLDER_PID=$!
	printf '%s\n' "$HOLDER_PID" >"$HOLDER_PID_FILE"
}

probe_loop() {
	now=$(uptime_sec)
	last_log_at=$((now - INTERVAL))

	if [ "${OIPC_PROBE_TEST_HANG:-}" = 1 ]; then
		while :; do
			sleep 1
		done
	fi

	while [ "$(uptime_sec)" -lt "$PROBE_END" ]; do
		now=$(uptime_sec)
		if [ "$now" -ge "$PROBE_END" ]; then
			break
		fi
		if [ $((now - last_log_at)) -ge "$INTERVAL" ]; then
			log_typec
			log_usb_devices
			log_wifi_iw
			last_log_at=$(uptime_sec)
		fi
		now=$(uptime_sec)
		if [ "$now" -ge "$PROBE_END" ]; then
			break
		fi
		sl=1
		rem=$((PROBE_END - now))
		if [ "$sl" -gt "$rem" ]; then
			sl=$rem
		fi
		[ "$sl" -gt 0 ] || break
		sleep "$sl" || break
		if [ "$(uptime_sec)" -ge "$PROBE_END" ]; then
			break
		fi
	done
}

ensure_log_writable() {
	if ! : >>"$LOG" 2>/dev/null; then
		echo "cannot write log: $LOG" >&2
		exit 1
	fi
}

if [ -z "${OIPC_PROBE_FOREGROUND:-}" ] && [ -z "${OIPC_PROBE_DETACHED:-}" ]; then
	TYPEC_USB=$(resolve_typec_usb) || exit 1
	ensure_log_writable
	export OIPC_TYPEC_USB="${OIPC_TYPEC_USB:-$TYPEC_USB}"
	export OIPC_PROBE_DETACHED=1
	trap '' HUP
	if command -v setsid >/dev/null 2>&1; then
		_setsid=setsid
	else
		_setsid=
	fi
	if [ "$HOST_MODE" -eq 1 ]; then
		if [ -n "$_setsid" ]; then
			$_setsid sh "$0" --host --duration "$DURATION" --log "$LOG" </dev/null >/dev/null 2>&1 &
		else
			sh "$0" --host --duration "$DURATION" --log "$LOG" </dev/null >/dev/null 2>&1 &
		fi
	else
		if [ -n "$_setsid" ]; then
			$_setsid sh "$0" --duration "$DURATION" --log "$LOG" </dev/null >/dev/null 2>&1 &
		else
			sh "$0" --duration "$DURATION" --log "$LOG" </dev/null >/dev/null 2>&1 &
		fi
	fi
	echo "$!"
	exit 0
fi

TYPEC_USB=$(resolve_typec_usb) || exit 1
trap '' HUP
trap 'host_shutdown' EXIT
trap 'on_term' INT TERM

: >"$LOG" || {
	echo "cannot write log: $LOG" >&2
	exit 1
}

log_msg "oipc_usb_probe start host_mode=$HOST_MODE duration=${DURATION}s typec_usb=${TYPEC_USB:-none}"
[ -n "$TYPEC_USB" ] || log_msg "no typec_usb role directory under $OIPC_SYS_CLASS: port role unknown"
log_typec_classes

HOLDER_PID_FILE="${LOG}.holderpid"
rm -f "$HOLDER_PID_FILE"

_probe_start=$(uptime_sec)
PROBE_END=$((_probe_start + DURATION))

watchdog_start

if [ "$HOST_MODE" -eq 1 ]; then
	OTG_PREV=$(read_sf "$TYPEC_USB/otg_state")
	log_msg "otg_state before host: $OTG_PREV (restore will write 1, not read value)"
	HOST_ACTIVE=1
	if ! echo 2 >"$TYPEC_USB/otg_state"; then
		HOST_ACTIVE=0
		log_msg "error: cannot write host (2) to $TYPEC_USB/otg_state"
		echo "cannot write host to otg_state" >&2
		exit 1
	fi
	_hold_post=$(read_otg_state)
	printf '%s\n' "$_hold_post" >"${LOG}.holdbase"
	log_msg "otg_state host write: 2"
	holder_start
fi
probe_loop
log_msg "oipc_usb_probe done"
host_shutdown
exit 0