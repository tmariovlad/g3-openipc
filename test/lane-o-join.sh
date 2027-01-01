#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# oipc_join: a picture's strips as one H.265 stream, compared with the Python twin and through ffmpeg. Run from repo root.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cflags=(-std=c11 -Wall -Wextra -Werror -Iinclude)
cc "${cflags[@]}" -O2 service/oipc_join.c tools/join_strips.c -o "$work/join_strips"
cc "${cflags[@]}" -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  service/oipc_join.c tools/join_strips.c -o "$work/join_strips_checked"

python3 -B test/oipc_join_test.py "$work/join_strips" "$work/join_strips_checked"
