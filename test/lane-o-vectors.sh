#!/usr/bin/env bash
# wfb-ng vector capture (-D UDP) and libsodium verification. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
WFB_SRC="$ROOT/third_party/wfb-ng"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cc -Wall -O2 -fno-strict-aliasing \
  -DZFEX_UNROLL_ADDMUL_SIMD=8 \
  -DZFEX_USE_INTEL_SSSE3 \
  -DZFEX_USE_ARM_NEON \
  -DZFEX_INLINE_ADDMUL \
  -DZFEX_INLINE_ADDMUL_SIMD \
  -fPIC -shared -o "$work/libzfex_vec.so" \
  "$WFB_SRC/src/zfex.c"
export WFB_VECTOR_ZFEX_SO="$work/libzfex_vec.so"

# --- run vector generator (build included) ---
bash tools/make_vectors.sh "$work/vectors"

# Guard wrapper must refuse unsafe argv and not execute the wrapped binary.
stub_dir="$work/stub"
mkdir -p "$stub_dir"
cat >"$stub_dir/wfb_tx_stub.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
echo "stub executed" >"${WFB_TX_STUB_MARK:?}"
exit 99
EOF
chmod +x "$stub_dir/wfb_tx_stub.sh"

export WFB_TX_STUB_MARK="$work/stub-ran"
guard_err="$work/guard.stderr"

expect_guard_refusal() {
  local label="$1"
  shift
  rm -f "$WFB_TX_STUB_MARK"
  guard_err="$work/guard.${label}.stderr"
  guard_rc=0
  bash tools/run_wfb_tx_guard.sh "$stub_dir/wfb_tx_stub.sh" "$@" > /dev/null 2>"$guard_err" || guard_rc=$?
  if [ "$guard_rc" -ne 1 ]; then
    echo "run_wfb_tx_guard.sh should exit 1 for $label (got $guard_rc)"
    exit 1
  fi
  if [ -e "$WFB_TX_STUB_MARK" ]; then
    echo "run_wfb_tx_guard.sh should refuse before running wrapped binary ($label)"
    exit 1
  fi
  python3 - "$guard_err" <<'PY'
import sys
from pathlib import Path

stderr_text = Path(sys.argv[1]).read_text()
needle = "refusing to run wfb_tx without valid -D <port>"
if needle not in stderr_text:
    raise SystemExit(f"missing refusal message: {stderr_text!r}")
PY
}

expect_guard_refusal "missing-d" -K /dev/null vectordummy
expect_guard_refusal "d-zero-prefix" -D 00 -K /dev/null vectordummy
expect_guard_refusal "d-overflow-atoi" -D 4294967296 -K /dev/null vectordummy
expect_guard_refusal "injector-flag" -D 5000 -I 10000 -K /dev/null vectordummy
expect_guard_refusal "key-swallows-d" -K -D 5000 -k 1 -n 1 -u 5001 -e 0 -p 0 -l 60000 vectordummy
expect_guard_refusal "distributor-flag" -D 5000 -d 127.0.0.1:1 -K /dev/null vectordummy

rm -f "$WFB_TX_STUB_MARK"
guard_rc=0
bash tools/run_wfb_tx_guard.sh "$stub_dir/wfb_tx_stub.sh" \
  -D 5000 -K /dev/null -k 1 -n 1 -u 5001 -e 0 -p 0 -l 60000 vectordummy \
  > /dev/null 2>"$guard_err" || guard_rc=$?
if [ "$guard_rc" -ne 99 ]; then
  echo "run_wfb_tx_guard.sh should run wrapped binary for allowed argv (got $guard_rc)"
  exit 1
fi
if [ ! -e "$WFB_TX_STUB_MARK" ]; then
  echo "run_wfb_tx_guard.sh allowed argv should execute wrapped binary"
  exit 1
fi

python3 -u test/wfb_vector_check.py "$work/vectors"

echo "lane-o-vectors passed"