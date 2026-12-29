#!/usr/bin/env bash
# mod.json build manifest and check_build.sh. SPDX-License-Identifier: AGPL-3.0-or-later
# Run from repo root:
#   bash test/lane-o-build.sh
#
# Exact commands:
#   python3 -c 'import numpy'
#   python3 test/mod_build_manifest.py
#   bash tools/check_build.sh --manifest
#   cc -std=c11 -Wall -Wextra -Werror test/mod_build_elf_probe.c -o "$work/mod_build_elf_probe"
#   bash tools/check_build.sh --host "$work/mod_build_elf_probe"
#   echo not-elf > "$work/not_elf"
#   bash tools/check_build.sh "$work/not_elf"  # must fail
#   cc -std=c11 -Wall -Wextra -Werror test/mod_build_bad_needed.c -lpthread -o "$work/bad_needed"
#   bash tools/check_build.sh "$work/bad_needed"  # must fail
#   cc -std=c11 -Wall -Wextra -Werror test/mod_build_oversized.c -o "$work/oversized"
#   bash tools/check_build.sh "$work/oversized"  # must fail
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

python3 -c 'import numpy'

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

python3 test/mod_build_manifest.py

bash tools/check_build.sh --manifest

cc -std=c11 -Wall -Wextra -Werror test/mod_build_elf_probe.c -o "$work/mod_build_elf_probe"
bash tools/check_build.sh --host "$work/mod_build_elf_probe"

printf 'not an elf\n' >"$work/not_elf"
if bash tools/check_build.sh "$work/not_elf" >/dev/null 2>&1; then
  echo "check_build.sh must fail on non-ELF input" >&2
  exit 1
fi

cc -std=c11 -Wall -Wextra -Werror test/mod_build_bad_needed.c -lpthread -o "$work/bad_needed"
if bash tools/check_build.sh "$work/bad_needed" >/dev/null 2>&1; then
  echo "check_build.sh must fail on disallowed NEEDED library" >&2
  exit 1
fi

cc -std=c11 -Wall -Wextra -Werror -O0 test/mod_build_oversized.c -o "$work/oversized"
if bash tools/check_build.sh "$work/oversized" >/dev/null 2>&1; then
  echo "check_build.sh must fail when total size exceeds budget" >&2
  exit 1
fi

echo "lane-o-build: ok"