#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# oipc_play: films as RTP into the real oipc_view (fake decoder). Run from repo root.
#   bash test/lane-o-play.sh [FILM PICTURES]   with a film: only that one, once
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export TMPDIR="$work"

cc -std=c11 -Wall -Wextra -Werror -Iinclude service/oipc_play.c -o "$work/oipc_play"
cc -std=c11 -Wall -Wextra -Werror -Iinclude \
  service/oipc_{rtp,join,video,view}.c service/{video_out,panel_out,fpvos_enlarge}.c test/oipc_video_hal_fake.c \
  -o "$work/oipc_view" -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror -lpthread -ldl -lm

python3 test/oipc_play_test.py "$work/oipc_play" "$work/oipc_view" "$@"
