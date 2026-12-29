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

echo "lane-o-build: ok"