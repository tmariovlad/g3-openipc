#!/usr/bin/env bash
# The DSP's 64-point FFT in the simulator against the C receiver's. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

ONB="$ROOT/service/onboard"
cc -std=gnu11 -O2 -Wall -Wextra -Werror -shared -fPIC -I"$ONB" \
  "$ONB/ofdm_tables.c" "$ONB/ofdm_squelch.c" "$ONB/ofdm_resample.c" \
  "$ONB/ofdm_fft_eq.c" "$ONB/ofdm_viterbi.c" "$ONB/ofdm_ldpc.c" "$ONB/ofdm_rx.c" \
  -lm -lpthread -o "$work/onboard.so"
PYTHONDONTWRITEBYTECODE=1 timeout 120 python3 -u test/dsp_fft64_test.py "$work/onboard.so"

echo "lane-o-dsp-fft passed"
