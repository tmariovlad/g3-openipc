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
#   bash tools/check_build.sh "$work/mod_build_elf_probe"  # strict NEEDED; must fail on libc.so.6
#   echo not-elf > "$work/not_elf"
#   bash tools/check_build.sh "$work/not_elf"  # must fail
#   cc -std=c11 -Wall -Wextra -Werror test/mod_build_bad_needed.c -lsodium -o "$work/bad_needed"
#   bash tools/check_build.sh --host "$work/bad_needed" > "$work/bad_needed.log" 2>&1  # must fail
#   grep -E 'disallowed NEEDED .*libsodium' "$work/bad_needed.log"
#   cc -std=c11 -Wall -Wextra -Werror test/mod_build_oversized.c -o "$work/oversized"
#   bash tools/check_build.sh --host "$work/oversized" > "$work/oversized.log" 2>&1  # must fail
#   grep 'total size exceeds' "$work/oversized.log"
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

if bash tools/check_build.sh "$work/mod_build_elf_probe" >"$work/strict_needed.log" 2>&1; then
  echo "check_build.sh strict mode must reject host libc.so.6 NEEDED" >&2
  exit 1
fi
if ! grep -Eq 'disallowed NEEDED libc\.so' "$work/strict_needed.log"; then
  echo "check_build.sh strict mode must report disallowed libc NEEDED dependency" >&2
  cat "$work/strict_needed.log" >&2
  exit 1
fi

printf 'not an elf\n' >"$work/not_elf"
if bash tools/check_build.sh "$work/not_elf" >/dev/null 2>&1; then
  echo "check_build.sh must fail on non-ELF input" >&2
  exit 1
fi

cc -std=c11 -Wall -Wextra -Werror test/mod_build_bad_needed.c -lsodium -o "$work/bad_needed"
if bash tools/check_build.sh --host "$work/bad_needed" >"$work/bad_needed.log" 2>&1; then
  echo "check_build.sh must fail on disallowed NEEDED library" >&2
  exit 1
fi
if ! grep -Eq 'disallowed NEEDED .*libsodium' "$work/bad_needed.log"; then
  echo "check_build.sh must report disallowed libsodium NEEDED dependency" >&2
  cat "$work/bad_needed.log" >&2
  exit 1
fi

cc -std=c11 -Wall -Wextra -Werror -O0 test/mod_build_oversized.c -o "$work/oversized"
if bash tools/check_build.sh --host "$work/oversized" >"$work/oversized.log" 2>&1; then
  echo "check_build.sh must fail when total size exceeds budget" >&2
  exit 1
fi
if ! grep -q 'total size exceeds' "$work/oversized.log"; then
  echo "check_build.sh must report size overflow when oversized ELF is checked" >&2
  cat "$work/oversized.log" >&2
  exit 1
fi

echo "lane-o-build: ok"
