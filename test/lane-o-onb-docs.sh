#!/usr/bin/env bash
# lane/o-onb-docs — docs/onboard-radio.md presence and hygiene (run from repo root).
#
# Run:
#   bash test/lane-o-onb-docs.sh
# (No cc compile step; hygiene checks only.)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

DOC="docs/onboard-radio.md"
test -f "$DOC"

# Reject common local-path leakage (public repo rule).
if grep -qE '/home/[^/ ]+/|/Users/|~/|/dev/g3/' "$DOC"; then
  echo "onboard-radio.md: local path or username" >&2
  exit 1
fi

python3 - <<'PY'
import pathlib
import re
import sys

doc = pathlib.Path("docs/onboard-radio.md").read_text(encoding="utf-8")
if len(doc.strip()) < 500:
    print("onboard-radio.md: too short", file=sys.stderr)
    sys.exit(1)
# Each major section should cite at least one repository@commit pointer.
if doc.count("@") < 8:
    print("onboard-radio.md: expected repository@commit citations", file=sys.stderr)
    sys.exit(1)
if not re.search(r"service/onboard/ofdm_types\.h", doc):
    print("onboard-radio.md: missing Falcon decoder contract cite", file=sys.stderr)
    sys.exit(1)
if not re.search(r"wfb\.yaml", doc):
    print("onboard-radio.md: missing OpenIPC wfb defaults cite", file=sys.stderr)
    sys.exit(1)
print("lane-o-onb-docs: ok")
PY