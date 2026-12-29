#!/usr/bin/env python3
"""Verify onboard-radio.md blocking reviewer claims against in-repo sources."""
from __future__ import annotations

import pathlib
import re
import signal
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
DOC = ROOT / "docs/onboard-radio.md"
HPP = ROOT / "third_party/wfb-ng/src/wifibroadcast.hpp"
OFDM_RX = ROOT / "service/onboard/ofdm_rx.c"


def on_alarm(_signum, _frame) -> None:
    raise TimeoutError("onb_docs_review.py timed out")


def main() -> int:
    signal.signal(signal.SIGALRM, on_alarm)
    signal.alarm(120)

    doc = DOC.read_text(encoding="utf-8")
    if len(doc.strip()) < 500:
        print("onboard-radio.md: too short", file=sys.stderr)
        return 1

    if re.search(r"/home/|/Users/|~/|/dev/g3/", doc):
        print("onboard-radio.md: local path leakage", file=sys.stderr)
        return 1

    bad_fc = re.search(r"FC1 protected bit", doc, re.I)
    if bad_fc:
        print("doc still says FC1 protected bit (use More Fragments 0x04)", file=sys.stderr)
        return 1
    if "More Fragments" not in doc or "0x04" not in doc:
        print("doc missing More Fragments / 0x04 wording", file=sys.stderr)
        return 1

    rx_src = OFDM_RX.read_text(encoding="utf-8")
    if "psdu[1] & 0x04" not in rx_src:
        print("ofdm_rx.c FC check changed; update doc/tests", file=sys.stderr)
        return 1

    hpp = HPP.read_text(encoding="utf-8")
    wifi_m = re.search(r"#define\s+WIFI_MTU\s+(\d+)", hpp)
    if not wifi_m:
        print("WIFI_MTU not found in wifibroadcast.hpp", file=sys.stderr)
        return 1
    wifi_mtu = int(wifi_m.group(1))

    ieee_len = len(re.findall(r"0x[0-9a-fA-F]{2}", re.search(
        r"ieee80211_header\[\].*?=\s*\{([^}]+)\}", hpp, re.S
    ).group(1)))
    wblock = 1 + 8
    wpacket = 1 + 2
    tag = 16  # crypto_aead_chacha20poly1305_ABYTES
    max_payload = wifi_mtu - ieee_len - wblock - tag - wpacket

    if "MAX_PAYLOAD_SIZE" not in doc:
        print("doc must name MAX_PAYLOAD_SIZE for UDP ingest", file=sys.stderr)
        return 1
    if re.search(r"UDP video datagrams.*up to `WIFI_MTU`", doc):
        print("doc still claims UDP ingest limit is WIFI_MTU", file=sys.stderr)
        return 1
    if str(max_payload) not in doc and "truncat" not in doc.lower():
        print("doc should mention wfb_tx truncation / MAX_PAYLOAD_SIZE limit", file=sys.stderr)
        return 1
    if "56" not in doc or "FCS" not in doc:
        print("doc missing PSDU vs UDP overhead (~56 bytes + FCS)", file=sys.stderr)
        return 1

    if "-i 4604236" not in doc or "decimal" not in doc.lower():
        print("doc missing decimal link_id 4604236 guidance", file=sys.stderr)
        return 1
    if "`radio_port` = `2`" not in doc and "radio_port` = 2" not in doc:
        print("doc missing radio_port 2", file=sys.stderr)
        return 1
    if "`-p 2`" not in doc:
        print("doc missing wfb_tx -p 2 on air unit", file=sys.stderr)
        return 1
    if "OFDM_MAX_PSDU_BYTES" not in doc or "2048" not in doc:
        print("doc missing 2048-byte PSDU hard limit", file=sys.stderr)
        return 1

    air_overhead = ieee_len + wblock + tag + wpacket + 4
    if air_overhead != 56:
        print(f"expected 56-byte air overhead, computed {air_overhead}", file=sys.stderr)
        return 1

    print("onb_docs_review: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())