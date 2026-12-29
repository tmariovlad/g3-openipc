#!/usr/bin/env bash
# OFDM FIQ1 vector generator (IEEE 802.11 HT-MF 10 MHz oracle). Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

TEST_TIMEOUT_SEC=300

run_py() {
  timeout "${TEST_TIMEOUT_SEC}" python3 -u "$@"
}

# PHY anchors from 802.11, pilot/scrambler/interleaver checks, literal MCS2 QPSK
# and MCS3 16-QAM waveform anchors, plus WFB_DIR -> FIQ1 pipeline checks including
# --snr-db, --cfo-hz, and --fmt 4.
run_py tools/make_ofdm_vectors.py --self-test
run_py test/ofdm_vector_check.py

echo "lane-o-onb-vectors passed"