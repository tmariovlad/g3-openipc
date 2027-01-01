#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# oipc_view: loopback UDP RTP -> oipc_video (fake decoder). Run from repo root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

CFLAGS=(
  -std=c11
  -Wall
  -Wextra
  -Werror
  -DOIPC_VIEW_TEST
  -Iinclude
)

VIDEO_SRCS=(
  service/oipc_rtp.c
  service/oipc_video.c
  service/oipc_join.c
  service/oipc_view.c
  service/video_out.c
  service/panel_out.c
  service/fpvos_enlarge.c
)

cc "${CFLAGS[@]}" \
  "${VIDEO_SRCS[@]}" \
  test/oipc_video_hal_fake.c \
  test/oipc_view_test.c \
  -o "$work/oipc_view_test" \
  -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror \
  -lpthread -ldl -lm

"$work/oipc_view_test"