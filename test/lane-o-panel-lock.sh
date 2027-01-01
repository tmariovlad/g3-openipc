#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# The panel locked to the camera, against a made-up panel, in virtual time. Run from repo root.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
# shellcheck source=test/panel_cases.sh
. test/panel_cases.sh

panel_build "$work/lock" test/oipc_panel_lock_test.c
cases=(90.42 60.0 98.9 too_fast switched_off stops changes late mends refused left_switched_off not_ours)
[ $# = 0 ] || cases=("$@")
panel_cases "$work/lock" "$work" "${cases[@]}"
echo "lane-o-panel-lock: ok"
