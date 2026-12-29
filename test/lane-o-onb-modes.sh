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
# NEED: a counter of the decoder that must not stay at zero.
all_arrive() {
  local name="$1" n="$2" ants="$3" out; shift 3
  python3 "$ROOT/test/onboard_ht_modes.py" "$work/$name.iq" --packets "$n" --antennas "$ants" "$@"
  out="$("$work/bench" "$work/$name.iq" --phy auto --ant "$([ "$ants" = 4 ] && echo auto || echo best)" --threads 1 2>&1 || true)"
  rm -f "$work/$name.iq"
  if [ "$(value "$out" fcs_ok)" = "$n" ] && [ "$(value "$out" payload_bad)" = 0 ] &&
     { [ -z "${NEED:-}" ] || [ "$(value "$out" "$NEED")" -gt 0 ]; }; then
    echo "$name: $n of $n${NEED:+, $NEED=$(value "$out" "$NEED")}"
  else
    echo "ERROR: $name: $(value "$out" fcs_ok) of $n packets${NEED:+, $NEED=$(value "$out" "$NEED")}"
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

# STBC: every chain reaches the antenna through a channel of its own.
for mcs in 1 2 3 4; do
  NEED=ht_stbc start all_arrive "stbc_mcs$mcs" 4 1 --stbc --mcs "$mcs" --echo 0.5
  NEED=ht_stbc start all_arrive "stbc_4ant_mcs$mcs" 4 4 --stbc --mcs "$mcs" --echo 0.5
done
NEED=ht_stbc start all_arrive stbc_long 2 1 --stbc --mcs 1 --bytes 4053 --ppm 40
# An odd number of symbols before the padding, and the other way round
NEED=ht_stbc start all_arrive stbc_odd 3 1 --stbc --mcs 2 --bytes 100
NEED=ht_stbc start all_arrive stbc_even 3 1 --stbc --mcs 2 --bytes 110
# Too weak for one antenna
NEED=mrc_ok start all_arrive stbc_rescued_mcs3 8 4 --stbc --mcs 3 --snr 10
NEED=mrc_ok start all_arrive stbc_rescued_mcs4 8 4 --stbc --mcs 4 --snr 13

# MCS 0: ten milliseconds of BPSK for the largest packet
start all_arrive mcs0 4 1 --mcs 0 --echo 0.5
start all_arrive mcs0_4ant 4 4 --mcs 0 --echo 0.5
start all_arrive mcs0_long_fast 2 1 --mcs 0 --bytes 4053 --ppm 40
start all_arrive mcs0_long_slow 2 1 --mcs 0 --bytes 4053 --ppm -40
start all_arrive mcs0_stbc 4 1 --mcs 0 --stbc --echo 0.5
start all_arrive mcs0_stbc_4ant 4 4 --mcs 0 --stbc --echo 0.5

# Too little silence for the squelch to end the burst: 4 us at 20 MHz. A frame of another station may come first.
start all_arrive joined 4 1 --mcs 2 --joined 80
start all_arrive joined_4ant 4 4 --mcs 2 --joined 80 --bytes 1400
start all_arrive after_block_ack 4 1 --mcs 2 --block-ack 80
start all_arrive after_block_ack_4ant 4 4 --mcs 4 --block-ack 80

# A strong signal with an echo nearly as strong: the carriers in the notches hold weak but good bits.
start all_arrive notches_mcs2 12 1 --mcs 2 --echo 0.97 --echo-delay 1.5 --bytes 1400 --snr 32
start all_arrive notches_mcs4 12 1 --mcs 4 --echo 0.97 --echo-delay 1.5 --bytes 1400 --snr 32

while [ -n "$(jobs -rp)" ]; do wait -n || failed=1; done
[ "$failed" = 0 ] || { echo "ERROR: packets were lost" >&2; exit 1; }
echo "OK: onboard modes"
