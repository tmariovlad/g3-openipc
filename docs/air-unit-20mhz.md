# Setting an OpenIPC air unit for a first test at 20 MHz

An OpenIPC air unit transmits 20 MHz by itself, and the receiver decodes everything it can be set to on that width: MCS 0 to
7, with or without STBC and LDPC. So the kind of packet stays as the first start of the firmware sets it. What changes is
the bit rate, which is high there, and adaptive link, so that the first test always runs with the same values. They are
not a permanent limit: when the first picture is there, change one setting at a time and look at the result.

For units with an RTL8812EU radio (RunCam WiFiLink 1 and 2, for example). For 10 MHz use
[air-unit-10mhz.md](air-unit-10mhz.md) instead.

**Not tried yet on an air unit or with goggles.** The commands follow the
[start script](https://github.com/OpenIPC/firmware/blob/215ffe18053e6c3886fa35dd0ad36376bd013855/general/package/wifibroadcast-ng/files/wifibroadcast)
and the [default settings](https://github.com/OpenIPC/firmware/blob/215ffe18053e6c3886fa35dd0ad36376bd013855/general/package/wifibroadcast-ng/files/wfb.yaml)
of the OpenIPC firmware.

Before you power the unit: antennas mounted, and a fan or another way to cool it.

## 1. Save the present settings

On the air unit (ssh or serial console):

```sh
lsusb | grep -i 0bda:a81a      # nothing printed: another radio, stop here
mkdir -p /root/before-20mhz
cp /etc/wfb.yaml /etc/majestic.yaml /etc/rc.local /root/before-20mhz/
cat /etc/wfb.yaml
```

## 2. Change them

```sh
wifibroadcast cli -s .wireless.channel 161
wifibroadcast cli -s .wireless.width 20
wifibroadcast cli -s .broadcast.mcs_index 2
wifibroadcast cli -s .broadcast.stbc 1
wifibroadcast cli -s .broadcast.ldpc 1
cli -s .video0.bitrate 4000
cli -s .video0.codec h265
sed -i '/alink_drone/d' /etc/rc.local         # adaptive link changes MCS and bit rate by itself
sed -i '/10MHz/d' /etc/rc.local               # only there if you followed the 10 MHz guide
cat /etc/rc.local
reboot
```

| Setting | After the first start | For the first test | Why |
|---|---|---|---|
| channel | 161 | 161 | 5805 MHz, also the default of the mod |
| width | 20 | 20 | 40 MHz is too wide for the goggles' radio |
| `mcs_index` | 2 | 2 | 19.5 Mb/s on air, 13 Mb/s after the 8/12 error correction |
| `stbc` | 1 | 1 | both antennas of the unit send the data: one of them in a bad place costs less |
| `ldpc` | 1 | 1 | needs less signal than the older error correction (BCC), and less of the goggles' processor |
| guard interval | long | long | the start script has no option for the short one; nothing to do |
| `mlink` | 3994 | 3994 | the decoder takes the longest packets there are |
| `bitrate` | 8000 | 4000 | see below |

**Bit rate.** The air could carry more than 4 Mb/s, but the goggles' processor has to decode it all. By our calculation
it keeps up with a video of 4 to 5 Mb/s; that was worked out on a computer and not measured on goggles. Raise it only
after a test in which the log shows no lost packets.

## 3. Check

```sh
iw dev wlan0 info                             # channel 161 (5805 MHz), width: 20 MHz
ps | grep -v grep | grep wfb_tx               # the video one has -M 2 -B 20 -S 1 -L 1
ps | grep -v grep | grep alink_drone          # nothing
```

This shows what the programs were told. What is really on air, a recording shows: [recordings.md](recordings.md).

## 4. Receive

In the mod choose the source `onboard`, channel 161, width 20, antennas 4, all of them the defaults, and the `link_id` of
`/etc/wfb.yaml` (7669206 unless changed). If there is no picture, try antennas 1: the goggles then receive with one
antenna, which needs less of the radio to work. The goggles need the `gs.key` that belongs to the `drone.key` of the unit.

Start with the recording test. It needs no key and nothing installed on the goggles.

## Back to the old settings

```sh
cp /root/before-20mhz/wfb.yaml /root/before-20mhz/majestic.yaml /root/before-20mhz/rc.local /etc/
reboot
```
