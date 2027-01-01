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
    "source": "onboard",
    "channel": 161,
    "width_mhz": "20",
    "antennas": "4",
    "link_id": 7669206,
    "codec": "auto",
    "panel_lock": "off",
    "strip_form": "joined",
}

ENUMS = {
    "source": ["onboard", "usb"],
    "width_mhz": ["10", "20", "40"],
    "antennas": ["4", "1"],
    "codec": ["auto", "h265", "h264"],
    "panel_lock": ["off", "on"],
    "strip_form": ["joined", "direct"],
}

MOD_ID_RE = re.compile(r"^(core\.)?[a-z][a-z0-9_]{1,31}$")
KEY_RE = re.compile(r"^[a-z][a-z0-9_]{0,31}$")
SEMVER_RANGE_RE = re.compile(r"\S")
STATE_FILE_RE = re.compile(r"^[a-z0-9_]+/[A-Za-z0-9._-]{1,63}$")
CONFIG_TEXT_RE = re.compile(r"^[^\t\r\n|\u0000]{1,60}$")
PAGE_LABEL_RE = re.compile(r"^[^\t\r\n|\u0000]{1,24}$")


def parse_c_macros(path: Path) -> dict[str, int]:
    text = path.read_text(encoding="utf-8")
    out: dict[str, int] = {}
    for name in (
        "OIPC_SETTINGS_CHANNEL_DEFAULT",
        "OIPC_SETTINGS_CHANNEL_MIN",
        "OIPC_SETTINGS_CHANNEL_MAX",
        "OIPC_SETTINGS_WIDTH_DEFAULT",
        "OIPC_SETTINGS_ANTENNAS_DEFAULT",
        "OIPC_SETTINGS_PANEL_LOCK_DEFAULT",
        "OIPC_SETTINGS_STRIPS_DIRECT_DEFAULT",
        "OIPC_SETTINGS_LINK_ID_DEFAULT",
        "OIPC_SETTINGS_LINK_ID_MAX",
    ):
        m = re.search(rf"#define\s+{name}\s+(\d+)u?", text)
        assert m, f"missing {name} in {path}"
        out[name] = int(m.group(1))
    return out


def assert_menu_schema(mod: dict) -> None:
    menu = mod.get("menu")
    assert isinstance(menu, list) and menu, "mod.json missing menu"
    bins = set(mod.get("build", {}).get("bins", {}))
    for entry in menu:
        assert isinstance(entry, dict)
        assert isinstance(entry.get("label"), str) and entry["label"]
        run_bin = entry.get("run")
        assert isinstance(run_bin, str) and KEY_RE.fullmatch(run_bin)
        assert run_bin in bins, f"menu run {run_bin!r} missing from build.bins"
        kind = entry.get("kind")
        if kind is not None:
            assert kind in ("app", "toggle", "action", "hidden")
        if kind == "toggle":
            state = entry.get("state")
            assert isinstance(state, str) and STATE_FILE_RE.fullmatch(state), "toggle needs state path"
        args = entry.get("args", [])
        assert isinstance(args, list)
        for arg in args:
            assert isinstance(arg, str) and re.fullmatch(r"^[A-Za-z0-9._,:=/+-]{1,64}$", arg)
        page = entry.get("page_label")
        if page is not None:
            assert PAGE_LABEL_RE.fullmatch(page)


def assert_config_schema(cfg: dict) -> None:
    for key, field in cfg.items():
        assert KEY_RE.fullmatch(key), f"config key {key!r} invalid"
        assert isinstance(field, dict)
        ftype = field.get("type")
        assert ftype in ("bool", "string", "enum", "int")
        label = field.get("label")
        assert isinstance(label, str) and CONFIG_TEXT_RE.fullmatch(label)
        assert "default" in field
        if ftype == "enum":
            options = field.get("options")
            assert isinstance(options, list) and 2 <= len(options) <= 16
            for opt in options:
                assert CONFIG_TEXT_RE.fullmatch(opt)
            assert str(field["default"]) in options
        if ftype == "int":
            assert isinstance(field["default"], int)
            vmin = field.get("min", 0)
            vmax = field.get("max", 100)
            assert vmin < vmax
            assert vmin <= field["default"] <= vmax


def assert_requires_schema(mod: dict) -> None:
    requires = mod.get("requires")
    if requires is None:
        return
    assert isinstance(requires, dict)
    for mod_id, semver_range in requires.items():
        assert MOD_ID_RE.fullmatch(mod_id), f"requires key {mod_id!r} invalid"
        assert isinstance(semver_range, str) and SEMVER_RANGE_RE.search(semver_range)


def main() -> int:
    signal.alarm(180)
    macros = parse_c_macros(HDR)
    mod = json.loads(MOD.read_text(encoding="utf-8"))
    assert mod.get("schema") == 3
    assert isinstance(mod.get("sdk"), str) and SEMVER_RANGE_RE.search(mod["sdk"])
    assert isinstance(mod.get("platforms"), dict) and mod["platforms"]
    cfg = mod.get("config")
    assert isinstance(cfg, dict), "mod.json missing config"

    for key, default in C_DEFAULTS.items():
        assert key in cfg, f"mod.json config missing {key}"
        assert cfg[key]["default"] == default, f"{key} default mismatch"

    ch = cfg["channel"]
    assert ch["type"] == "int"
    assert ch["min"] == macros["OIPC_SETTINGS_CHANNEL_MIN"]
    assert ch["max"] == macros["OIPC_SETTINGS_CHANNEL_MAX"]
    assert ch["default"] == macros["OIPC_SETTINGS_CHANNEL_DEFAULT"]

    # oipc_onboard refuses channels below 94 (test/oipc_onboard_cli_test.py), so the menu has to say so.
    assert re.search(r"onboard radio needs channel 94 or higher", ch.get("help", ""), re.I)

    wid = cfg["width_mhz"]
    assert wid["default"] == str(macros["OIPC_SETTINGS_WIDTH_DEFAULT"])
    # The air unit's own width has to match, and stock OpenIPC sends 20 MHz: the menu has to say what the default is for.
    assert re.search(r"onboard radio.*10 or 20", wid.get("help", ""), re.I)
    assert re.search(r"OpenIPC starts on 20", wid.get("help", ""))

    ant = cfg["antennas"]
    assert ant["default"] == str(macros["OIPC_SETTINGS_ANTENNAS_DEFAULT"]) and ant["live"] is True
    # It changes nothing at 10 MHz or with the adapter.
    assert re.search(r"onboard radio at 20 MHz", ant.get("help", ""))

    for key, macro in (("panel_lock", "OIPC_SETTINGS_PANEL_LOCK_DEFAULT"), ("strip_form", "OIPC_SETTINGS_STRIPS_DIRECT_DEFAULT")):
        field = cfg[key]
        assert field["options"].index(field["default"]) == macros[macro] and field["live"] is True
        # Both change what the display does, and no goggles have seen either.
        assert re.search(r"experimental", field.get("help", ""), re.I)

    lid = cfg["link_id"]
    assert lid["min"] == 0
    assert lid["max"] == macros["OIPC_SETTINGS_LINK_ID_MAX"]
    assert lid["default"] == macros["OIPC_SETTINGS_LINK_ID_DEFAULT"]

    for key, options in ENUMS.items():
        assert cfg[key]["options"] == options, f"{key} options mismatch"

    assert_config_schema(cfg)
    assert_requires_schema(mod)
    assert_menu_schema(mod)

    # the session looks for the key as gs.key in the mod's data directory; without this slot nobody could upload one
    session = (ROOT / "service" / "oipc_session.c").read_text(encoding="utf-8")
    key_name = re.search(r'#define\s+OIPC_SESSION_KEY_NAME\s+"([^"]+)"', session).group(1)
    slot = mod["data"]["key"]
    assert slot["file"] == key_name
    assert isinstance(slot["label"], str) and isinstance(slot["accept"], str)
    assert 0 < slot["max_kb"] <= 1

    entry = mod["menu"][0]
    assert entry.get("run") == "oipc_session"
    assert entry.get("kind") == "toggle"
    assert "toggle" in entry.get("args", [])
    assert entry.get("state") == "openipc/session.state"

    # The session says in the toggle's own file why there is no picture; only these blocks show it.
    home = mod["home"]
    assert "openipc/" + home["status"] == entry["state"]
    assert home["glyph"] in ("signal", "router", "wifi", "cast", "display", "picture", "person", "devices", "fault", "settings")
    assert 0 < len(home["idle"]) <= 48 and 0 < len(home["hint"]) <= 64
    assert mod["page"] == {"status": True}
    # The state text points to this log; without the block it can be read from a PC only.
    log_name = re.search(r'#define\s+OIPC_SESSION_LOG_NAME\s+"([^"]+)"', session).group(1)
    assert [x["file"] for x in home["logs"]] == [log_name]

    bins = mod["build"]["bins"]["oipc_session"]["src"]
    assert "service/oipc_settings.c" in bins

    # what the user reads before starting it: not proven on goggles, and what each source needs
    assert re.search(r"never run on goggles", entry.get("subtitle", ""), re.I)
    help_src = cfg["source"].get("help", "")
    # With ANALOG chosen that mod holds the radio and the receiver refuses to start.
    for text in (help_src, mod["description"]):
        assert re.search(r"analog fpv mod.*installed.*O4 entry.*not ANALOG", text, re.I | re.S)
        assert not re.search(r"installed and on", text)
    assert "analog" in mod["requires"]
    assert re.search(r"usb.*unavailable", help_src, re.I), "oipc_usb is not in build.bins"

    print("oipc_mod_manifest_test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())