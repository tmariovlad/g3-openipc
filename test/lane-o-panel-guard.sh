#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# The panel gets DJI's timing back however the viewer ends, against a made-up panel. Run from repo root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

build() { # OUT FLAGS...
  local out=$1
  shift
  cc -std=c11 -Wall -Wextra -Werror "$@" -DOIPC_VIEW_TEST -Iinclude -Itest \
    service/oipc_rtp.c service/oipc_video.c service/oipc_view.c service/video_out.c service/panel_out.c \
    service/fpvos_enlarge.c test/oipc_panel_fake.c test/oipc_panel_guard_test.c \
    -o "$work/$out" \
    -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror \
    -lpthread -ldl -lm
}

build plain
mkdir "$work/panels"
"$work/plain" "$work/panels"

# The display's memory is never freed on purpose, so leaks are not looked for
build checked -g -fsanitize=address,undefined -fno-sanitize-recover=all
mkdir "$work/panels-checked"
ASAN_OPTIONS=detect_leaks=0 "$work/checked" "$work/panels-checked"
echo "lane-o-panel-guard: ok"
