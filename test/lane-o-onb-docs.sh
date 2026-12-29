#!/usr/bin/env bash
# lane/o-onb-docs — docs/onboard-radio.md presence and hygiene (run from repo root).
#
# Run:
#   bash test/lane-o-onb-docs.sh
# (No cc compile step; hygiene checks only.)
set -euo pipefail

LANE_TIMEOUT_SEC="${LANE_TIMEOUT_SEC:-120}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

DOC="docs/onboard-radio.md"
test -f "$DOC"

# Reject common local-path leakage (public repo rule).
if grep -qE '/home/[^/ ]+/|/Users/|~/|/dev/g3/' "$DOC"; then
  echo "onboard-radio.md: local path or username" >&2
  exit 1
fi

timeout "$LANE_TIMEOUT_SEC" python3 - <<'PY'
import pathlib
import signal
import sys

def on_alarm(_signum, _frame):
    raise TimeoutError("lane-o-onb-docs python check timed out")

signal.signal(signal.SIGALRM, on_alarm)
signal.alarm(60)

doc = pathlib.Path("docs/onboard-radio.md").read_text(encoding="utf-8")
if len(doc.strip()) < 500:
    print("onboard-radio.md: too short", file=sys.stderr)
    sys.exit(1)
print("lane-o-onb-docs: ok")
PY