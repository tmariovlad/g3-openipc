#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Onboard decoder on frames of a two-chain transmitter and on full-size packets at MCS 1. Run from repo root.
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ONB="$ROOT/service/onboard"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export OPENBLAS_NUM_THREADS=1

cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -I"$ONB" "$ONB"/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx,bench_main}.c -lm -lpthread -o "$work/bench"

n=6
fail=0
check() {  # name, generator arguments
  local name="$1" out ok; shift
  python3 "$ROOT/test/onboard_ht_frames.py" "$@" --packets "$n"
  out="$("$work/bench" "$work/$name.iq" --phy auto --ant best --threads 1 || true)"
  ok="$(grep -oE 'fcs_ok=[0-9]+' <<<"$out" | tail -n 1 | cut -d= -f2)"
  echo "$name: fcs_ok=${ok:-none} of $n"
  [ "${ok:-0}" = "$n" ] || fail=1
}
for m in 1 2 3 4; do check "two_chains_mcs$m" two_chains "$work/two_chains_mcs$m.iq" --mcs "$m"; done
check long_mcs1 long_mcs1 "$work/long_mcs1.iq"
[ "$fail" = 0 ] || { echo "ERROR: packets were lost" >&2; exit 1; }
echo "OK: onboard frames"
