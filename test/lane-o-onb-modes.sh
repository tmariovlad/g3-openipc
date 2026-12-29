#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Onboard decoder on every HT mode an air unit can send, from an independent transmitter. Run from repo root.
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ONB="$ROOT/service/onboard"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export OPENBLAS_NUM_THREADS=1

cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -I"$ONB" "$ONB"/ofdm_{tables,squelch,resample,fft_eq,viterbi,rx,bench_main}.c -lm -lpthread -o "$work/bench"

value() { { grep -oE "\b$2=[0-9]+" <<<"$1" || true; } | tail -n 1 | cut -d= -f2; }

# name, packets, antennas, then the generator's arguments. All packets have to arrive with their payload.
all_arrive() {
  local name="$1" n="$2" ants="$3" out; shift 3
  python3 "$ROOT/test/onboard_ht_modes.py" "$work/$name.iq" --packets "$n" --antennas "$ants" "$@"
  out="$("$work/bench" "$work/$name.iq" --phy auto --ant "$([ "$ants" = 4 ] && echo auto || echo best)" --threads 1 2>&1 || true)"
  rm -f "$work/$name.iq"
  if [ "$(value "$out" fcs_ok)" = "$n" ] && [ "$(value "$out" payload_bad)" = 0 ]; then
    echo "$name: $n of $n"
  else
    echo "ERROR: $name: $(value "$out" fcs_ok) of $n packets"
    grep -E "^PHY|^OIPC|ERROR|runtime error" <<<"$out" || true
    return 1
  fi
}

failed=0
start() {
  while [ "$(jobs -rp | wc -l)" -ge 2 ]; do wait -n || failed=1; done
  "$@" &
}

# The largest packet wfb-ng makes (4045 bytes and the checksum); the clocks may be 40 ppm apart.
for mcs in 1 2 4; do start all_arrive "long_mcs$mcs" 2 1 --mcs "$mcs" --bytes 4053; done
start all_arrive long_mcs1_fast 2 1 --mcs 1 --bytes 4053 --ppm 40
start all_arrive long_mcs1_slow 2 1 --mcs 1 --bytes 4053 --ppm -40

while [ -n "$(jobs -rp)" ]; do wait -n || failed=1; done
[ "$failed" = 0 ] || { echo "ERROR: packets were lost" >&2; exit 1; }
echo "OK: onboard modes"
