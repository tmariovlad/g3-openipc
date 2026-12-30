# Setting an OpenIPC air unit for the goggles' own radio

The internal receiver of this mod decodes 20 MHz channels by default, for which there is
[a guide of its own](air-unit-20mhz.md), and 10 MHz channels with the mod's channel width set to 10; MCS 1 to 4, without
STBC and LDPC. A stock OpenIPC
air unit transmits 20 MHz, and its first start switches STBC and LDPC on. These steps change both. They are for units
with an RTL8812EU radio (RunCam WiFiLink 1 and 2, for example); the USB adapter path does not need them.

**Not tried yet on an air unit or with goggles.** The commands follow the
[start script of the OpenIPC firmware](https://github.com/OpenIPC/firmware/blob/215ffe18053e6c3886fa35dd0ad36376bd013855/general/package/wifibroadcast-ng/files/wifibroadcast)
and the [README of the radio driver](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md).
The reasons for each value are in [onboard-radio.md](onboard-radio.md).

Before you power the unit: antennas mounted, and a fan or another way to cool it.

## 1. Save the present settings

On the air unit (ssh or serial console):

```sh
lsusb | grep -i 0bda:a81a      # nothing printed: another radio, stop here
mkdir -p /root/before-10mhz
cp /etc/wfb.yaml /etc/majestic.yaml /etc/rc.local /root/before-10mhz/
cat /etc/wfb.yaml
```

## 2. Change them

```sh
wifibroadcast cli -s .wireless.channel 161
wifibroadcast cli -s .wireless.width 20       # stays 20: this is what wfb_tx is told
wifibroadcast cli -s .wireless.mlink 1500
wifibroadcast cli -s .broadcast.mcs_index 2
wifibroadcast cli -s .broadcast.stbc 0
wifibroadcast cli -s .broadcast.ldpc 0
cli -s .video0.bitrate 4000
cli -s .video0.codec h265
```

| Setting | Why |
|---|---|
| channel 161 | the default of the mod; any from 94 up works if both sides have the same |
| `mlink` 1500 | the decoder takes packets up to about 2,000 bytes at MCS 2; the first start sets 3994 |
| MCS 2 | 9.75 Mb/s on air at 10 MHz, 6.5 Mb/s after the 8/12 error correction |
| bitrate 4000 | leaves room for the peaks of the video and for telemetry |

Adaptive link changes MCS and bitrate by itself, so it has to be off. The start script knows only 20 and 40 MHz, so
the 10 MHz width is set after it. Both are done in `/etc/rc.local`, which runs last:

```sh
sed -i '/alink_drone/d' /etc/rc.local
grep -q '10MHz' /etc/rc.local || sed -i '$i iw wlan0 set channel 161 10MHz' /etc/rc.local
cat /etc/rc.local                             # the new line stands before the last one
reboot
```

If you use another channel, change it in both places.

## 3. Check

```sh
iw dev wlan0 info                             # channel 161 (5805 MHz), width: 10 MHz
ps | grep -v grep | grep wfb_tx               # the video one has -M 2 -B 20 -S 0 -L 0
ps | grep -v grep | grep alink_drone          # nothing
```

`iw` shows what the driver was told, not what is on air; only a spectrum analyser or an SDR shows that the signal is
about 9 MHz wide. If it is not, the driver has a second way, `monitor_chan_override`, described in
[onboard-radio.md](onboard-radio.md).

`wifibroadcast start` sets 20 MHz again, so run the `iw` line, or restart the unit, after it.

## 4. Pair and receive

The goggles need the `gs.key` that belongs to the `drone.key` of the unit; put it in the mod's key slot. In the mod
choose the source `onboard`, the same channel, channel width 10 (it starts on 20), and the `link_id` of `/etc/wfb.yaml` (7669206 unless changed). If the
unit still sends STBC, LDPC or a short guard interval, the log of `oipc_onboard` says which.

## Back to the old settings

```sh
cp /root/before-10mhz/wfb.yaml /root/before-10mhz/majestic.yaml /root/before-10mhz/rc.local /etc/
reboot
```
