#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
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
  -Iinclude
)

cc "${CFLAGS[@]}" \
  service/oipc_rtp.c \
  test/oipc_rtp_test.c \
  -o "$work/oipc_rtp_test"

"$work/oipc_rtp_test"

cc "${CFLAGS[@]}" -g -fsanitize=address,undefined service/oipc_rtp.c test/oipc_rtp_loss_test.c -o "$work/oipc_rtp_loss_test"
"$work/oipc_rtp_loss_test"

cc "${CFLAGS[@]}" -g -fsanitize=address,undefined -fno-sanitize-recover=undefined service/oipc_rtp.c test/oipc_rtp_strips_test.c \
  -o "$work/oipc_rtp_strips_test"
"$work/oipc_rtp_strips_test"

python3 test/oipc_rtp_vectors.py "$work/vectors.bin"
"$work/oipc_rtp_test" --vectors "$work/vectors.bin"

if cc "${CFLAGS[@]}" -fno-omit-frame-pointer -fsanitize=address,undefined \
  service/oipc_rtp.c \
  test/oipc_rtp_test.c \
  -o "$work/oipc_rtp_test_asan"; then
  ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 \
    "$work/oipc_rtp_test_asan"
  ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 \
    "$work/oipc_rtp_test_asan" --vectors "$work/vectors.bin"
else
  echo "lane-o-rtp: sanitizer build skipped (compile failed)" >&2
fi