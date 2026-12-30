# Onboard radio (Sparrow2) vs OpenIPC air unit PHY

This note ties **OpenIPC wifibroadcast-ng** transmit defaults on the air unit to the
**Falcon 10 MHz OFDM decoder** reused in `service/onboard/` for DJI Goggles 3 onboard
receive. Every factual claim names a public repository, commit, file, and line; where the
claim rests on an external tree, the cited source line(s) are quoted in a blockquote
immediately below.

## Short answers

| Question | Answer |
|----------|--------|
| Does **stock** OpenIPC firmware transmit **10 MHz** channels? | **No.** `wfb.yaml` sets `width: 20`; `wifibroadcast` maps width only to **HT20** or **HT40+** (quotes under **Stock OpenIPC**). |
| Can a **configured** OpenIPC air unit transmit **10 MHz**? | **Driver-dependent.** The **`8812eu`** driver (rtl88x2eu) maps `NL80211_CHAN_WIDTH_10` to `CHANNEL_WIDTH_10` and documents **`iw … 10MHz`** injection; the OpenIPC **`88XXau`** fork can report 10 MHz width but its cfg80211 setter treats `NL80211_CHAN_WIDTH_10` as unsupported (falls back to 20 MHz). **`8733bu`** has **no** recipe in the pinned firmware tree — **10 MHz unverified**. Stock `wifibroadcast` never sets 10 MHz. End-to-end decode on goggles is **not** confirmed on hardware. |
| What must match the goggles onboard decoder? | **10 MHz** half-band PHY, or **20 MHz** HT20, the mod's default width (this mod only, not Falcon), and one spatial stream: **HT mixed (HT-MF)** with **MCS 0–7**, **BCC or LDPC**, **with or without STBC**, **long or short guard interval**, or legacy **802.11a** at **QPSK R=3/4**. 40 MHz and MCS 8 and above cannot be received. Falcon’s own decoder takes only MCS 1–4 with BCC, no STBC and the long guard interval, and has a MAC filter (`FC0 == 0x08`, `FC1 & 0x04 == 0`, and both Falcon address copies) that the port here turns off ([`service/onboard/README.md`](../service/onboard/README.md)). All of this is tested **on the host only**. |

---

## Stock OpenIPC: not 10 MHz

OpenIPC firmware at [c8bbce9e37310ce42a6b93bdbf8662ae033520de](https://github.com/OpenIPC/firmware/commit/c8bbce9e37310ce42a6b93bdbf8662ae033520de).

The shipped `wfb.yaml` fixes **20 MHz** channel width and broadcast PHY indices ([`wfb.yaml`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) lines 1–13):

```yaml
wireless:
  txpower: 1
  channel: 161
  width: 20
  mlink: 1500
broadcast:
  mcs_index: 2
  ...
  stbc: 0
  ldpc: 0
  link_id: 7669206
```

Stock **`link_id`** is **7669206** ([`wfb.yaml`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) line 13, quoted above). `load_config` merges YAML into shell variables via `wfb_yaml` ([`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 10–16, 20–23):

```sh
wfb_yaml() {
	if [ -e "$1" ]; then
		while IFS=: read -r key value; do
			key=$(eval echo "$key")
			value=$(eval echo "$value")
			export "$key=$value"
		done < "$1"
	fi
}
```

`video_settings()` may write **STBC 1** and **LDPC 1** into `/etc/wfb.yaml` for **88XXau** / **8812eu** on first boot ([`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 152–165):

```sh
			"0bda:8812" | "0bda:881a" | "0b05:17d2" | "2357:0101" | "2604:0012")
				...
				wifibroadcast cli -s .broadcast.stbc 1
				wifibroadcast cli -s .broadcast.ldpc 1
				;;

			"0bda:a81a")
				...
				wifibroadcast cli -s .broadcast.stbc 1
				wifibroadcast cli -s .broadcast.ldpc 1
```

On **first boot** when `/etc/system.ok` is absent, `start()` calls `load_config`, then later `video_settings()`, then `start_broadcast` ([`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 212–228):

```sh
start() {
	load_config
	load_modules
	load_mlink
	load_interface

	if [ ! -e /etc/system.ok ]; then
		video_settings
		touch /etc/system.ok
		killall -1 majestic
	fi

	stop
	start_broadcast
	start_tunnel
	start_telemetry
}
```

(lines 212–228.) `load_config` runs once at the top of `start()` and is **not** called again after `video_settings`. `start_broadcast` passes `-S "$stbc" -L "$ldpc"` from those shell variables ([`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 114–115), so the **first** `wfb_tx` on the first-boot `start` invocation still uses **STBC/LDPC 0** from the initial `load_config`; `video_settings` persists **1** in `/etc/wfb.yaml` for **later** service starts. Force **stbc 0** and **ldpc 0** for Falcon decode either way ( **`8733bu`** branch quoted under **`8733bu`** below).

The `load_interface` function maps `width` only to **`HT20`** or **`HT40+`** for `iw` — no 10 MHz branch (lines 95–99):

```sh
	[ "$width" = "40" ] && wfb_width=HT40+ || wfb_width=HT20
	iw "$wfb_dev" set channel "$channel" "$wfb_width"
```

`start_broadcast` runs **`wfb_tx`** with **`-B "$width"`** (20 or 40 from config), **`-S "$stbc"`**, **`-L "$ldpc"`**, and **no `-p`** (lines 112–115):

```sh
	wfb_tx -K "$wfb_key" -M "$mcs_index" -B "$width" -k "$fec_k" -n "$fec_n" -U rtp_local \
		-S "$stbc" -L "$ldpc" -i "$link_id" -C 8000 -J 10 -E 5000 "$wfb_dev" &> /dev/null &
```

So a **stock** air unit transmits **20 MHz (or 40 MHz if `width` is 40)**, not 10 MHz.

---

## Wi‑Fi modules, drivers, and 10 MHz capability

`load_modules` in [`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) (lines 26–67) picks `driver` from USB IDs:

```sh
			"0bda:8812" | "0bda:881a" | "0b05:17d2" | "2357:0101" | "2604:0012")
				driver=88XXau
				;;
			"0bda:a81a")
				driver=8812eu
				;;
			"0bda:f72b" | "0bda:b733")
				driver=8733bu
				;;
```

Package pins ([`rtl8812au-openipc.mk`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl8812au-openipc/rtl8812au-openipc.mk) lines 7–8, [`rtl88x2eu-openipc.mk`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl88x2eu-openipc/rtl88x2eu-openipc.mk) lines 7–8):

```make
RTL8812AU_OPENIPC_SITE = $(call github,openipc,realtek-wlan,$(RTL8812AU_OPENIPC_VERSION))
RTL8812AU_OPENIPC_VERSION = rtl8812au_fpv
...
RTL88X2EU_OPENIPC_SITE = $(call github,libc0607,rtl88x2eu-20230815,$(RTL88X2EU_OPENIPC_VERSION))
RTL88X2EU_OPENIPC_VERSION = HEAD
```

| USB IDs | Module | Upstream (read for quotes below) | 10 MHz (from sources) |
|---------|--------|----------------------------------|------------------------|
| `0bda:8812` … | `88XXau` | [OpenIPC/realtek-wlan](https://github.com/OpenIPC/realtek-wlan) branch **`rtl8812au_fpv`** (quotes below use tip [ee92cdf…](https://github.com/OpenIPC/realtek-wlan/commit/ee92cdfa8c9e19321157df53471f891d69ba29a9); a given image may track another commit on that branch — **unverified** per pin in [`rtl8812au-openipc.mk`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl8812au-openipc/rtl8812au-openipc.mk) line 8) | HAL can **report** 10 MHz to userspace; **`iw set channel … 10MHz`** path falls back to 20 MHz — see quotes. |
| `0bda:a81a` | `8812eu` | [libc0607/rtl88x2eu-20230815](https://github.com/libc0607/rtl88x2eu-20230815) @ [12977e4013ecafbae993b3b08d46bff87d6d7c67](https://github.com/libc0607/rtl88x2eu-20230815/commit/12977e4013ecafbae993b3b08d46bff87d6d7c67) | cfg80211 maps **10 MHz** width; README documents monitor **injection** — see quotes. |
| `0bda:f72b`, `0bda:b733` | `8733bu` | Script only; **no** `8733bu` recipe in firmware `c8bbce9` | **Unverified** for 10 MHz TX. |

### `8812eu` (rtl88x2eu) — 10 MHz via cfg80211 and README

[`ioctl_cfg80211.c`](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/os_dep/linux/ioctl_cfg80211.c) lines 7391–7393:

```c
	case NL80211_CHAN_WIDTH_10:
		*bw = CHANNEL_WIDTH_10;
		*offset = HAL_PRIME_CHNL_OFFSET_DONT_CARE;
		break;
```

[README.md](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md) lines 91–93:

```text
 - Set `iw <wlan> set channel <same_channel> <10MHz>` on both air & ground
 - Set the inject packet's radiotap header with any **20MHz bandwidth** modulation (legacy/HT20/VHT20; e.g. `-B 20` in `wfb_tx`)
```

Optional centre-frequency override ([`rtw_proc.c`](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/os_dep/linux/rtw_proc.c) lines 1609–1612):

```text
	 - use 'iw' to set the bandwidth to 10MHz in any channel
	 - use '-B 20' in 'wfb-ng' or any other tools
	 - echo "201 10" > monitor_chan_override
```

### `88XXau` (OpenIPC realtek-wlan `rtl8812au_fpv`)

When the adapter is already at `CHANNEL_WIDTH_10`, cfg80211 **reports** that width ([`ioctl_cfg80211.c`](https://github.com/OpenIPC/realtek-wlan/blob/ee92cdfa8c9e19321157df53471f891d69ba29a9/os_dep/linux/ioctl_cfg80211.c) lines 4954–4957):

```c
      case CHANNEL_WIDTH_10:
	width = NL80211_CHAN_WIDTH_10;
	center_freq = control_freq;
	break;
```

The monitor/channel **setter** does **not** assign `CHANNEL_WIDTH_10` for `NL80211_CHAN_WIDTH_10`; it falls through to **20 MHz** (lines 5132–5138):

```c
	case NL80211_CHAN_WIDTH_5:
	case NL80211_CHAN_WIDTH_10:
#endif
	default:
		target_width = CHANNEL_WIDTH_20;
		target_offset = HAL_PRIME_CHNL_OFFSET_DONT_CARE;
		break;
```

Do **not** assume **`8733bu`** shares the rtl88x2eu 10 MHz path — it is a separate module with **unverified** narrowband support in the pinned firmware tree.

### Related: [svpcom/rtl8812au](https://github.com/svpcom/rtl8812au) @ [3577999972f350a2213e7509ae1f371b99fc96ab](https://github.com/svpcom/rtl8812au/commit/3577999972f350a2213e7509ae1f371b99fc96ab) (not necessarily the OpenIPC `88XXau` binary)

Report path in [`ioctl_cfg80211.c`](https://github.com/svpcom/rtl8812au/blob/3577999972f350a2213e7509ae1f371b99fc96ab/os_dep/linux/ioctl_cfg80211.c) (lines 4958–4961):

```c
      case CHANNEL_WIDTH_10:
	width = NL80211_CHAN_WIDTH_10;
	center_freq = control_freq;
	break;
```

Efuse bandwidth caps include **10 MHz** ([`rtw_efuse.c`](https://github.com/svpcom/rtl8812au/blob/3577999972f350a2213e7509ae1f371b99fc96ab/core/efuse/rtw_efuse.c) lines 2972–2977):

```c
	(BW_CAP_160M | BW_CAP_80M | BW_CAP_40M | BW_CAP_20M | BW_CAP_10M | BW_CAP_5M),
	...
	(BW_CAP_80M | BW_CAP_40M | BW_CAP_20M | BW_CAP_10M | BW_CAP_5M),
```

### `8733bu`

[`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 168–173 force **STBC/LDPC off** on first `video_settings`:

```sh
			"0bda:f72b" | "0bda:b733")
				driver=8733bu
				...
				wifibroadcast cli -s .broadcast.stbc 0
				wifibroadcast cli -s .broadcast.ldpc 0
```

**10 MHz transmit for `8733bu` is unverified** (no driver package in firmware `c8bbce9`).

---

## Default MCS, STBC, LDPC, and guard interval (air unit)

### Configuration files and startup

| Parameter | Stock default | Source |
|-----------|---------------|--------|
| MCS index | **2** | `mcs_index: 2` in [`wfb.yaml`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) line 7 (quoted above) |
| Channel width | **20 MHz** (→ HT20 via `iw`) | `width: 20`; `load_interface` HT20/HT40+ quotes above |
| STBC | **0** in `wfb.yaml`; **88XXau** / **8812eu** get **1** written to `/etc/wfb.yaml` on first boot (`video_settings`); **first** `start_broadcast` on that boot still passes **0** (no reload) | `stbc: 0`; `video_settings` and `start()` order above |
| LDPC | same pattern as STBC | `ldpc: 0`; same sources |
| Guard interval | **Long** (`short_gi = 0`; no `-G` on stock `wfb_tx`) | See wfb-ng quotes below |

OpenIPC pins **wfb-ng** at [ae2122c1fb70cd215bbc2e1b517b7b91f9401220](https://github.com/svpcom/wfb-ng/commit/ae2122c1fb70cd215bbc2e1b517b7b91f9401220) ([`wifibroadcast-ng.mk`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/wifibroadcast-ng.mk) line 7):

```make
WIFIBROADCAST_NG_VERSION = ae2122c1fb70cd215bbc2e1b517b7b91f9401220
```

This mod vendors wfb-ng at [1e7f0bd…](https://github.com/svpcom/wfb-ng/commit/1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3) (`third_party/wfb-ng/`) where `wfb_tx` defaults include `radio_port=0`, `bandwidth=20`, and `short_gi=0` ([`tx.cpp`](../third_party/wfb-ng/src/tx.cpp) lines 1594–1606). For OpenIPC's pinned `ae2122c`, this document treats matching defaults as **inferred from 1e7f0bd and unverified here**.

### First-boot `video_settings` overrides (STBC/LDPC)

Covered by the `video_settings` shell quotes in **Stock OpenIPC** and **`8733bu`**. **`8733bu`** keeps **stbc 0 / ldpc 0** while **88XXau** / **8812eu** get **1**. `load_config` merges `/rom` and `/etc` `wfb.yaml`:

```sh
load_config() {
	wfb_yaml /rom"$wfb_cfg"
	wfb_yaml "$wfb_cfg"
	[ ! -e "$wfb_key" ] && wfb_key=/rom"$wfb_key"
}
```

([`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 20–23.) `start_broadcast` passes `-S "$stbc" -L "$ldpc"` (lines 114–115).

### wfb-ng radiotap behaviour (what `-S`, `-L`, `-G`, `-B` mean)

HT MCS flags ([wfb-ng@1e7f0bd `wifibroadcast.cpp`](https://github.com/svpcom/wfb-ng/blob/1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3/src/wifibroadcast.cpp) lines 201–240):

```c
        case 10:
        case 20:
            flags |= IEEE80211_RADIOTAP_MCS_BW_20;
            break;
...
        if (short_gi)
        {
            flags |= IEEE80211_RADIOTAP_MCS_SGI;
        }
...
        if (ldpc)
        {
            flags |= IEEE80211_RADIOTAP_MCS_FEC_LDPC;
        }
```

**`-B 10` and `-B 20`** both set the **HT 20 MHz** radiotap bandwidth flag (same `case 10` / `case 20` block). RF bandwidth still follows **`iw`** on the adapter (rtl88x2eu README 10 MHz quotes above).

---

## Falcon onboard decoder contract (g3-openipc `service/onboard/`)

The onboard demodulator is **[Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon) @ [6511e516c225375950d3e0d9d5ceb6f2df4fd497](https://github.com/djedenn/Tinkerglass-Mod-Falcon/commit/6511e516c225375950d3e0d9d5ceb6f2df4fd497)** copied into this mod (`service/onboard/README.md` lines 3–5). Behaviour below is from the in-tree sources (equivalent to that Falcon commit).

### Supported PHY modes and MCS

The decoder takes **HT mixed format (HT-MF) with MCS 0–7** and **legacy 802.11a QPSK 3/4**, both half-clocked at 10 MHz or at full rate in 20 MHz. `parse_htsig` in [`ofdm_fft_eq.c`](../service/onboard/ofdm_fft_eq.c) refuses what cannot be received:

- **40 MHz**: the goggles' radio delivers less than that. Counted in `ht_wide`.
- **MCS 8 and above** (two spatial streams), and extension streams. Counted in `ht_streams`.
- **Aggregates (A-MPDU)**: several packets in one frame. wfb-ng does not send them; a neighbour's would cost every retry
  and look like a bad link. Counted in `ht_aggregate`.

When there are several of these, `oipc_onboard` writes to its log what they are, once for each kind, and which setting is the reason if they are the air unit's. They may be a neighbour's.

**HT mixed (HT-MF)** detection uses **L-SIG**, then **HT-SIG** (Q-BPSK on HT-SIG1 vs legacy BPSK):

- `service/onboard/ofdm_fft_eq.c`: the comment `Detect HT-MF 10 MHz vs Legacy`, and `read_htsig`.

Legacy **11a** path uses **48 OFDM data tones** (`n_data_tones = 48`, `g_ofdm_data_idx_48`, `deint_96`, `n_cbps = 96`) and a fixed **n_dbps = 72** (QPSK 3/4), not HT. **HT** uses **52** data tones after HT-LTF ([`ofdm_fft_eq.c`](../service/onboard/ofdm_fft_eq.c), `ofdm_sync_and_demod`; [`ofdm_types.h`](../service/onboard/ofdm_types.h) line 10 lists **48** data tones for legacy 11a).

- `ofdm_sync_and_demod` in [`ofdm_fft_eq.c`](../service/onboard/ofdm_fft_eq.c) (`n_dbps` … `72u` when not HT).

### Error correction and STBC

- **BCC** at the rates 1/2, 2/3, 3/4 and 5/6: [`ofdm_viterbi.c`](../service/onboard/ofdm_viterbi.c).
- **LDPC**, all three block lengths: [`ofdm_ldpc.c`](../service/onboard/ofdm_ldpc.c).
- **STBC** with one spatial stream, from one antenna or four: `demod_stbc` in [`ofdm_fft_eq.c`](../service/onboard/ofdm_fft_eq.c).

Falcon's original decoder has neither LDPC nor STBC.

### Guard interval

Long and short; HT-SIG says which. wfb-ng and the OpenIPC script use the long one (`short_gi = 0`, no `-G short`).

### Falcon MAC filter vs wfb-ng frames

Matching PHY settings alone is **not** enough for onboard decode. In code, `ofdm_check_falcon_mac_hdr` requires `psdu[0] == 0x08`, **FC1 bit `0x04` (More Fragments) clear** (`psdu[1] & 0x04 == 0`; Protected Frame is **`0x40`**, not tested here), and both Falcon address copies (`SA` and `BSSID`) equal `57:42:46:41:4C:02` ([`ofdm_tables.c`](../service/onboard/ofdm_tables.c) line 17; `ofdm_check_falcon_mac_hdr` in [`ofdm_rx.c`](../service/onboard/ofdm_rx.c)).

wfb-ng’s default 802.11 header is **FC = 0x08 0x01** plus `57:42` + 32-bit `channel_id` in both address fields ([`third_party/wfb-ng/src/wifibroadcast.hpp`](../third_party/wfb-ng/src/wifibroadcast.hpp) lines 176–177, 189–193; [`tx.cpp`](../third_party/wfb-ng/src/tx.cpp) lines 269–271). That FC value still passes Falcon's check (`0x01 & 0x04 == 0`); the practical mismatch is usually addresses.

Those addresses can be made to match from the air unit: `channel_id = (link_id << 8) + radio_port` ([`tx.cpp`](../third_party/wfb-ng/src/tx.cpp) line 1803). The Falcon BSSID bytes spell **FAL** + port: use **`link_id` decimal `4604236`** (same value as hex `0x46414C`) and **`radio_port = 2`**, which yields `channel_id = 0x46414C02`, i.e. `57:42:46:41:4C:02` in both address fields.

**Both ends must pass `-i` as decimal, not hex.** Vendored `wfb_tx` parses `-i` with base-10 `atoi`, so `-i 0x46414C` is read as **`0`**:

```c
case 'i':
    link_id = ((uint32_t)atoi(optarg)) & 0xffffff;
```

([`third_party/wfb-ng/src/tx.cpp`](../third_party/wfb-ng/src/tx.cpp) lines 1697–1698.) Goggles `oipc_rx` is the same:

```c
link_id = (uint32_t)strtoul(optarg, NULL, 10) & OIPC_WFB_LINK_ID_MASK;
```

([`service/oipc_rx.c`](../service/oipc_rx.c) lines 799–800.) Typing hex on either side gives `link_id == 0` and a mismatched `channel_id` versus a decimal-configured peer; with Falcon MAC filtering enabled, addresses no longer match `57:42:46:41:4C:02`. On the air unit use **`-i 4604236`** (and the same on goggles). OpenIPC-shipped `wfb_tx` is pinned to [ae2122c…](https://github.com/svpcom/wfb-ng/commit/ae2122c1fb70cd215bbc2e1b517b7b91f9401220); matching base-10 `-i` parsing there is **inferred from the vendored 1e7f0bd code path and unverified in this checkout**.

OpenIPC's `wifibroadcast` **`start_broadcast`** passes `-i "$link_id"` but **no `-p`** (quote under **Stock OpenIPC**), so any non-zero `radio_port` requires editing that invocation. This document treats `radio_port=0` as the default by vendored `1e7f0bd` behaviour and marks parity on `ae2122c` as **inferred/unverified**. On goggles, `oipc_rx` must use the same `link_id`/`radio_port` pair because it checks the resulting session `channel_id` ([`oipc_rx.c`](../service/oipc_rx.c) lines 525, 776–777, 802–803, 819; [`oipc_wire.c`](../service/oipc_wire.c) lines 37–40).

On Sparrow2 capture Falcon's transport enables **`mac_filter = 1`** (`transport_sparrow2_sdr.c` there). With filtering on, the Viterbi stage can **abort early** when partial header checks fail ([`ofdm_viterbi.c`](../service/onboard/ofdm_viterbi.c), the `mac_filter` checks). Normal delivery applies to **FCS-good** frames only: they are emitted when `!mac_filter || meta->mac_matched` ([`ofdm_rx.c`](../service/onboard/ofdm_rx.c)). For **FCS-bad** frames, a salvage path can still deliver regardless of `mac_filter` if at least one sub-block validates and either one Falcon address matches or at least two sub-blocks validate; that path sets `meta->mac_matched = 1` itself ([`ofdm_rx.c`](../service/onboard/ofdm_rx.c)). This describes Falcon's original code: the port in this mod sets `mac_filter = 0` and no longer has the salvage path or the early abort ([`service/onboard/README.md`](../service/onboard/README.md)).

### Mapping: air unit defaults vs onboard support

| Air setting (stock / typical) | Falcon onboard |
|------------------------------|----------------|
| **20 MHz** HT20 (`width: 20`) | **Unsupported in Falcon**. This mod takes it with the setting `width_mhz` = 20, the default, from 30.72 MS/s samples of its own radio programs, all four antennas combined or one (setting `antennas`); tested **on the host only** ([`service/onboard/README.md`](../service/onboard/README.md), section "20 MHz"). |
| **MCS 0–7** | **Supported**, packets up to 4096 bytes in all of them. Falcon: MCS 1–4, up to 2048 bytes. |
| **MCS 8 and above, 40 MHz, VHT** | **Cannot be received**: two streams at once, or wider than the radio. |
| **STBC 0 or 1** (first-boot `video_settings` sets 1) | **Supported.** Falcon: only 0. |
| **LDPC 0 or 1** (same) | **Supported.** Falcon: only 0. |
| **Long or short guard interval** | **Supported.** Falcon: only long. |
| **wfb-ng MAC header** | **Dropped** for **stock** `link_id` / `radio_port` while Falcon MAC filter is on; matches after step 3's **`-i 4604236 -p 2`** (see above). |

---

### Frame-length limits

The longest frame is `OFDM_MAX_PSDU_BYTES` = 4096 bytes with its MAC header and checksum ([`ofdm_types.h`](../service/onboard/ofdm_types.h)). wfb-ng makes at most 4049 (`WIFI_MTU 4045` in [`wifibroadcast.hpp`](../third_party/wfb-ng/src/wifibroadcast.hpp) line 115, and 4 bytes of checksum), so every one of its packets fits.

A capture holds `OFDM_MAX_BURST_RAW` = 163840 samples, 10.7 ms at 10 MHz and half of that at 20 MHz. The longest frame at MCS 0 takes 10.2 ms at 10 MHz. Falcon's limits were 2048 bytes and 26624 samples, which at MCS 1 and 2 left room for about 1330 and 2005 bytes.

---

## What to change on the air unit (for onboard goggles receive)

These follow from the sources above; none were exercised on hardware for this document.

1. **Use a driver that exposes 10 MHz** — documented for **`8812eu`**: `iw dev wlan0 set channel <ch> 10MHz` plus radiotap **`-B 20`** (rtl88x2eu README lines 91–93, quoted above). **`88XXau`** OpenIPC fork cfg80211 **set** does not apply 10 MHz width (quotes above); treating **`8733bu`** as 10 MHz-capable is **unverified**. Stock `load_interface` **must be extended or overridden** — it only sets HT20/HT40+ (`load_interface` quote above).

2. **Align wfb-ng with 10 MHz practice** on rtl88x2eu-class hardware: keep **`-B 20`** (or try **`-B 10`**) while **`iw` is on 10 MHz** ([rtl88x2eu `rtw_proc.c`](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/os_dep/linux/rtw_proc.c) lines 1609–1612). For **8812EU** monitor centre frequency, **`monitor_chan_override`** may be required (same file, lines 1604–1612). **Unverified** on every OpenIPC board + module combination.

3. **Set the Falcon-compatible address tuple** if MAC filtering stays enabled: configure **`link_id` = `4604236`** (decimal; **do not** pass `0x46414C` — see **Falcon MAC filter vs wfb-ng frames**) and **`radio_port` = `2`**, so `channel_id = 0x46414C02` (`57:42:46:41:4C:02`) on both sides. On the air unit, edit the `wifibroadcast` script **`start_broadcast`** line to pass **`-p 2`** to `wfb_tx` (stock lines 112–115 pass `-i` only; default `radio_port` is **0** in [`tx.cpp`](../third_party/wfb-ng/src/tx.cpp) lines 1594, 1650–1651). Set **`broadcast.link_id`** in `/etc/wfb.yaml` (or `wifibroadcast cli -s .broadcast.link_id 4604236`) to **`4604236`** so `load_config` exports **`link_id`** for `-i "$link_id"` — stock ships **`link_id: 7669206`** ([`wfb.yaml`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) line 13; `wfb_yaml` export quoted under **Stock OpenIPC**). Start goggles **`oipc_rx`** with **`-i 4604236 -p 2`** ([`oipc_rx.c`](../service/oipc_rx.c) lines 799–803, 819; [`wifibroadcast.hpp`](../third_party/wfb-ng/src/wifibroadcast.hpp) lines 176–177, 189–193; [`tx.cpp`](../third_party/wfb-ng/src/tx.cpp) line 1803).

4. **Choose `broadcast.mcs_index`** by range and bit rate. Any value from 0 to 7 is decoded, with packets of any length wfb-ng makes; what each needs in signal and processor time is in [`service/onboard/README.md`](../service/onboard/README.md). wfb-ng accepts **UDP video payload** up to **`MAX_PAYLOAD_SIZE`** (not the **`WIFI_MTU` 4045** injected-packet ceiling):

```c
#define WIFI_MTU  4045  // Max injected packet size including all wfb-headers.
...
#define MAX_PAYLOAD_SIZE (WIFI_MTU - sizeof(ieee80211_header) - sizeof(wblock_hdr_t) - crypto_aead_chacha20poly1305_ABYTES - sizeof(wpacket_hdr_t))
```

([`wifibroadcast.hpp`](../third_party/wfb-ng/src/wifibroadcast.hpp) lines 115, 297–298.) `wfb_tx` **truncates** larger UDP reads to `MAX_PAYLOAD_SIZE` ([`tx.cpp`](../third_party/wfb-ng/src/tx.cpp) lines 1071–1073). Over the air, the **802.11 PSDU** is larger than the UDP payload by the wfb-ng **IEEE 802.11 MAC header**, **block/packet headers**, **ChaCha20-Poly1305 tag**, and **4-byte FCS** — **about 56 bytes** for a typical encrypted data fragment. OpenIPC sets interface MTU from **`wireless.mlink`** (default **1500** in `wfb.yaml`) and aligns Majestic **`rtsp.naluSize`** to **`mlink - 100`** in `load_mlink` ([`wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 75–91):

```sh
	ifconfig "$wfb_dev" mtu "$mlink"
	...
	nalu=$((mlink - 100))
	if [ "$(cli -g .rtsp.naluSize)" != "$nalu" ]; then
		cli -s .rtsp.naluSize "$nalu"
```

Shorter packets lose less when one is lost, and at a low MCS a long one is on air for milliseconds.

5. **`broadcast.stbc` and `broadcast.ldpc` may stay as they are.** With one antenna STBC helps against fading, and LDPC needs less signal and less processor time than BCC. Falcon's own decoder needs both at 0.

6. **The guard interval may be long or short** (long is the default — [wfb-ng@1e7f0bd `tx.cpp`](https://github.com/svpcom/wfb-ng/blob/1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3/src/tx.cpp) lines 1604–1606). The short one gives a ninth more bit rate and stands less echo.

7. **Match frequency** to the goggles Sparrow2 band plan (out of scope for OpenIPC tree; onboard capture uses 10 MHz `bw_code` in FIQ metadata — [`fiq1.h`](../service/onboard/fiq1.h) line 40: `bw_code` **4 = 10 MHz**).

8. **Goggles software (out of air-unit scope):** disable Falcon MAC filtering, or ensure the **air unit** emits frames that match Falcon’s address contract (with FC0 data and **FC1 bit `0x04` (More Fragments) clear**; see **Falcon MAC filter vs wfb-ng frames**). The port in [`service/onboard/`](../service/onboard/README.md) already turns that filter off, so this step needs no further change; onboard receive has been tested **on the host only**.

---

## Unverified / out of scope

- **Over-the-air confirmation** that each OpenIPC-supported USB module produces a **10 MHz HT-MF** waveform decodable by Falcon when only software sources above are followed.
- **`88XXau` / OpenIPC realtek-wlan:** cfg80211 **set** path does not apply `CHANNEL_WIDTH_10` (quotes above); whether another API (WEXT, module param, or patched script) achieves 10 MHz TX on shipped images is **not** confirmed here.
- **Exact git revision** of [libc0607/rtl88x2eu-20230815](https://github.com/libc0607/rtl88x2eu-20230815) baked into a given image when the recipe uses `RTL88X2EU_OPENIPC_VERSION = HEAD` ([`rtl88x2eu-openipc.mk`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl88x2eu-openipc/rtl88x2eu-openipc.mk) line 8); quotes use commit [12977e4…](https://github.com/libc0607/rtl88x2eu-20230815/commit/12977e4013ecafbae993b3b08d46bff87d6d7c67).
- **OpenIPC `88XXau` binary:** firmware pins branch name **`rtl8812au_fpv`** ([`rtl8812au-openipc.mk`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl8812au-openipc/rtl8812au-openipc.mk) line 8), not a fixed commit; quotes from [ee92cdf…](https://github.com/OpenIPC/realtek-wlan/commit/ee92cdfa8c9e19321157df53471f891d69ba29a9) are illustrative only.
- **OpenIPC wfb-ng `ae2122c` internals:** defaults such as `radio_port=0`, `short_gi=0`, and base-10 `-i` parsing are **inferred from vendored `1e7f0bd`** and OpenIPC script invocation; this checkout does not vendor `ae2122c` sources.
- **8733bu** **10 MHz** transmit path (driver recipe not in [OpenIPC/firmware@c8bbce9](https://github.com/OpenIPC/firmware/tree/c8bbce9e37310ce42a6b93bdbf8662ae033520de)).
- **8812EU** narrowband firmware swap (`CONFIG_NARROWBAND_SUPPORTING`, `hal8822e_fw_10M`) for AP/STA — [rtl88x2eu README](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md) lines 113–120 — not required for monitor/injection path but **not tested** here.
- Whether **legacy 11a-only** wfb-ng (no HT-SIG) interoperates with OpenIPC defaults (stock uses **HT MCS 2**, not pure 11a).
- **USB path** vs **onboard** simultaneous operation.
- **Goggles MAC-filter / porting** work needed before wfb-ng frames reach `oipc_rx` on path B.

---

## USB receive path (context)

Path **A** uses **devourer** in userspace on an RTL8812EU USB adapter (**no kernel mac80211 module** on the goggles), then **`oipc_rx`** for decrypt/FEC and RTP to the player ([root `README.md`](../README.md) lines 16–26). Forwarder semantics match **`third_party/wfb-ng/`** (`wrxfwd_t` + wfb packet over loopback UDP). That path does **not** run Falcon’s Sparrow2 OFDM demodulator; PHY/MCS constraints in this document apply to **onboard** path **B** only. Hardware discovery: [`docs/usb-probe.md`](usb-probe.md).