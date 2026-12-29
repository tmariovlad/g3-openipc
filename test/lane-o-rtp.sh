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

python3 test/oipc_rtp_vectors.py "$work/vectors.bin"
"$work/oipc_rtp_test" --vectors "$work/vectors.bin"