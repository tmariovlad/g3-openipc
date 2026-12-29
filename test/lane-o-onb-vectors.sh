#!/usr/bin/env bash
# OFDM FIQ1 vector generator (IEEE 802.11 HT-MF 10 MHz oracle). Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# PHY round-trip, wfb MAC/FCS, and minimal WFB_DIR -> FIQ1 pipeline (no keys committed).
python3 -u tools/make_ofdm_vectors.py --self-test
python3 -u test/ofdm_vector_check.py

echo "lane-o-onb-vectors passed"