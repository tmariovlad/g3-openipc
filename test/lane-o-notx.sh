#!/usr/bin/env bash
# Nothing the mod builds, and nothing in fw/, can transmit; and the check finds what it is there for.
# SPDX-License-Identifier: AGPL-3.0-or-later
# Run from repo root:
#   bash test/lane-o-notx.sh
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

python3 test/oipc_notx_test.py

fresh() {
  rm -rf "$work/t"
  mkdir -p "$work/t/fw"
  cp -r mod.json service include third_party "$work/t/"
  if [ -d fw ]; then cp -r fw "$work/t/"; fi
}

# $1: what is planted, $2: what the check has to say about it
finds() {
  if python3 test/oipc_notx_test.py "$work/t" >"$work/log" 2>&1; then
    echo "the transmit check does not see: $1" >&2
    exit 1
  fi
  if ! grep -qF -- "$2" "$work/log"; then
    echo "the transmit check fails for another reason: $1" >&2
    cat "$work/log" >&2
    exit 1
  fi
}

fresh; echo 'void f(void) { *(volatile unsigned *)0x52087064u = 1u; }' >"$work/t/fw/a.c"
finds "a register of the transmit front end in a file nobody builds" "fw/a.c:1: 0x52087064u"

fresh; echo '#define LANE 1208325632' >"$work/t/fw/a.h"
finds "a transmit DAC as a decimal number" "fw/a.h:1: 1208325632: transmit DACs"

fresh; echo '#define AMPLIFIERS 0x5200C814UL' >"$work/t/fw/a.h"
finds "the amplifier switches" "amplifier switches"

fresh; mkdir -p "$work/t/fw/deep/er"; echo 'int txdfe_submit(void);' >"$work/t/fw/deep/er/a.h"
finds "a name in a subdirectory of fw/" "fw/deep/er/a.h:1: txdfe"

fresh; mkdir -p "$work/t/other/inc"
echo '#include "b.h"' >"$work/t/other/a.c"; printf '\n\nvoid tx_stage(void);\n' >"$work/t/other/inc/b.h"
python3 - "$work/t/mod.json" <<'PY'
import json, sys
mod = json.load(open(sys.argv[1]))
mod["build"].setdefault("images", {})["x.bin"] = {"src": "other/a.c", "ld": "x.ld", "max": 1, "include": ["other/inc"]}
json.dump(mod, open(sys.argv[1], "w"))
PY
finds "a header of an image outside fw/" "other/inc/b.h:3: tx_stage"

fresh; echo '#include "not_there.h"' >"$work/t/fw/a.c"
finds "an include it cannot follow" "cannot follow #include not_there.h"

fresh; printf '/* no txdfe\n here: 0x52087000 */\n// tx_cal\nint a;\n' >"$work/t/fw/a.c"
python3 test/oipc_notx_test.py "$work/t" >/dev/null || { echo "the transmit check reads comments" >&2; exit 1; }

echo "lane-o-notx: ok"
