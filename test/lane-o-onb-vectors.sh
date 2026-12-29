#!/usr/bin/env bash
# OFDM FIQ1 vector generator (IEEE 802.11 HT-MF 10 MHz oracle). Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

# PHY anchors from 802.11, pilot/scrambler/interleaver checks, and WFB_DIR -> FIQ1
# pipeline checks including --snr-db, --cfo-hz, and --fmt 4.
python3 -u tools/make_ofdm_vectors.py --self-test
python3 -u test/ofdm_vector_check.py

echo "lane-o-onb-vectors passed"