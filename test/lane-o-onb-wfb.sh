#!/usr/bin/env bash
# Onboard radio source: OFDM decode -> wfb forwarder -> oipc_rx. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ONB="$ROOT/service/onboard"
WFB_SRC="$ROOT/third_party/wfb-ng"
TEST_TIMEOUT_SEC=300

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

ZFEX_CFLAGS=(
  -Wall
  -Wextra
  -Werror
  -O2
  -fno-strict-aliasing
  -DZFEX_UNROLL_ADDMUL_SIMD=8
  -DZFEX_USE_INTEL_SSSE3
  -DZFEX_USE_ARM_NEON
  -DZFEX_INLINE_ADDMUL
  -DZFEX_INLINE_ADDMUL_SIMD
)

OFDM_SRCS=(
  "$ONB/ofdm_tables.c"
  "$ONB/ofdm_squelch.c"
  "$ONB/ofdm_resample.c"
  "$ONB/ofdm_fft_eq.c"
  "$ONB/ofdm_viterbi.c"
  "$ONB/ofdm_rx.c"
)

cc -std=c11 -Wall -Wextra -Werror -Iinclude -I"$ONB" \
  service/oipc_onboard_fwd.c \
  service/oipc_wire.c \
  test/oipc_onboard_fwd_test.c \
  -o "$work/oipc_onboard_fwd_test"

cc -std=c11 "${ZFEX_CFLAGS[@]}" -Wno-sign-compare -I"$WFB_SRC/src" \
  -c -o "$work/zfex_emit.o" "$WFB_SRC/src/zfex.c"

cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude -I"$WFB_SRC/src" \
  test/oipc_wfb_emit.c \
  service/oipc_wire.c \
  "$work/zfex_emit.o" \
  -o "$work/oipc_wfb_emit" \
  -lsodium

cc -std=gnu11 -Wall -Wextra -Wno-sign-compare \
  -Ithird_party/tweetnacl \
  -c third_party/tweetnacl/tweetnacl.c -o "$work/tweetnacl.o"

cc -std=c11 "${ZFEX_CFLAGS[@]}" -Wno-sign-compare \
  -I"$WFB_SRC/src" \
  -c -o "$work/zfex_rx.o" "$WFB_SRC/src/zfex.c"

cc -std=c11 "${ZFEX_CFLAGS[@]}" \
  -Iinclude \
  -Ithird_party/tweetnacl \
  -I"$WFB_SRC/src" \
  service/oipc_rx.c \
  service/oipc_crypto.c \
  service/oipc_randombytes_stub.c \
  service/oipc_wire.c \
  "$work/zfex_rx.o" \
  "$work/tweetnacl.o" \
  -o "$work/oipc_rx" \
  -lrt

cc -std=gnu11 -Wall -Wextra -Werror -O2 \
  -Iinclude \
  -I"$ONB" \
  "${OFDM_SRCS[@]}" \
  "$ONB/iq_cap_safety.c" \
  "$ONB/transport_sparrow2_sdr.c" \
  service/oipc_onboard_fwd.c \
  service/oipc_onboard.c \
  service/oipc_wire.c \
  -lm -lpthread \
  -o "$work/oipc_onboard"

cc -std=gnu99 -Wall -Wextra -Werror -O2 \
  -I"$WFB_SRC/src" \
  -o "$work/wfb_keygen" \
  "$WFB_SRC/src/keygen.c" \
  -lsodium

"$work/oipc_onboard_fwd_test"

cc -std=gnu11 -Wall -Wextra -Werror -O2 \
  -I"$ONB" \
  "${OFDM_SRCS[@]}" \
  "$ONB/ofdm_bench_main.c" \
  -lm -lpthread \
  -o "$work/onboard_ofdm_bench"

timeout "${TEST_TIMEOUT_SEC}" python3 -u test/oipc_onboard_vector_decode.py \
  "$work/onboard_ofdm_bench" \
  "$work/oipc_wfb_emit" \
  "$work/wfb_keygen"

timeout "${TEST_TIMEOUT_SEC}" python3 -u test/oipc_onboard_e2e.py \
  "$work" \
  "$work/oipc_onboard" \
  "$work/oipc_rx" \
  "$work/oipc_wfb_emit" \
  "$work/wfb_keygen"

echo "lane-o-onb-wfb passed"