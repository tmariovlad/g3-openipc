#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Pictures in strips on a made-up panel that reads row by row, in virtual time. Run from repo root.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
# shellcheck source=test/panel_cases.sh
. test/panel_cases.sh

panel_build "$work/strips" test/oipc_panel_strips_test.c
cases=(
  "1600 direct lock nothing" "1600 direct free nothing" "1600 joined lock nothing" "1600 joined free nothing"
  "1600 direct lock loss" "1600 joined lock loss" "1600 direct lock late" "1600 direct lock refuse"
  "1600 direct lock busy" "1600 joined lock busy"
  "1600/2 direct lock nothing" "1600/2 joined free nothing" "1600+ direct lock nothing" "1600+ joined lock loss"
  "1280 direct lock nothing" "1280 joined lock nothing" "640 direct lock nothing" "640/3 direct lock nothing"
  "640/3 joined free nothing" "1920/2 direct lock nothing"
)
[ $# = 0 ] || cases=("$@")
panel_cases "$work/strips" "$work" "${cases[@]}"

# The same, wrong about where the panel reads, by 300 rows: the test has to notice
panel_build "$work/wrong" -DOIPC_BEAM_BLANK=316 test/oipc_panel_strips_test.c
echo "== wrong on purpose"
if OIPC_FAKE_PANEL="$work/panel-wrong" "$work/wrong" 1600 direct lock nothing >"$work/wrong.log" 2>&1; then
  echo "a program that is wrong about where the panel reads was not noticed"
  exit 1
fi
cat "$work/wrong.log"
grep -q 'not so: busy || fake_seen.raced == 0u' "$work/wrong.log"
echo "lane-o-panel-strips: ok"
