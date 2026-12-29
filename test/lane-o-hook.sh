#!/usr/bin/env bash
# The radio hook (fw/hook/): what it refuses to write, its packer and requests, four antennas combined, the whole of it on a
# simulated radio, and its images where there is a compiler for the radio's cores. SPDX-License-Identifier: AGPL-3.0-or-later
# Run from repo root:
#   bash test/lane-o-hook.sh
#   bash test/lane-o-hook.sh --renew-log    write test/hook/hook_log*.txt anew, after a change that is meant to be in it
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

for t in write_rule_test packer_test mrc4_test hook_sim_test; do
  cc -std=gnu11 -O2 -Wall -Wextra -Werror -I test/hook -I fw/hook -I include "test/hook/$t.c" -o "$work/$t" -lm
  "$work/$t"
done

"$work/hook_sim_test" --log > "$work/hook_log.txt"
"$work/hook_sim_test" --log-four > "$work/hook_log_four.txt"
for log in hook_log.txt hook_log_four.txt; do
  if [ "${1:-}" = --renew-log ]; then
    cp "$work/$log" "test/hook/$log"
    echo "lane-o-hook: test/hook/$log is written anew"
  elif ! diff -u "test/hook/$log" "$work/$log" > "$work/diff"; then
    head -n 60 "$work/diff"
    echo "FAIL: the hook does something else to the radio than test/hook/$log says, or in another order" >&2
    exit 1
  fi
done

python3 test/oipc_hook_image_test.py

rc=0
bash tools/build_hook.sh "$work" || rc=$?
if [ "$rc" = 77 ] && [ -n "${CI:-}" ]; then
  echo "FAIL: the image was not built, and CI has to build it (needs clang, lld and llvm)" >&2
  exit 1
elif [ "$rc" = 77 ]; then
  echo "lane-o-hook: SKIPPED the image itself: it was not compiled, linked or measured here (needs clang and lld)"
elif [ "$rc" != 0 ]; then
  exit "$rc"
fi

echo "lane-o-hook: ok"
