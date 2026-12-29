#!/usr/bin/env bash
# wfb-ng vector capture (-D UDP) and libsodium verification. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# --- run vector generator (build included) ---
bash tools/make_vectors.sh "$work/vectors"

# Guard wrapper must refuse missing -D and not execute the wrapped binary.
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
guard_rc=0
bash tools/run_wfb_tx_guard.sh "$stub_dir/wfb_tx_stub.sh" -K /dev/null > /dev/null 2>"$guard_err" || guard_rc=$?
if [ "$guard_rc" -ne 1 ]; then
  echo "run_wfb_tx_guard.sh should exit 1 without -D (got $guard_rc)"
  exit 1
fi
if [ -e "$WFB_TX_STUB_MARK" ]; then
  echo "run_wfb_tx_guard.sh should refuse before running wrapped binary"
  exit 1
fi
python3 - "$guard_err" <<'PY'
import sys
from pathlib import Path

stderr_text = Path(sys.argv[1]).read_text()
if "refusing to run wfb_tx without valid -D <port>" not in stderr_text:
    raise SystemExit(f"missing refusal message: {stderr_text!r}")
PY

python3 -u test/wfb_vector_check.py "$work/vectors"

echo "lane-o-vectors passed"