#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build oipc_rx and compare with wfb_rx -a on vector feeds. Run from repo root.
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
  -O2
  -fno-strict-aliasing
  -DZFEX_UNROLL_ADDMUL_SIMD=8
  -DZFEX_USE_INTEL_SSSE3
  -DZFEX_USE_ARM_NEON
  -DZFEX_INLINE_ADDMUL
  -DZFEX_INLINE_ADDMUL_SIMD
)

cc -std=c11 -Wall -Wextra -Wno-sign-compare -Ithird_party/tweetnacl \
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

ver="$(python3 "$WFB_SRC/version.py" 0 unknown)"
vstr="${ver}-release"

WFB_REF_CXXFLAGS=(
  -Wall
  -Wextra
  -O2
  -fno-strict-aliasing
  -Wno-error
  -Wno-missing-field-initializers
  -Wno-unused-parameter
  -DZFEX_UNROLL_ADDMUL_SIMD=8
  -DZFEX_USE_INTEL_SSSE3
  -DZFEX_USE_ARM_NEON
  -DZFEX_INLINE_ADDMUL
  -DZFEX_INLINE_ADDMUL_SIMD
)

g++ "${WFB_REF_CXXFLAGS[@]}" -std=gnu++11 \
  "-DWFB_VERSION=\"${vstr}\"" \
  -I"$WFB_SRC/src" \
  -c -o "$work/wifibroadcast.o" "$WFB_SRC/src/wifibroadcast.cpp"
g++ "${WFB_REF_CXXFLAGS[@]}" -std=gnu++11 \
  "-DWFB_VERSION=\"${vstr}\"" \
  -I"$WFB_SRC/src" \
  -c -o "$work/rx.o" "$WFB_SRC/src/rx.cpp"
cc "${ZFEX_CFLAGS[@]}" -Wno-address-of-packed-member -std=gnu99 \
  -I"$WFB_SRC/src" \
  -c -o "$work/radiotap.o" "$WFB_SRC/src/radiotap.c"
cc "${ZFEX_CFLAGS[@]}" -Wno-sign-compare -std=gnu99 \
  -I"$WFB_SRC/src" \
  -c -o "$work/zfex_wfb.o" "$WFB_SRC/src/zfex.c"
g++ "${WFB_REF_CXXFLAGS[@]}" -std=gnu++11 \
  -o "$work/wfb_rx" \
  "$work/rx.o" "$work/radiotap.o" "$work/zfex_wfb.o" "$work/wifibroadcast.o" \
  -lrt -lsodium -lpcap

bash tools/make_vectors.sh "$work/vectors" "$work/wfb_tools"

python3 test/oipc_rx_parity.py "$work/vectors" "$work/wfb_rx" "$work/oipc_rx" "$work/wfb_tools/wfb_tx"
TMPDIR="$work" python3 test/oipc_rx_early_test.py "$work/vectors" "$work/oipc_rx" "$work/wfb_tools/wfb_tx"

# Both programs together, from the real wfb_tx to the fake decoder
cc -std=c11 -Wall -Wextra -Werror -Iinclude service/oipc_play.c -o "$work/oipc_play"
cc -std=c11 -Wall -Wextra -Werror -Iinclude \
  service/oipc_{rtp,join,video,view}.c service/{video_out,panel_out,fpvos_enlarge}.c test/oipc_video_hal_fake.c \
  -o "$work/oipc_view" -Wl,--wrap=dlopen -Wl,--wrap=dlsym -Wl,--wrap=dlerror -lpthread -ldl -lm
TMPDIR="$work" python3 -B test/oipc_rx_view_test.py "$work/vectors" "$work/oipc_rx" "$work/wfb_tools/wfb_tx" "$work/oipc_play" "$work/oipc_view"

echo "lane-o-rx passed"