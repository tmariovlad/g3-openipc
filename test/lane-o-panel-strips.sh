#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Pictures in strips on a made-up panel that reads row by row, in slowed time. Run from repo root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

build() { # OUT FLAGS...
  local out=$1
  shift
  cc -std=c11 -g -Wall -Wextra -Werror "$@" -DOIPC_VIEW_TEST -Iinclude -Itest \
    service/oipc_rtp.c service/oipc_video.c service/oipc_view.c service/video_out.c service/panel_out.c \
    service/fpvos_enlarge.c test/oipc_panel_fake.c test/oipc_slow_clock.c test/oipc_panel_strips_test.c \
    -o "$work/$out" \
    -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror -Wl,--wrap=clock_gettime -Wl,--wrap=clock_nanosleep \
    -Wl,--wrap=usleep -Wl,--wrap=pthread_cond_timedwait \
    -lpthread -ldl -lm
}

sanitize=(-fsanitize=address,undefined -fno-sanitize-recover=all)
build strips "${sanitize[@]}"
# The same, wrong about where the panel reads, by 300 rows: the test has to notice
build wrong "${sanitize[@]}" -DOIPC_BEAM_BLANK=316

export ASAN_OPTIONS=detect_leaks=0:exitcode=99 UBSAN_OPTIONS=exitcode=99 # as panel_cases.sh
export OIPC_SLOW=6
# shellcheck source=test/panel_cases.sh
. test/panel_cases.sh
cases=(
  "1600 direct lock nothing" "1600 direct free nothing" "1600 joined lock nothing" "1600 joined free nothing"
  "1600 direct lock loss" "1600 joined lock loss" "1600 direct lock late" "1600 direct lock refuse"
  "1600/2 direct lock nothing" "1600/2 joined free nothing" "1600+ direct lock nothing" "1600+ joined lock loss"
  "1280 direct lock nothing" "1280 joined lock nothing" "640 direct lock nothing" "640/3 direct lock nothing"
  "640/3 joined free nothing" "1920/2 direct lock nothing"
)
[ $# = 0 ] || cases=("$@")
OIPC_FAKE_PANEL="$work/panel-wrong" "$work/wrong" 1600 direct lock nothing >"$work/log-wrong" 2>&1 &
wrong=$!

bad=0
panel_cases "$work/strips" "$work" "${cases[@]}" || bad=1
echo "-- wrong on purpose"
if wait "$wrong"; then
  echo "a program that is wrong about where the panel reads was not noticed"
  bad=1
fi
cat "$work/log-wrong"
grep -q 'not so: fake_seen.raced_in_time <= 2u' "$work/log-wrong" || bad=1
[ "$bad" = 0 ]
echo "lane-o-panel-strips: ok"
