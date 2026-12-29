#!/bin/sh
# USB-C OTG host probe for OpenIPC adapter bring-up on DJI Goggles 3 userland.
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Verified (host lane tests with fake sysfs only): read-only sampling and tree
# stability; --host rewrites otg_state to hold host on a ~1 s cadence against
# another writer and writes no other sysfs node; restore writes peripheral
# command 1 on exit/TERM (failed restore is logged while host-active stays set);
# missing/ambiguous typec_usb roots are refused before detach; detach prints a
# background PID and the child survives HUP; sampling ends on a wall-clock
# deadline from /proc/uptime so a slow finishing tool is not cut off by the
# watchdog; an independent watchdog caps host duration and restores peripheral
# even if the main process was SIGKILLed or the kill -TERM to it failed.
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

OIPC_SYS_CLASS="${OIPC_SYS_CLASS:-/sys/class}"
OIPC_USB_DEVICES="${OIPC_USB_DEVICES:-/sys/bus/usb/devices}"

usage() {
	echo "usage: $0 [--host] [--duration SEC] [--log FILE]" >&2
	echo "  --host          force USB OTG host (writes otg_state only; restores on exit)" >&2
	echo "  --duration SEC  sample period (default 120)" >&2
	echo "  --log FILE      log path (default /data/local/tmp/oipc_usb_probe.log)" >&2
	exit 2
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

case "$DURATION" in
'' | *[!0-9]*) echo "invalid --duration: $DURATION" >&2; exit 2 ;;
esac
case "$INTERVAL" in
'' | *[!0-9]*) INTERVAL=5 ;;
esac
if [ "$INTERVAL" -eq 0 ]; then
	echo "invalid OIPC_PROBE_INTERVAL: 0" >&2
	exit 2
fi
case "$HOLD_INTERVAL" in
'' | *[!0-9]*) HOLD_INTERVAL=1 ;;
esac
if [ "$HOLD_INTERVAL" -eq 0 ]; then
	echo "invalid OIPC_PROBE_HOLD_INTERVAL: 0" >&2
	exit 2
fi
case "$WATCHDOG_GRACE" in
'' | *[!0-9]*) WATCHDOG_GRACE=2 ;;
esac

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
		exit 1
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
		wait "$WATCHDOG_PID" 2>/dev/null || true
		WATCHDOG_PID=
	fi
}

watchdog_start() {
	watchdog_stop
	if [ "$DURATION" -eq 0 ]; then
		return
	fi
	(
		wd_limit=$((DURATION + WATCHDOG_GRACE))
		wd_timer_pid=
		wd_cleanup() {
			if [ -n "$wd_timer_pid" ]; then
				kill "$wd_timer_pid" 2>/dev/null || true
				wait "$wd_timer_pid" 2>/dev/null || true
			fi
			exit 0
		}
		trap 'wd_cleanup' INT TERM HUP
		sleep "$wd_limit" &
		wd_timer_pid=$!
		wait "$wd_timer_pid" || true
		wd_timer_pid=
		kill -TERM "$MAIN_PID" 2>/dev/null || true
		kill -KILL "$MAIN_PID" 2>/dev/null || true
		if [ "$HOST_MODE" -eq 1 ] && [ -n "$TYPEC_USB" ]; then
			if echo 1 >"$TYPEC_USB/otg_state" 2>/dev/null; then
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
		if echo 1 >"$TYPEC_USB/otg_state" 2>/dev/null; then
			log_msg "restore otg_state peripheral (write 1)"
			HOST_ACTIVE=0
		else
			log_msg "error: restore otg_state peripheral (write 1) failed"
		fi
	fi
}

on_term() {
	watchdog_stop
	log_msg "signal: restoring otg_state"
	restore_otg
	exit 143
}

log_typec() {
	if [ -z "$TYPEC_USB" ]; then
		return
	fi
	log_msg "typec otg_state=$(read_sf "$TYPEC_USB/otg_state") otg_state_str=$(read_sf "$TYPEC_USB/otg_state_str") attach_state=$(read_sf "$TYPEC_USB/attach_state") vbus_state=$(read_sf "$TYPEC_USB/vbus_state")"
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

log_wifi_iw() {
	if ! command -v iw >/dev/null 2>&1; then
		log_wifi_sysfs
		return
	fi
	tmp=$(iw_scratch)
	if [ "$IW_LIST_DONE" -eq 0 ]; then
		IW_LIST_DONE=1
		if iw list >"$tmp" 2>/dev/null; then
			log_msg "iw list begin"
			while IFS= read -r line; do
				log_msg "iw-list: $line"
			done <"$tmp"
			log_msg "iw list end"
		else
			log_msg "iw list: failed"
			rm -f "$tmp"
			log_wifi_sysfs
			return
		fi
	fi
	if iw dev >"$tmp" 2>/dev/null; then
		log_msg "iw dev begin"
		while IFS= read -r line; do
			log_msg "iw-dev: $line"
		done <"$tmp"
		log_msg "iw dev end"
	else
		log_msg "iw dev: failed"
		log_wifi_sysfs
	fi
	rm -f "$tmp"
}

hold_host() {
	if [ "$HOST_MODE" -eq 1 ] && [ -n "$TYPEC_USB" ]; then
		before=$(read_sf "$TYPEC_USB/otg_state")
		if ! echo 2 >"$TYPEC_USB/otg_state" 2>/dev/null; then
			log_msg "error: hold host rewrite to otg_state (2) failed"
			return
		fi
		if [ "$before" != "2" ]; then
			log_msg "host hold: otg_state was $before, rewrote 2"
		fi
	fi
}

probe_loop() {
	now=$(uptime_sec)
	PROBE_END=$((now + DURATION))
	last_log_at=$now

	log_typec
	log_usb_devices
	log_wifi_iw
	hold_host
	last_hold_at=$now

	while [ "$(uptime_sec)" -lt "$PROBE_END" ]; do
		now=$(uptime_sec)
		if [ $((now - last_hold_at)) -ge "$HOLD_INTERVAL" ]; then
			hold_host
			last_hold_at=$now
		fi
		if [ $((now - last_log_at)) -ge "$INTERVAL" ]; then
			log_typec
			log_usb_devices
			log_wifi_iw
			last_log_at=$now
		fi
		sl=$HOLD_INTERVAL
		rem=$((PROBE_END - now))
		if [ "$sl" -gt "$rem" ]; then
			sl=$rem
		fi
		[ "$sl" -gt 0 ] || break
		sleep "$sl" || break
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
	if [ "$HOST_MODE" -eq 1 ]; then
		sh "$0" --host --duration "$DURATION" --log "$LOG" </dev/null >/dev/null 2>&1 &
	else
		sh "$0" --duration "$DURATION" --log "$LOG" </dev/null >/dev/null 2>&1 &
	fi
	echo "$!"
	exit 0
fi

TYPEC_USB=$(resolve_typec_usb) || exit 1
trap 'watchdog_stop; restore_otg' EXIT
trap 'on_term' INT TERM

: >"$LOG" || {
	echo "cannot write log: $LOG" >&2
	exit 1
}

log_msg "oipc_usb_probe start host_mode=$HOST_MODE duration=${DURATION}s typec_usb=$TYPEC_USB"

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
	log_msg "otg_state host write: 2"
fi

watchdog_start
probe_loop
watchdog_stop
log_msg "oipc_usb_probe done"
restore_otg
exit 0