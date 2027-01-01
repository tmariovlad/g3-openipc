#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# The arithmetic behind the locked panel, with made-up clocks: rate of the camera, lock, where the panel reads. Run from repo root.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

for t in oipc_cadence_test oipc_beam_test fpvos_panel_test; do
  cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -Iinclude "test/$t.c" -o "$work/$t" -lm
  "$work/$t"
done
echo "lane-o-panel-logic: ok"
