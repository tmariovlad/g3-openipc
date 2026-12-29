#!/usr/bin/env bash
# lane/o-onb-docs - docs/onboard-radio.md existence + local-path hygiene checks.
#
# Run from repo root:
#   bash test/lane-o-onb-docs.sh
#
# Test command (docs-only lane, no compile step):
#   timeout 120 python3 - docs/onboard-radio.md <<'PY'
#   ...inline checker below...
#   PY
set -euo pipefail

LANE_TIMEOUT_SEC="${LANE_TIMEOUT_SEC:-120}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

DOC="docs/onboard-radio.md"
test -f "$DOC"

timeout "$LANE_TIMEOUT_SEC" python3 - "$DOC" <<'PY'
import pathlib
import re
import sys

doc_path = pathlib.Path(sys.argv[1])
doc = doc_path.read_text(encoding="utf-8")

# Keep public docs free of machine-local paths.
if re.search(r"/home/|/Users/|~/|/dev/g3/|[A-Za-z]:\\\\", doc):
    print(f"{doc_path}: local path leakage", file=sys.stderr)
    raise SystemExit(1)
PY

echo "lane-o-onb-docs: ok"
