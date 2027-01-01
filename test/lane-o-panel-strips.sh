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
  "1600 direct free blind" "1600 direct free blinded" "1600 joined free blind"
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

# In real time, as virtual time puts the threads in order: does one of the viewer's threads use what another one writes? Only what the
# viewer does itself counts, the made-up panel is not so careful. What is too late on a busy computer does not matter here.
cc -std=c11 -g -Wall -Wextra -Werror -fsanitize=thread -DOIPC_VIEW_TEST -Iinclude -Itest \
  service/oipc_{rtp,join,video,view}.c service/{video_out,panel_out,fpvos_enlarge}.c test/oipc_panel_fake.c test/oipc_panel_strips_test.c \
  -o "$work/threads" -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror -lpthread -ldl -lm
echo "== threads"
start=(env) # some kernels put programs where the sanitizer cannot be, unless they are told not to choose
if setarch -R true 2>/dev/null; then start=(setarch -R); fi
if "${start[@]}" "$work/threads" >/dev/null 2>&1 || [ $? = 2 ]; then # without arguments it ends with 2
  OIPC_FAKE_PANEL="$work/panel-threads" TSAN_OPTIONS="exitcode=0 history_size=7" "${start[@]}" "$work/threads" 1280 joined lock nothing \
    >"$work/threads.log" 2>&1 || true
  python3 -B test/tsan_ours.py "$work/threads.log"
else
  echo "SKIPPED: the thread sanitizer does not run on this kernel"
fi
echo "lane-o-panel-strips: ok"
