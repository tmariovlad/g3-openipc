#!/usr/bin/env bash
# Recordings (HackRF, OpenOFDM's IQ recorder) -> tools/iq_recording.py -> decoder. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ONB="$ROOT/service/onboard"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cc -std=gnu11 -Wall -Wextra -Werror -O2 -I"$ONB" \
  "$ONB"/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx,bench_main}.c \
  -lm -lpthread -o "$work/onboard_ofdm_bench"

export OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1
timeout 900 python3 -u test/oipc_recordings_test.py "$work/onboard_ofdm_bench"

echo "lane-o-recordings passed"
