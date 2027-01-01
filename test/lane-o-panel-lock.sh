#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# The panel locked to the camera, against a made-up panel, in slowed time. Run from repo root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cc -std=c11 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -DOIPC_VIEW_TEST -Iinclude -Itest \
  service/oipc_rtp.c service/oipc_video.c service/oipc_view.c service/video_out.c service/panel_out.c \
  service/fpvos_enlarge.c test/oipc_panel_fake.c test/oipc_slow_clock.c test/oipc_panel_lock_test.c \
  -o "$work/test" \
  -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror -Wl,--wrap=clock_gettime -Wl,--wrap=clock_nanosleep \
  -Wl,--wrap=usleep -Wl,--wrap=pthread_cond_timedwait \
  -lpthread -ldl -lm

# They mostly wait, so all at once. The display's memory is never freed on purpose: leaks are not looked for
export ASAN_OPTIONS=detect_leaks=0
pids=()
cases=(90.42 60.0 98.9 too_fast switched_off stops changes late mends refused)
[ $# = 0 ] || cases=("$@")
for c in "${cases[@]}"; do
  OIPC_FAKE_PANEL="$work/panel-$c" "$work/test" "$c" >"$work/log-$c" 2>&1 &
  pids+=($!)
done
bad=0
for i in "${!cases[@]}"; do
  wait "${pids[$i]}" || bad=1
  echo "-- ${cases[$i]}"
  cat "$work/log-${cases[$i]}"
done
[ "$bad" = 0 ]
echo "lane-o-panel-lock: ok"
