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
  -I"$ONB" "$ONB"/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx,bench_main}.c -lm -lpthread -o "$work/bench"

cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -I"$ONB" "$ROOT/test/oipc_onboard_burst_test.c" "$ONB"/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx}.c \
  -Wl,--wrap=ofdm_resample_1536_to_1000 -Wl,--wrap=ofdm_viterbi_decode_r12_ex -Wl,--wrap=ofdm_viterbi_decode_r34_ex \
  -Wl,--wrap=ofdm_sync_and_demod -lm -lpthread -o "$work/burst_test"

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

# A whole burst given at once. want: a counter in the output. max_ratio: the work may be at most so many percent of a burst of the same length with one frame.
burst() { python3 "$ROOT/test/onboard_ht_modes.py" "$work/$1.iq" "${@:2}"; "$work/burst_test" "$work/$1.iq" "${TIER:-0}"; rm -f "$work/$1.iq"; }
burst_cost() {
  local name="$1" max_ratio="$2" want="$3" few one; shift 3
  few="$(burst "$name" --mcs 2 --bytes 30 --packets 100 --joined 20 "$@")"
  one="$(burst "${name}_one" --mcs 0 --bytes 4053 --packets 1 "$@")"
  if [[ "$few" == *" $want "* && "$one" == *" ${want%%=*}=1 "* ]] && [ $((100 * $(value "$few" cost_k))) -le $((max_ratio * $(value "$one" cost_k))) ]; then
    echo "$name: $few; one frame: cost_k=$(value "$one" cost_k)"
  else
    echo "ERROR: $name: $few; one frame: $one"
    return 1
  fi
}
burst_order() {
  local out
  out="$(burst order --mcs 2 --packets 5 --joined 80)"
  [[ "$out" == *"frames=5 in_order=1 bad=0 tier_asked=4 "* ]] || { echo "ERROR: order: $out"; return 1; }
  # An L-SIG that ends too early must not make the rest of an HT frame look like more frames.
  out="$(burst order_l_sig --mcs 2 --bytes 1400 --packets 1 --l-sig-length 60)"
  [[ "$out" == *"frames=1 in_order=1 bad=0 tier_asked=0 "* && "$(value "$out" cost_k)" -lt 1700 ]] || { echo "ERROR: order_l_sig: $out"; return 1; }
  # A queue that has grown since the burst began: the frames that follow the first get no second try.
  out="$(TIER=2 burst order_loaded --mcs 2 --packets 5 --joined 80 --antennas 4 --bad-fcs --snr 14)"
  [[ "$out" == *"bad=5 tier_asked=4 mrc=1 "* ]] || { echo "ERROR: order_loaded: $out"; return 1; }
  # Without a second antenna too: only the first two that stay bad are decoded again with a better channel.
  out="$(burst order_bad --mcs 2 --packets 5 --joined 80 --bad-fcs)"
  [[ "$out" == *"bad=5 tier_asked=4 mrc=0 hdd=2 "* ]] || { echo "ERROR: order_bad: $out"; return 1; }
  # The first look at a sender whose carrier is far off is done twice, and so is the better channel. Both count.
  out="$(burst order_cfo --mcs 2 --packets 1 --bad-fcs --cfo 200000)"
  [[ "$out" == *"bad=1 tier_asked=0 mrc=0 hdd=2 "* ]] || { echo "ERROR: order_cfo: $out"; return 1; }
  echo "burst_order: $out"
}

# The carrier may be 250 kHz off at 10 MHz and 500 at 20 MHz, and is reported as what it is.
offset() { # width, Hz
  local out got
  out="$(burst "offset$1$2" --mcs 2 --packets 1 --width "$1" --cfo "$2")"
  got="$(grep -oE 'cfo_hz=-?[0-9]+' <<<"$out" | cut -d= -f2)"
  [[ "$out" == *"frames=1 "* ]] && [ "$((got - $2))" -lt 1500 ] && [ "$(($2 - got))" -lt 1500 ] || { echo "ERROR: offset: $* $out"; return 1; }
  echo "offset: $1 MHz, $2 Hz, found $got"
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
NEED=mrc_ok start all_arrive stbc_rescued_mcs3 8 4 --stbc --mcs 3 --snr 8
NEED=mrc_ok start all_arrive stbc_rescued_mcs4 8 4 --stbc --mcs 4 --snr 11

# MCS 0: ten milliseconds of BPSK for the largest packet
start all_arrive mcs0 4 1 --mcs 0 --echo 0.5
start all_arrive mcs0_4ant 4 4 --mcs 0 --echo 0.5
start all_arrive mcs0_long_fast 2 1 --mcs 0 --bytes 4053 --ppm 40
start all_arrive mcs0_long_slow 2 1 --mcs 0 --bytes 4053 --ppm -40
start all_arrive mcs0_stbc 4 1 --mcs 0 --stbc --echo 0.5
start all_arrive mcs0_stbc_4ant 4 4 --mcs 0 --stbc --echo 0.5

# LDPC: no interleaver, no tail, and a symbol count of its own. 4053 bytes with STBC is what a stock air unit sends.
for mcs in 0 1 2 3 4; do
  NEED=ht_ldpc start all_arrive "ldpc_mcs$mcs" 4 1 --ldpc --mcs "$mcs" --echo 0.5
  NEED=ht_ldpc start all_arrive "ldpc_stbc_mcs$mcs" 2 1 --ldpc --stbc --mcs "$mcs" --bytes 4053 --echo 0.5
  NEED=ht_ldpc start all_arrive "ldpc_4ant_mcs$mcs" 4 4 --ldpc --mcs "$mcs" --echo 0.5
done
# Each length fills its last symbols in another way: shortened, punctured, repeated, one symbol more
for bytes in 30 61 100 333 1021 1468; do
  NEED=ht_ldpc start all_arrive "ldpc_$bytes" 3 1 --ldpc --mcs 1 --bytes "$bytes"
  NEED=ht_ldpc start all_arrive "ldpc_stbc_$bytes" 3 4 --ldpc --stbc --mcs 4 --bytes "$bytes"
done
NEED=ht_ldpc start all_arrive ldpc_joined 4 1 --ldpc --mcs 2 --joined 80
# Too weak for one antenna
NEED=mrc_ok start all_arrive ldpc_rescued 8 4 --ldpc --mcs 3 --snr 6 --echo 0.5
# A word with many weak bits takes more iterations than the others
NEED=ht_ldpc start all_arrive ldpc_slow_word 4 1 --ldpc --stbc --mcs 1 --snr 5 --echo 0.5 --bytes 1468 --seed 29

# Short guard interval: data symbols of 72 samples. The clocks still drift apart over a long frame.
for mcs in 0 1 2 3 4; do
  NEED=ht_sgi start all_arrive "sgi_mcs$mcs" 4 1 --sgi --mcs "$mcs" --echo 0.5
  NEED=ht_sgi start all_arrive "sgi_4ant_mcs$mcs" 4 4 --sgi --mcs "$mcs" --echo 0.5
  NEED=ht_sgi start all_arrive "sgi_stbc_mcs$mcs" 4 1 --sgi --stbc --mcs "$mcs" --echo 0.5
  NEED=ht_sgi start all_arrive "sgi_ldpc_stbc_mcs$mcs" 3 4 --sgi --stbc --ldpc --mcs "$mcs" --echo 0.5
done
NEED=ht_sgi start all_arrive sgi_long_fast 2 1 --sgi --mcs 1 --bytes 4053 --ppm 40
NEED=ht_sgi start all_arrive sgi_long_slow 2 1 --sgi --stbc --mcs 1 --bytes 4053 --ppm -40
NEED=ht_sgi start all_arrive sgi_joined 4 1 --sgi --mcs 2 --joined 80
NEED=mrc_ok start all_arrive sgi_rescued 8 4 --sgi --mcs 3 --snr 7.5

# What one real unit sends with the settings -B 20 -M 7 -S 1 -L 1
NEED=ht_ldpc start all_arrive unit_mcs7 4 1 --stbc --ldpc --mcs 7 --bytes 2468 --echo 0.3 --snr 34
NEED=ht_ldpc start all_arrive unit_mcs7_4ant 4 4 --stbc --ldpc --mcs 7 --bytes 2468 --echo 0.3 --snr 34

# 64-QAM: MCS 5 to 7, at rates 2/3, 3/4 and 5/6
for mcs in 5 6 7; do
  start all_arrive "qam64_mcs$mcs" 4 1 --mcs "$mcs" --echo 0.3 --snr 34
  start all_arrive "qam64_sgi_mcs$mcs" 4 1 --sgi --mcs "$mcs" --echo 0.3 --snr 34
  start all_arrive "qam64_stbc_mcs$mcs" 4 1 --stbc --mcs "$mcs" --echo 0.3 --snr 34
  start all_arrive "qam64_ldpc_mcs$mcs" 4 1 --ldpc --mcs "$mcs" --echo 0.3 --snr 34
  start all_arrive "qam64_4ant_mcs$mcs" 4 4 --mcs "$mcs" --echo 0.3 --snr 34
  start all_arrive "qam64_all_mcs$mcs" 4 4 --stbc --sgi --ldpc --mcs "$mcs" --echo 0.3 --snr 34
  start all_arrive "qam64_long_mcs$mcs" 2 1 --mcs "$mcs" --bytes 4053 --ppm 40 --snr 34
  start all_arrive "qam64_short_mcs$mcs" 12 1 --mcs "$mcs" --bytes 30 --snr 34
done
# Too weak for one antenna, although the others would call this a clean signal
NEED=mrc_ok start all_arrive qam64_rescued_mcs5 8 4 --mcs 5 --snr 14 --bytes 1400 --echo 0.97 --echo-delay 1.5
NEED=mrc_ok start all_arrive qam64_rescued_mcs7 8 4 --mcs 7 --snr 19 --bytes 1400 --echo 0.97 --echo-delay 1.5

# Too little silence for the squelch to end the burst: 4 us at 20 MHz. A frame of another station may come first.
start all_arrive joined 4 1 --mcs 2 --joined 80
start all_arrive joined_4ant 4 4 --mcs 2 --joined 80 --bytes 1400
# About where the squelch ends a burst, the next one begins with the end of a frame, which must not pass for a preamble.
start all_arrive joined_100 5 1 --mcs 2 --joined 100
start all_arrive joined_120 5 1 --mcs 2 --joined 120 --seed 22
# One data symbol: no packet of wfb-ng is so short, but what is not read ends the search in its burst.
start all_arrive one_symbol 4 1 --mcs 7 --bytes 29 --joined 80 --snr 34
start all_arrive after_block_ack 4 1 --mcs 2 --block-ack 80
start all_arrive after_block_ack_4ant 4 4 --mcs 4 --block-ack 80

# Signals not much stronger than the noise: the squelch has to see them begin, and must not see them end too early.
start all_arrive weak_mcs0 8 1 --mcs 0 --snr 7 --level 5
start all_arrive weak_mcs0_4ant 8 4 --mcs 0 --snr 5 --level 14
start all_arrive weak_mcs1_4ant 8 4 --mcs 1 --snr 5 --level 14
# At a low gain a signal well above the receiver's noise is still only a step or two of the samples.
start all_arrive low_level_mcs1 8 1 --mcs 1 --snr 12 --level 2
start all_arrive low_level_mcs2 8 1 --mcs 2 --snr 14 --level 3
start all_arrive low_level_4ant 8 4 --mcs 1 --snr 9 --level 2
# Noise louder than any signal elsewhere: after a while it has to count as noise all the same.
start all_arrive loud_noise 4 1 --mcs 1 --snr 8 --level 60 --lead 500000
# The two chains cancel each other on some carriers of the header, a pilot among them.
start all_arrive header_notches 48 1 --mcs 0 --stbc --bytes 100 --snr 5 --level 20

# A station on the next channel is on the air when a frame begins. It must not take the place of our frame's preamble.
start all_arrive neighbour_weak 8 1 --mcs 2 --neighbour -8
start all_arrive neighbour_mcs2 8 1 --mcs 2 --neighbour 3 --level 20
start all_arrive neighbour_mcs4 8 1 --mcs 4 --stbc --ldpc --neighbour 0 --level 20

# The phase of a real radio does not follow a straight line.
start all_arrive wander_mcs4 8 1 --mcs 4 --snr 20 --wander 0.3
start all_arrive wander_mcs7 8 1 --mcs 7 --snr 28 --wander 0.3
start all_arrive wander_mcs4_4ant 8 4 --mcs 4 --snr 14 --wander 0.3
start all_arrive wander_mcs5_stbc 8 1 --mcs 5 --stbc --ldpc --snr 24 --wander 0.3
# A sender with two chains gives one training symbol to learn the channel from.
start all_arrive two_chains 24 1 --mcs 3 --chains 2 --snr 11.7
start all_arrive two_chains_ldpc 24 1 --mcs 4 --stbc --ldpc --snr 12

# Two symbols of 16-QAM: the preamble must not decide what the amplifier does.
start all_arrive short_mcs4 24 1 --mcs 4 --bytes 30

# A strong signal with an echo nearly as strong: the carriers in the notches hold weak but good bits.
start all_arrive notches_mcs2 12 1 --mcs 2 --echo 0.97 --echo-delay 1.5 --bytes 1400 --snr 32
start all_arrive notches_mcs4 12 1 --mcs 4 --echo 0.97 --echo-delay 1.5 --bytes 1400 --snr 32

# Anyone can send many short frames, or headers with a good check and nothing behind them, in one burst.
start burst_order
for hz in 40000 -250000; do start offset 10 "$hz"; start offset 20 "$((2 * hz))"; done
start burst_cost flood 150 frames=8
start burst_cost flood_bad 150 bad=8 --bad-fcs
start burst_cost flood_bad_4ant 150 "bad=8 tier_asked=7 mrc=2" --bad-fcs --antennas 4 --snr 14

while [ -n "$(jobs -rp)" ]; do wait -n || failed=1; done
[ "$failed" = 0 ] || { echo "ERROR: packets were lost" >&2; exit 1; }
echo "OK: onboard modes"
