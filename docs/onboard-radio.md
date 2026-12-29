# Onboard radio (Sparrow2) vs OpenIPC air unit PHY

This note ties **OpenIPC wifibroadcast-ng** transmit defaults on the air unit to the
**Falcon 10 MHz OFDM decoder** reused in `service/onboard/` for DJI Goggles 3 onboard
receive. Every factual claim below names a public repository, commit, file, and line
range.

## Short answers

| Question | Answer |
|----------|--------|
| Does **stock** OpenIPC firmware transmit **10 MHz** channels? | **No.** Defaults and startup script configure **20 MHz or 40 MHz** HT only. |
| Can a **configured** OpenIPC air unit transmit **10 MHz**? | **Driver-dependent.** Realtek-based USB modules used by OpenIPC expose **10 MHz** via `cfg80211` / `iw` in forked drivers; stock `wifibroadcast` never sets it. End-to-end wfb-ng at 10 MHz on each adapter family is **not verified** in this lane. |
| What must match the goggles onboard decoder? | **10 MHz** half-band PHY, **HT mixed (HT-MF)** with **MCS 1–4** *or* legacy **802.11a** at **QPSK R=3/4**, **BCC**, **no STBC**, **long guard interval**, **LDPC off**. |

---

## Stock OpenIPC: not 10 MHz

The shipped `wfb.yaml` fixes **20 MHz** channel width and broadcast indices:

- `wireless.width: 20` — [OpenIPC/firmware@c8bbce9e37310ce42a6b93bdbf8662ae033520de](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) lines 1–4 (`width: 20`).
- Default **MCS 2**, **STBC 0**, **LDPC 0** — same file lines 6–12 (`mcs_index: 2`, `stbc: 0`, `ldpc: 0`).

The `wifibroadcast` init script maps `width` only to **`HT20`** or **`HT40+`** for `iw`, never to a 10 MHz width:

- [OpenIPC/firmware@c8bbce9…](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 95–99 (`load_interface`: `[ "$width" = "40" ] && wfb_width=HT40+ || wfb_width=HT20` then `iw … set channel`).

Video uses **`wfb_tx`** with **`-B "$width"`** (20 or 40 from config), plus **`-S "$stbc"`** and **`-L "$ldpc"`**:

- Same file lines 112–115 (`start_broadcast`: `wfb_tx … -M "$mcs_index" -B "$width" … -S "$stbc" -L "$ldpc"`).

So a **stock** air unit transmits **20 MHz (or 40 MHz if configured)**, not 10 MHz.

---

## Wi‑Fi modules, drivers, and 10 MHz capability

OpenIPC’s `wifibroadcast` script selects a driver from USB IDs, loads the module, then brings up monitor mode (lines 26–67, 95–104 in `wifibroadcast` at commit above).

| USB IDs (script) | `modprobe` module | OpenIPC firmware package / upstream | 10 MHz in driver sources (evidence) |
|----------------|-------------------|-------------------------------------|-------------------------------------|
| `0bda:8812`, `0bda:881a`, `0b05:17d2`, `2357:0101`, `2604:0012` | `88XXau` | **rtl8812au-openipc** → [OpenIPC/realtek-wlan](https://github.com/OpenIPC/realtek-wlan) branch **`rtl8812au_fpv`** at [ee92cdfa8c9e19321157df53471f891d69ba29a9](https://github.com/OpenIPC/realtek-wlan/commit/ee92cdfa8c9e19321157df53471f891d69ba29a9) ([OpenIPC/firmware@c8bbce9…](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl8812au-openipc/rtl8812au-openipc.mk) lines 7–8) | `NL80211_CHAN_WIDTH_10` → `CHANNEL_WIDTH_10` in cfg80211 ([realtek-wlan@ee92cdf…](https://github.com/OpenIPC/realtek-wlan/blob/ee92cdfa8c9e19321157df53471f891d69ba29a9/os_dep/linux/ioctl_cfg80211.c) lines 6888–6890). Monitor RX radiotap marks **HALF** (10 MHz) when operating BW is 10 ([realtek-wlan@ee92cdf…](https://github.com/OpenIPC/realtek-wlan/blob/ee92cdfa8c9e19321157df53471f891d69ba29a9/core/monitor/rtw_radiotap.c) lines 272–274). |
| `0bda:a81a` | `8812eu` | **rtl88x2eu-openipc** → [libc0607/rtl88x2eu-20230815](https://github.com/libc0607/rtl88x2eu-20230815) at [12977e4013ecafbae993b3b08d46bff87d6d7c67](https://github.com/libc0607/rtl88x2eu-20230815/commit/12977e4013ecafbae993b3b08d46bff87d6d7c67) ([OpenIPC/firmware@c8bbce9…](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/rtl88x2eu-openipc/rtl88x2eu-openipc.mk) lines 7–8) | Same cfg80211 10 MHz width mapping ([rtl88x2eu@12977e4…](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/os_dep/linux/ioctl_cfg80211.c) lines 6888–6890). Documented **monitor injection** workflow: `iw … 10MHz` on air and ground, radiotap **`-B 20`**, optional `monitor_chan_override` ([rtl88x2eu@12977e4…](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md) lines 89–92, 1609–1612 in `os_dep/linux/rtw_proc.c`). |
| `0bda:f72b`, `0bda:b733` | `8733bu` | Referenced only in `wifibroadcast` ([OpenIPC/firmware@c8bbce9…](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 39–42, 168–173); **no** `8733bu` Buildroot recipe in that firmware commit | **Unverified** here for 10 MHz TX; script sets **STBC/LDPC off** on first `video_settings` (lines 172–173). |

Related reference (not always the binary OpenIPC ships for `88XXau`): [svpcom/rtl8812au](https://github.com/svpcom/rtl8812au) at [3577999972f350a2213e7509ae1f371b99fc96ab](https://github.com/svpcom/rtl8812au/commit/3577999972f350a2213e7509ae1f371b99fc96ab) also maps **10 MHz** in cfg80211 (`os_dep/linux/ioctl_cfg80211.c` lines 4958–4961) and advertises **BW_CAP_10M** in efuse tables (`core/efuse/rtw_efuse.c` lines 2972–2977).

**8733bu** narrowband behaviour is **not** traced in the OpenIPC firmware tree at `c8bbce9`; treat 10 MHz on that module as **unverified**.

---

## Default MCS, STBC, LDPC, and guard interval (air unit)

### Configuration files and startup

| Parameter | Stock default | Source |
|-----------|---------------|--------|
| MCS index | **2** | [wfb.yaml](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) line 7 |
| Channel width | **20 MHz** (→ HT20 via `iw`) | `wfb.yaml` line 4; `wifibroadcast` lines 98–99 |
| STBC | **0** in `wfb.yaml` | `wfb.yaml` line 11 |
| LDPC | **0** in `wfb.yaml` | `wfb.yaml` line 12 |
| Guard interval | **Long** (wfb-ng default **short_gi = 0**) | [svpcom/wfb-ng@ae2122c1fb70cd215bbc2e1b517b7b91f9401220](https://github.com/svpcom/wfb-ng/blob/ae2122c1fb70cd215bbc2e1b517b7b91f9401220/src/tx.cpp) lines 1604–1606 (`bandwidth = 20`, `short_gi = 0`); OpenIPC does not pass `-G` on the `wfb_tx` command line (`wifibroadcast` lines 114–115) |

OpenIPC ships **wfb-ng** at [ae2122c1fb70cd215bbc2e1b517b7b91f9401220](https://github.com/svpcom/wfb-ng/commit/ae2122c1fb70cd215bbc2e1b517b7b91f9401220) ([OpenIPC/firmware@c8bbce9…](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/wifibroadcast-ng.mk) line 7). This mod vendors the same project at [1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3](https://github.com/svpcom/wfb-ng/commit/1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3) (`third_party/wfb-ng/`).

### First-boot `video_settings` overrides (STBC/LDPC)

On first start when `/etc/system.ok` is absent, `video_settings` may **raise STBC and LDPC to 1** for **88XXau** and **8812eu** adapters:

- [OpenIPC/firmware@c8bbce9…](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 152–165 (`wifibroadcast cli -s .broadcast.stbc 1` and `.broadcast.ldpc 1`).

**8733bu** keeps **stbc 0 / ldpc 0** (lines 172–173). Those CLI values feed the same `wfb_tx -S/-L` paths as `wfb.yaml` once merged by `load_config` (lines 20–23, 106–115).

### wfb-ng radiotap behaviour (what `-S`, `-L`, `-G`, `-B` mean)

- **STBC / LDPC / short GI** set HT radiotap MCS flags ([wfb-ng@1e7f0bd…](https://github.com/svpcom/wfb-ng/blob/1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3/src/wifibroadcast.cpp) lines 215–240: SGI bit; STBC field; `IEEE80211_RADIOTAP_MCS_FEC_LDPC`).
- **`-B 10` and `-B 20`** both use the **HT 20 MHz MCS bandwidth flag** in radiotap ([wfb-ng@1e7f0bd…](https://github.com/svpcom/wfb-ng/blob/1e7f0bdf080d3fb26e2eff0261bbbfaba90e5ac3/src/wifibroadcast.cpp) lines 201–206). Actual RF bandwidth still depends on the **`iw` channel width** on the adapter (documented explicitly for rtl88x2eu: [README.md](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md) lines 91–93).

---

## Falcon onboard decoder contract (g3-openipc `service/onboard/`)

The onboard demodulator is **[Tinkerglass-Mod-Falcon](https://github.com/djedenn/Tinkerglass-Mod-Falcon) @ [6511e516c225375950d3e0d9d5ceb6f2df4fd497](https://github.com/djedenn/Tinkerglass-Mod-Falcon/commit/6511e516c225375950d3e0d9d5ceb6f2df4fd497)** copied into this mod (`service/onboard/README.md` lines 3–5). Behaviour below is from the in-tree sources (equivalent to that Falcon commit).

### Supported PHY modes and MCS

Public API documents **half-clocked 10 MHz HT-MF MCS 1–4** and **legacy 10 MHz 802.11a QPSK 3/4**:

- `service/onboard/ofdm_types.h` lines 6–10 (mode list); line 53 (`0x0A` legacy rate nibble).

Decode path **accepts HT only for MCS 1…4**; other HT MCS values fail after HT-SIG:

- `service/onboard/ofdm_fft_eq.c` lines 1427–1431 (`ht_mcs < 1u || ht_mcs > 4u` → fail).

**HT mixed (HT-MF)** detection uses **L-SIG**, then **HT-SIG** (Q-BPSK on HT-SIG1 vs legacy BPSK):

- `service/onboard/ofdm_fft_eq.c` lines 1407–1437 (`Detect HT-MF 10 MHz vs Legacy`; `check_and_decode_htsig` at lines 506–577).

Legacy **11a** path uses **52 OFDM data tones / deint 96 / n_cbps 96** and a fixed **n_dbps = 72** (QPSK 3/4), not HT:

- `service/onboard/ofdm_fft_eq.c` lines 1412–1415, 1504–1505 (`n_dbps` … `72u` when not HT).

### FEC: BCC only (no LDPC decoder)

Payload decoding is **convolutional BCC** via **`ofdm_viterbi_decode_r12` / `r34`**:

- `service/onboard/ofdm_viterbi.c` lines 2–3 (Stage D: BCC Viterbi).
- `service/onboard/ofdm_fft_eq.c` lines 1189–1199 (rates per MCS).

There is **no** STBC combining and **no** LDPC decoding in `service/onboard/` (search hits are unrelated “guard” CPU load limits, not 802.11 STBC).

### Guard interval

The receiver hard-codes **10 MHz timing** (resample to 10 MS/s, fixed symbol length). It does **not** read HT short-GI flags from air frames. wfb-ng defaults and OpenIPC invocations use **long GI** (`short_gi = 0`, no `-G short`), which matches this fixed-timing decoder **assuming** the over-the-air waveform uses long GI at 10 MHz.

### Mapping: air unit defaults vs onboard support

| Air setting (stock / typical) | Falcon onboard |
|------------------------------|----------------|
| **20 MHz** HT20 (`width: 20`) | **Unsupported** (decoder targets **10 MHz** only: `ofdm_types.h` lines 6–10; `OFDM_SAMPLE_RATE_10M` line 27). |
| **MCS 2** (default) | **Supported** (within MCS 1–4). |
| **MCS 0, 5–7, VHT** | **Unsupported** (HT MCS gate above; no VHT path in `ofdm_fft_eq.c`). |
| **STBC 0** (`wfb.yaml`) | **Required** (no STBC receiver). |
| **STBC 1** (after `video_settings` on 88XXau / 8812eu) | **Unsupported** — turn off before relying on onboard decode. |
| **LDPC 0** | **Required**. |
| **LDPC 1** (`video_settings` on 88XXau / 8812eu) | **Unsupported**. |
| **Long GI** (wfb-ng default) | **Compatible** with fixed 10 MHz demod timing. |
| **Short GI** (`wfb_tx -G short`) | **Unsupported / untested** (decoder does not implement SGI). |

---

## What to change on the air unit (for onboard goggles receive)

These follow from the sources above; none were exercised on hardware in this lane.

1. **Use a driver that exposes 10 MHz** (`iw dev wlan0 set channel <ch> 10MHz` or equivalent per driver docs — [realtek-wlan@ee92cdf…](https://github.com/OpenIPC/realtek-wlan/blob/ee92cdfa8c9e19321157df53471f891d69ba29a9/os_dep/linux/ioctl_cfg80211.c) lines 6888–6890; [rtl88x2eu README](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md) lines 89–92). Stock `load_interface` **must be extended or overridden** — it never sets 10 MHz ([OpenIPC/firmware `wifibroadcast`](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 98–99).

2. **Align wfb-ng with 10 MHz practice** on rtl88x2eu-class hardware: keep **`-B 20`** (or try **`-B 10`**) while **`iw` is on 10 MHz** ([rtl88x2eu `rtw_proc.c`](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/os_dep/linux/rtw_proc.c) lines 1609–1612). For **8812EU** monitor centre frequency, **`monitor_chan_override`** may be required (same file, lines 1604–1612). **Unverified** on every OpenIPC board + module combination.

3. **Set `broadcast.mcs_index` to 1, 2, 3, or 4** (default **2** is fine — [wfb.yaml](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wfb.yaml) line 7; Falcon gate [ofdm_fft_eq.c](service/onboard/ofdm_fft_eq.c) lines 1427–1431).

4. **Force `broadcast.stbc 0` and `broadcast.ldpc 0`** even if `video_settings` previously set them to **1** on 88XXau / 8812eu ([wifibroadcast](https://github.com/OpenIPC/firmware/blob/c8bbce9e37310ce42a6b93bdbf8662ae033520de/wifibroadcast-ng/files/wifibroadcast) lines 156–165). Falcon has **no** STBC/LDPC decode ([ofdm_viterbi.c](service/onboard/ofdm_viterbi.c) lines 2–3).

5. **Do not enable short GI** in `wfb_tx` (leave default long GI — [wfb-ng tx.cpp](https://github.com/svpcom/wfb-ng/blob/ae2122c1fb70cd215bbc2e1b517b7b91f9401220/src/tx.cpp) lines 1604–1606).

6. **Match frequency** to the goggles Sparrow2 band plan (out of scope for OpenIPC tree; onboard capture uses 10 MHz `bw_code` in FIQ metadata — `service/onboard/fiq1.h` line 40: `bw_code` **4 = 10 MHz**).

---

## Unverified / out of scope

- **Over-the-air confirmation** that each OpenIPC-supported USB module produces a **10 MHz HT-MF** waveform decodable by Falcon when only software sources above are followed.
- **8733bu** **10 MHz** transmit path (driver recipe not in [OpenIPC/firmware@c8bbce9](https://github.com/OpenIPC/firmware/tree/c8bbce9e37310ce42a6b93bdbf8662ae033520de)).
- **8812EU** narrowband firmware swap (`CONFIG_NARROWBAND_SUPPORTING`, `hal8822e_fw_10M`) for AP/STA — [rtl88x2eu README](https://github.com/libc0607/rtl88x2eu-20230815/blob/12977e4013ecafbae993b3b08d46bff87d6d7c67/README.md) lines 113–120 — not required for monitor/injection path but **not tested** here.
- Whether **legacy 11a-only** wfb-ng (no HT-SIG) interoperates with OpenIPC defaults (stock uses **HT MCS 2**, not pure 11a).
- **USB path** (`usb/oipc_usb` + devourer) vs **onboard** simultaneous operation — only PHY compatibility is covered here.

---

## USB receive path (context)

The mod’s **USB** radio path uses the same **wfb-ng** forwarder semantics (`third_party/wfb-ng/`) on a host with an RTL8812EU adapter; PHY requirements for **onboard** Falcon decode are the same **10 MHz / MCS / STBC / LDPC / GI** constraints, but USB RX uses the **Linux mac80211 + wfb_rx** stack instead of Sparrow2 IQ. See `docs/usb-probe.md` for hardware discovery only.