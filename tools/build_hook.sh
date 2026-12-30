#!/usr/bin/env bash
# Build the radio hook's images, the hook and its second core's program, as tinkerglass does (host/cli/src/build.ts: the same
# flags and steps) and check them.
# usage: tools/build_hook.sh OUT_DIR      Exit 77: no compiler for it here.
# Takes clang, ld.lld and llvm-objcopy from ANDROID_NDK_HOME, or else from PATH (with or without a version suffix).
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

cd "$(dirname "$0")/.."
[ $# = 1 ] && [ -d "$1" ] || { echo "usage: $0 OUT_DIR" >&2; exit 2; }
out=$1

find_tool() {
  local dir f v
  if [ -n "${ANDROID_NDK_HOME:-}" ]; then
    for dir in "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/bin; do
      for f in "$dir/$1" "$dir/$1.exe"; do
        if [ -f "$f" ]; then printf '%s\n' "$f"; return 0; fi
      done
    done
  fi
  if command -v "$1"; then return 0; fi
  for v in 21 20 19 18 17 16 15 14; do
    if command -v "$1-$v"; then return 0; fi
  done
  return 1
}

if ! cc=$(find_tool clang) || ! ld=$(find_tool ld.lld) || ! objcopy=$(find_tool llvm-objcopy); then
  echo "build_hook: no clang, ld.lld and llvm-objcopy here" >&2
  exit 77
fi

while read -r src image; do
  "$cc" --target=armv7em-none-eabi -mcpu=cortex-m7 -mthumb -mfloat-abi=soft -O2 -ffreestanding -fno-builtin \
    -std=gnu11 -Wall -Wextra -Werror -c -o "$out/$src.o" "fw/hook/$src.c"
  "$ld" -T "fw/hook/$src.ld" -o "$out/$src.elf" "$out/$src.o"
  "$objcopy" -O binary "$out/$src.elf" "$out/$image"
  python3 test/oipc_hook_image_test.py "$out/$src.elf" "$out/$image"
done <<'IMAGES'
hook openipc_radio_hook.bin
cp_hook openipc_radio_cp.bin
IMAGES
