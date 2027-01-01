#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Pictures in strips, from oipc_play's packets through oipc_view to a fake decoder, and the film tool. Run from repo root.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export TMPDIR="$work"

cflags=(-std=c11 -Wall -Wextra -Werror -Iinclude)
cc "${cflags[@]}" service/oipc_play.c -o "$work/oipc_play"
cc "${cflags[@]}" \
  service/oipc_{rtp,join,video,view}.c service/{video_out,panel_out,fpvos_enlarge}.c test/oipc_video_hal_fake.c \
  -o "$work/oipc_view" -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror -lpthread -ldl -lm
cc "${cflags[@]}" -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  service/oipc_{rtp,join,video}.c test/oipc_strips_rig.c -o "$work/oipc_strips_rig"

python3 -B test/oipc_strips_test.py "$work/oipc_play" "$work/oipc_view" "$work/oipc_strips_rig"

if ffmpeg -hide_banner -encoders 2>/dev/null | grep -c libx265 >/dev/null; then
  python3 -B tools/make_strip_film.py --seconds 0.5 --late --form 480x3 "$work/film.h265"
  port="$(python3 -c 'import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')"
  for f in "-s 0,160,320 film.h265" "film.joined.h265"; do
    # shellcheck disable=SC2086 # two words
    log="$(cd "$work" && OIPC_PLAY_VIEW="$work/oipc_view" OIPC_VIEW_HIDE_GUI=0 OIPC_FAKE_2D=1 OIPC_PLAY_DECODERS=none \
      ./oipc_play -l 1 -r 300 -p "$port" $f 2>&1)" || { echo "$log"; exit 1; }
    grep -F "size=640x160 pictures=150 refused=0 decoded=150 " <<<"$log" || { echo "$log"; exit 1; }
  done
elif [ -n "${CI:-}" ]; then
  echo "ffmpeg with libx265 is missing: CI installs it" >&2
  exit 1
else
  echo "SKIPPED: the film tool (no ffmpeg with libx265 here)"
fi
