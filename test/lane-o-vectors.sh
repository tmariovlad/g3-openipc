#!/usr/bin/env bash
# wfb-ng vector capture (-D UDP) and libsodium verification. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# --- compile (same flags as third_party/wfb-ng/Makefile; outputs outside the tree) ---
WFB_SRC="$ROOT/third_party/wfb-ng"
TOOL_DIR="$work/wfb-tools"
BD="$TOOL_DIR/build"
mkdir -p "$BD"
VER="$(python3 "$WFB_SRC/version.py" 0 unknown)"
VSTR="${VER}-release"
CFLAGS_COMMON=(
  -Wall -O2 -fno-strict-aliasing
  -DZFEX_UNROLL_ADDMUL_SIMD=8
  -DZFEX_USE_INTEL_SSSE3
  -DZFEX_USE_ARM_NEON
  -DZFEX_INLINE_ADDMUL
  -DZFEX_INLINE_ADDMUL_SIMD
  "-DWFB_VERSION=\"${VSTR}\""
)
LDFLAGS=(-lrt -lsodium)

cc "${CFLAGS_COMMON[@]}" -std=gnu99 -c -o "$BD/zfex.o" "$WFB_SRC/src/zfex.c"
g++ "${CFLAGS_COMMON[@]}" -std=gnu++11 -c -o "$BD/wifibroadcast.o" "$WFB_SRC/src/wifibroadcast.cpp"
g++ "${CFLAGS_COMMON[@]}" -std=gnu++11 -c -o "$BD/tx.o" "$WFB_SRC/src/tx.cpp"
g++ "${CFLAGS_COMMON[@]}" -std=gnu++11 -o "$TOOL_DIR/wfb_tx" \
  "$BD/tx.o" "$BD/zfex.o" "$BD/wifibroadcast.o" "${LDFLAGS[@]}"
cc "${CFLAGS_COMMON[@]}" -std=gnu99 -c -o "$BD/keygen.o" "$WFB_SRC/src/keygen.c"
cc "${CFLAGS_COMMON[@]}" -std=gnu99 -o "$TOOL_DIR/wfb_keygen" "$BD/keygen.o" "${LDFLAGS[@]}"

cat >"$TOOL_DIR/run_wfb_tx.sh" <<WRAP
#!/usr/bin/env bash
set -euo pipefail
have_d=0
for arg in "\$@"; do
  case "\$arg" in
    -D|-D*) have_d=1; break ;;
  esac
done
if [ "\$have_d" -eq 0 ]; then
  echo "refusing to run wfb_tx without -D" >&2
  exit 1
fi
exec "$TOOL_DIR/wfb_tx" "\$@"
WRAP
chmod +x "$TOOL_DIR/run_wfb_tx.sh"

# --- run vector generator (uses g++/cc-built tools via tools/make_vectors.sh) ---
bash tools/make_vectors.sh "$work/vectors" "$TOOL_DIR"

# run_wfb_tx.sh must reject missing -D
no_d_rc=0
"$TOOL_DIR/run_wfb_tx.sh" -K /dev/null -k 1 -n 1 -u 1 lo 2>/dev/null || no_d_rc=$?
if [ "$no_d_rc" -ne 1 ]; then
  echo "run_wfb_tx.sh should exit 1 without -D (got $no_d_rc)"
  exit 1
fi

python3 -u test/wfb_vector_check.py "$work/vectors"

echo "lane-o-vectors passed"