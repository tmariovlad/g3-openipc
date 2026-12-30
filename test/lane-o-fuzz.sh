#!/usr/bin/env bash
# lane/q-o-fuzz: deterministic ASan/UBSan fuzz of wire parsers, oipc_rx and RTP depacketiser.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
WFB_SRC="$ROOT/third_party/wfb-ng"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

ZFEX_CFLAGS=(
  -Wall
  -Wextra
  -Werror
  -O1
  -g
  -fno-omit-frame-pointer
  -fsanitize=address,undefined
  -fno-sanitize-recover=undefined
  -fno-strict-aliasing
  -DZFEX_UNROLL_ADDMUL_SIMD=8
  -DZFEX_USE_INTEL_SSSE3
  -DZFEX_USE_ARM_NEON
  -DZFEX_INLINE_ADDMUL
  -DZFEX_INLINE_ADDMUL_SIMD
)

FUZZ_CFLAGS=(
  -std=c11
  -Wall
  -Wextra
  -Werror
  -O1
  -g
  -fno-omit-frame-pointer
  -fsanitize=address,undefined
  -fno-sanitize-recover=undefined
  -Iinclude
  -Ithird_party/tweetnacl
  -I"$WFB_SRC/src"
  -DOIPC_FUZZ_COUNTERS
  -DOIPC_RX_FUZZ_HARNESS
)

cc -std=c11 -Wall -Wextra -Wno-sign-compare -Ithird_party/tweetnacl \
  -c third_party/tweetnacl/tweetnacl.c -o "$work/tweetnacl.o"

cc "${ZFEX_CFLAGS[@]}" -Wno-sign-compare \
  -I"$WFB_SRC/src" \
  -c -o "$work/zfex_rx.o" "$WFB_SRC/src/zfex.c"

cc "${FUZZ_CFLAGS[@]}" \
  service/oipc_wire.c \
  service/oipc_rx.c \
  service/oipc_rtp.c \
  service/oipc_crypto.c \
  service/oipc_randombytes_stub.c \
  test/oipc_fuzz_hits.c \
  test/oipc_fuzz.c \
  "$work/zfex_rx.o" \
  "$work/tweetnacl.o" \
  -Wl,--wrap=crypto_box_curve25519xsalsa20poly1305_tweet_beforenm \
  -o "$work/oipc_fuzz" \
  -lrt -lsodium

python3 test/oipc_fuzz_vectors.py "$work/corpus.bin"

export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1
export UBSAN_OPTIONS=print_stacktrace=1

"$work/oipc_fuzz" "$work/corpus.bin" 600 "$work/gs.key"

echo "lane-o-fuzz passed"