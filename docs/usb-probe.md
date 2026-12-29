# USB-C host probe (`tools/usb_probe.sh`)

On-device script to learn whether the goggles’ USB-C port can run as a **USB host**
with the OpenIPC RTL8812EU adapter (`0bda:a81a`). It is receive-only diagnostics:
it does not install mods, flash firmware, or use the radio.

Target environment: **root shell** on the goggles (Android userland), POSIX `sh`
and toybox tools. Optional `iw` when present.

## What it records

For the configured duration (default **120 s**), line-oriented log output with:

- Type-C role sysfs under `typec_usb`: `otg_state`, `otg_state_str`, `attach_state`,
  `vbus_state`
- Each USB device: `idVendor`, `idProduct`, `product`, `speed`, `bMaxPower`, with
  `0bda:a81a` highlighted
- Wi-Fi: `iw list` (once) and `iw dev` each sample if `iw` exists; otherwise
  `operstate` / `type` from `/sys/class/net`

Default log path: `/data/local/tmp/oipc_usb_probe.log` (override with `--log`).
Each run truncates that file before writing fresh samples.

`iw` output can include MAC addresses and Wi-Fi SSIDs. Redact those lines before
sharing a log from a public network.

The probe **detaches** and ignores hangup so it keeps running if the USB shell goes
away while the port is in host mode (ADB is often unavailable in that state).
Several Type-C role directories, none at all with `--host`, or an unwritable log
path are refused before detach (message on stderr). Without `--host`, a missing
role directory is only reported: the log still lists the USB devices and the
entries of the Type-C classes the kernel has.

## Read-only run (observe current role)

```sh
cd /path/to/mod/on/device   # wherever the mod tree is unpacked
sh tools/usb_probe.sh
```

This does not write sysfs. It prints the background PID and writes the log.

## Force host for the probe window

```sh
sh tools/usb_probe.sh --host
```

`--host` writes **only** `otg_state` on the external Type-C stack: host value `2`,
and restores peripheral with write `1` on normal exit, signals, or time limit. A
watchdog process enforces the limit independently; if the main probe hangs, the
watchdog terminates it and still performs the restore write. See the script header
for verified vs assumed OTG behaviour.

Options:

| Flag | Meaning |
|------|---------|
| `--duration SEC` | Sample for SEC seconds (default 120) |
| `--log FILE` | Log file path |

## Fetching the log

When USB debugging works again (peripheral/idle role), pull the file from a host:

```sh
adb shell cat /data/local/tmp/oipc_usb_probe.log
# or
adb pull /data/local/tmp/oipc_usb_probe.log .
```

If the session stayed in host mode until the duration ended, wait for restore or
power-cycle before ADB returns.

## Overrides (testing / multiple Type-C nodes)

| Variable | Default |
|----------|---------|
| `OIPC_SYS_CLASS` | `/sys/class` |
| `OIPC_USB_DEVICES` | `/sys/bus/usb/devices` |
| `OIPC_TYPEC_USB` | auto: sole `typec_usb_*/typec_usb` dir |
| `OIPC_PROBE_FOREGROUND` | set to any non-empty value to stay in foreground (tests) |
| `OIPC_PROBE_INTERVAL` | seconds between log samples (default 5; must not be 0) |
| `OIPC_PROBE_HOLD_INTERVAL` | seconds between host rewrites in `--host` mode (default 1) |
| `OIPC_PROBE_WATCHDOG_GRACE` | extra seconds before the watchdog forces restore (default 2) |

If more than one `typec_usb` role directory exists, set `OIPC_TYPEC_USB` to the
external port’s `.../typec_usb` directory.