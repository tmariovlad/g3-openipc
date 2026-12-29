#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""mod.json config must match service/oipc_settings.c defaults and bounds."""
from __future__ import annotations

import json
import re
import signal
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MOD = ROOT / "mod.json"
HDR = ROOT / "include" / "oipc_settings.h"

C_DEFAULTS = {
    "source": "usb",
    "channel": 36,
    "width_mhz": "20",
    "link_id": 0,
    "codec": "h265",
}

ENUMS = {
    "source": ["usb", "onboard"],
    "width_mhz": ["10", "20", "40"],
    "codec": ["h265", "h264"],
}


def parse_c_macros(path: Path) -> dict[str, int]:
    text = path.read_text(encoding="utf-8")
    out: dict[str, int] = {}
    for name in (
        "OIPC_SETTINGS_CHANNEL_DEFAULT",
        "OIPC_SETTINGS_CHANNEL_MIN",
        "OIPC_SETTINGS_CHANNEL_MAX",
        "OIPC_SETTINGS_LINK_ID_DEFAULT",
        "OIPC_SETTINGS_LINK_ID_MAX",
    ):
        m = re.search(rf"#define\s+{name}\s+(\d+)u?", text)
        assert m, f"missing {name} in {path}"
        out[name] = int(m.group(1))
    return out


def main() -> int:
    signal.alarm(180)
    macros = parse_c_macros(HDR)
    mod = json.loads(MOD.read_text(encoding="utf-8"))
    cfg = mod.get("config")
    assert isinstance(cfg, dict), "mod.json missing config"

    for key, default in C_DEFAULTS.items():
        assert key in cfg, f"mod.json config missing {key}"
        field = cfg[key]
        if isinstance(default, str):
            assert field["default"] == default, f"{key} default mismatch"
        else:
            assert field["default"] == default, f"{key} default mismatch"

    ch = cfg["channel"]
    assert ch["min"] == macros["OIPC_SETTINGS_CHANNEL_MIN"]
    assert ch["max"] == macros["OIPC_SETTINGS_CHANNEL_MAX"]
    assert ch["default"] == macros["OIPC_SETTINGS_CHANNEL_DEFAULT"]

    lid = cfg["link_id"]
    assert lid["min"] == 0
    assert lid["max"] == macros["OIPC_SETTINGS_LINK_ID_MAX"]
    assert lid["default"] == macros["OIPC_SETTINGS_LINK_ID_DEFAULT"]

    for key, options in ENUMS.items():
        assert cfg[key]["options"] == options, f"{key} options mismatch"

    menu = mod.get("menu")
    assert isinstance(menu, list) and menu, "mod.json missing menu"
    entry = menu[0]
    assert entry.get("run") == "oipc_session"
    assert entry.get("kind") == "toggle"
    assert "toggle" in entry.get("args", [])

    bins = mod["build"]["bins"]["oipc_session"]["src"]
    assert "service/oipc_settings.c" in bins

    print("oipc_mod_manifest_test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())