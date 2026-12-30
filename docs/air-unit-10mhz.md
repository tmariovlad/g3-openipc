# Setting an OpenIPC air unit for the goggles' own radio

The internal receiver of this mod receives 20 MHz channels by default, as a stock OpenIPC air unit transmits them
([a guide of its own](air-unit-20mhz.md)). With these steps the unit transmits 10 MHz, and the mod's channel width has to be set
to 10. Everything else the unit can be set to is decoded: MCS 0 to 7, with or without STBC and LDPC. The steps are for units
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
wifibroadcast cli -s .broadcast.mcs_index 2
wifibroadcast cli -s .broadcast.stbc 1        # 1 is what the first start sets
wifibroadcast cli -s .broadcast.ldpc 1        # the same
cli -s .video0.bitrate 4000
cli -s .video0.codec h265
```

| Setting | Why |
|---|---|
| channel 161 | the default of the mod; any from 94 up works if both sides have the same |
| `mlink` | stays at the 3994 of the first start: the decoder takes the longest packets there are |
| STBC, LDPC | both decode, and both help a weak signal. LDPC also costs the goggles less than the older code |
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
ps | grep -v grep | grep wfb_tx               # the video one has -M 2 -B 20 -S 1 -L 1
ps | grep -v grep | grep alink_drone          # nothing
```

`iw` shows what the driver was told, not what is on air; only a spectrum analyser or an SDR shows that the signal is
about 9 MHz wide. If it is not, the driver has a second way, `monitor_chan_override`, described in
[onboard-radio.md](onboard-radio.md).

`wifibroadcast start` sets 20 MHz again, so run the `iw` line, or restart the unit, after it.

## 4. Pair and receive

The goggles need the `gs.key` that belongs to the `drone.key` of the unit; put it in the mod's key slot. In the mod
choose the source `onboard`, the same channel, channel width 10 (it starts on 20), and the `link_id` of `/etc/wfb.yaml` (7669206 unless changed). If the
unit sends something that cannot be received (a 40 MHz channel, or MCS 8 and above), the log of `oipc_onboard` says which.

## Back to the old settings

```sh
cp /root/before-10mhz/wfb.yaml /root/before-10mhz/majestic.yaml /root/before-10mhz/rc.local /etc/
reboot
```
