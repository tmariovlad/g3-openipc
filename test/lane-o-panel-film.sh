#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# A film of pictures in strips from oipc_play's packets through oipc_view to a made-up panel, in slowed time. Run from repo root.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

if ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -c libx265 >/dev/null; then
  if [ -n "${CI:-}" ]; then
    echo "ffmpeg with libx265 is missing: CI installs it" >&2
    exit 1
  fi
  echo "lane-o-panel-film: SKIPPED (no ffmpeg with libx265 here)"
  exit 0
fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export TMPDIR="$work"

cc -std=c11 -Wall -Wextra -Werror -Iinclude service/oipc_play.c -o "$work/oipc_play"
cc -std=c11 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Iinclude -Itest \
  service/oipc_{rtp,join,video,view}.c service/{video_out,panel_out,fpvos_enlarge}.c test/oipc_panel_fake.c test/oipc_slow_clock.c \
  -o "$work/oipc_view" -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror \
  -Wl,--wrap=clock_gettime -Wl,--wrap=clock_nanosleep -Wl,--wrap=usleep -Wl,--wrap=pthread_cond_timedwait -lpthread -ldl -lm
export ASAN_OPTIONS=detect_leaks=0 # the display's memory is never freed on purpose

# Four strips without shared rows, and four that share 32, 16 and 16
films=()
for f in hd90:224:0,224,448,672 hd90s:240:0,208,432,656; do
  IFS=: read -r form height tops <<<"$f"
  python3 -B tools/make_strip_film.py --seconds 2 --form "$form" "$work/$form.h265"
  films+=("$work/$form.h265:896:$height:180:$tops")
done
python3 -B test/oipc_panel_film_test.py "$work/oipc_play" "$work/oipc_view" "${films[@]}"
echo "lane-o-panel-film: ok"
