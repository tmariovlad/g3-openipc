#!/usr/bin/env bash
# lane/o-onb-docs — docs/onboard-radio.md hygiene and reviewer claim checks (repo root).
#
# Run:
#   cc -std=c11 -Wall -Wextra -Werror -o /tmp/onb_docs_falcon_fc test/onb_docs_falcon_fc.c
#   /tmp/onb_docs_falcon_fc
#   python3 test/onb_docs_review.py
set -euo pipefail

LANE_TIMEOUT_SEC="${LANE_TIMEOUT_SEC:-120}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

DOC="docs/onboard-radio.md"
test -f "$DOC"

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

FC_TEST="$TMPDIR/onb_docs_falcon_fc"

cc -std=c11 -Wall -Wextra -Werror -o "$FC_TEST" test/onb_docs_falcon_fc.c
timeout "$LANE_TIMEOUT_SEC" "$FC_TEST"
timeout "$LANE_TIMEOUT_SEC" python3 test/onb_docs_review.py

echo "lane-o-onb-docs: ok"