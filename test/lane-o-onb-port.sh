#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Host ASan/UBSan tests for the onboard 10 MHz OFDM decoder (no falcon-link). Run from repo root.
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ONB="$ROOT/service/onboard"
SAN=( -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer )
OFDM_SRCS=(
  "$ONB/ofdm_tables.c"
  "$ONB/ofdm_squelch.c"
  "$ONB/ofdm_resample.c"
  "$ONB/ofdm_fft_eq.c"
  "$ONB/ofdm_viterbi.c"
  "$ONB/ofdm_ldpc.c"
  "$ONB/ofdm_rx.c"
)

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/build"

# Captures are made side by side; `need` waits for one and stops the lane if its generator failed.
export OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1
declare -A made_by
synth() {
  python3 "$ROOT/tools/onboard_ofdm_forensics.py" --synth --flc - --out "$work/build/$1" "${@:2}" >"$work/build/$1.log" &
  made_by[$1]=$!
}
need() {
  local f
  for f in "$@"; do
    wait "${made_by[$f]}" || { echo "ERROR: the generator of $f failed" >&2; cat "$work/build/$f.log"; exit 1; }
  done
}
kv_get_num() { { grep -oE "$2=[0-9]+" <<<"$1" || true; } | tail -n 1 | cut -d= -f2; }
kv_get_tok() { { grep -oE "$2=[^[:space:]]+" <<<"$1" || true; } | tail -n 1 | cut -d= -f2; }
require_eq() {
  local got="$1" want="$2" msg="$3"
  [ "$got" = "$want" ] || { echo "ERROR: $msg (got=$got want=$want)" >&2; exit 1; }
}
require_ge() {
  local got="${1:-0}" want="$2" msg="$3"
  [ "$got" -ge "$want" ] || { echo "ERROR: $msg (got=$got want>=$want)" >&2; exit 1; }
}
require_gt_zero() {
  local got="${1:-0}" msg="$2"
  [ "$got" -gt 0 ] || { echo "ERROR: $msg (got=$got)" >&2; exit 1; }
}
check_delivery_output() {
  local out="$1" want="$2" want_bytes="$3" label="$4"
  local fcs_ok delivered bytes meta_missing snr_min payload_bad
  fcs_ok="$(kv_get_num "$out" "fcs_ok")"
  delivered="$(kv_get_num "$out" "mpdu_delivered")"
  bytes="$(kv_get_num "$out" "bytes")"
  meta_missing="$(kv_get_num "$out" "meta_missing")"
  payload_bad="$(kv_get_num "$out" "payload_bad")"
  snr_min="$(kv_get_num "$out" "snr_min_x10")"
  require_eq "$fcs_ok" "$want" "$label fcs_ok"
  require_eq "$delivered" "$want" "$label mpdu_delivered"
  require_eq "$bytes" "$want_bytes" "$label delivered bytes"
  require_eq "${meta_missing:-0}" "0" "$label metadata callback missing"
  require_eq "${payload_bad:-0}" "0" "$label payload bytes mismatch"
  require_gt_zero "${snr_min:-0}" "$label snr_min_x10 should be non-zero"
}
check_ht_meta() {
  local out="$1" want="$2" mcs="$3" label="$4"
  local ht a11 m1 m2 m3 m4
  ht="$(kv_get_num "$out" "ht10_meta")"
  a11="$(kv_get_num "$out" "11a10_meta")"
  m1="$(kv_get_num "$out" "mcs1_meta")"
  m2="$(kv_get_num "$out" "mcs2_meta")"
  m3="$(kv_get_num "$out" "mcs3_meta")"
  m4="$(kv_get_num "$out" "mcs4_meta")"
  require_eq "$ht" "$want" "$label ht10 metadata count"
  require_eq "${a11:-0}" "0" "$label unexpected 11a metadata"
  require_eq "${m1:-0}" "$([ "$mcs" = 1 ] && echo "$want" || echo 0)" "$label mcs1 metadata"
  require_eq "${m2:-0}" "$([ "$mcs" = 2 ] && echo "$want" || echo 0)" "$label mcs2 metadata"
  require_eq "${m3:-0}" "$([ "$mcs" = 3 ] && echo "$want" || echo 0)" "$label mcs3 metadata"
  require_eq "${m4:-0}" "$([ "$mcs" = 4 ] && echo "$want" || echo 0)" "$label mcs4 metadata"
}
check_11a_meta() {
  local out="$1" want="$2" label="$3"
  local a11 ht rate
  a11="$(kv_get_num "$out" "11a10_meta")"
  ht="$(kv_get_num "$out" "ht10_meta")"
  rate="$(kv_get_num "$out" "rate_0e_meta")"
  require_eq "$a11" "$want" "$label 11a metadata count"
  require_eq "${ht:-0}" "0" "$label unexpected ht metadata"
  require_eq "$rate" "$want" "$label rate_0e metadata"
}

COMMON=( --cfo-ppm 8 --multipath 0.10 --duty 0.68 )
PAIR=( --phy ht10 --mcs 2 --snr 26 --cfo-ppm 8 --multipath 0.08 --duty 0.70 --max-packets 2 --seed 77 )
synth unit_ht10.iq --phy ht10 --mcs 2 --snr 22 "${COMMON[@]}" --max-packets 40 --seed 42
# Weak enough that some packets need the last retry even with two antennas combined
synth unit_mrc.iq --phy ht10 --mcs 2 --snr 6.5 "${COMMON[@]}" --max-packets 60 --seed 48 \
  --ant-gains 1,1,1,1 --ant-snr-off 0,0,0,0 --ant-phases-deg 0,90,180,270
synth pair.iq "${PAIR[@]}" --frame-map "$work/build/pair.map.json"
synth pair_bad.iq "${PAIR[@]}" --bad-fcs-indexes 1
synth ht10.iq --phy ht10 --mcs 2 --snr 22 "${COMMON[@]}" --max-packets 140 --seed 42
synth 11a10.iq --phy 11a10 --snr 22 --cfo-ppm -8 --multipath 0.10 --duty 0.68 --max-packets 140 --seed 43
synth mcs1.iq --phy ht10 --mcs 1 --snr 28 "${COMMON[@]}" --max-packets 60 --seed 45
synth mcs2.iq --phy ht10 --mcs 2 --snr 28 "${COMMON[@]}" --max-packets 140 --seed 46
synth mcs3.iq --phy ht10 --mcs 3 --snr 28 "${COMMON[@]}" --max-packets 80 --seed 53
synth mcs4.iq --phy ht10 --mcs 4 --snr 28 "${COMMON[@]}" --max-packets 80 --seed 54
synth mcs3_corrupt.iq --phy ht10 --mcs 3 --snr 28 "${COMMON[@]}" --max-packets 80 --seed 53 \
  --bad-fcs-indexes "$(seq -s, 2 5 79)"
synth cfo.iq --phy ht10 --mcs 2 --snr 24 --cfo-ppm -94.865 --multipath 0.05 --duty 0.68 --max-packets 30 --seed 44
synth noisy.iq --phy ht10 --mcs 2 --snr 10 --cfo-ppm 8 --multipath 0.05 --duty 0.68 --max-packets 60 --seed 55
for flag in wide streams aggregate; do
  synth "flag_$flag.iq" --phy ht10 --mcs 2 --snr 26 --cfo-ppm 8 --multipath 0.08 --duty 0.70 \
    --max-packets 12 --seed 61 --ht-flags "$flag"
done
synth flag_few.iq --phy ht10 --mcs 2 --snr 26 --cfo-ppm 8 --multipath 0.08 --duty 0.70 \
  --max-packets 4 --seed 61 --ht-flags wide

build() {
  local out="$1"; shift
  cc -std=gnu11 -Wall -Wextra -Werror "${SAN[@]}" -I"$ONB" "$@" -lm -lpthread -o "$work/$out"
}
build onboard_iq_cap_tests "$ONB/iq_cap_safety.c" "$ROOT/test/onboard/test_iq_cap.c" & b1=$!
build onboard_ofdm_bench_san "${OFDM_SRCS[@]}" "$ONB/ofdm_bench_main.c" & b2=$!
build onboard_transport_sparrow2_tests "${OFDM_SRCS[@]}" "$ONB/iq_cap_safety.c" \
  "$ONB/transport_sparrow2_sdr.c" "$ROOT/test/onboard/test_transport_sparrow2.c" & b3=$!
build onboard_ofdm_tests "${OFDM_SRCS[@]}" "$ROOT/test/onboard/test_ofdm.c" & b4=$!
build onboard_transport_tests "${OFDM_SRCS[@]}" "$ONB/iq_cap_safety.c" "$ROOT/test/oipc_onboard_transport_test.c" & b5=$!
build onboard_ring_test "${OFDM_SRCS[@]}" "$ONB/iq_cap_safety.c" "$ROOT/test/oipc_onboard_ring_test.c" & b6=$!
wait $b1; wait $b2; wait $b3; wait $b4; wait $b5; wait $b6
"$work/onboard_ring_test"

need pair.iq
python3 - "$work/build/pair.iq" "$work/build/pair.map.json" "$work/build/pair_trunc.iq" <<'PY'
import json
import sys

good_path, map_path, trunc_path = sys.argv[1:]
with open(map_path, "r", encoding="utf-8") as f:
    meta = json.load(f)
frames = meta["frames"]
if len(frames) < 2:
    raise SystemExit("need at least 2 frames for fcs/trunc tests")
bps = int(meta["bytes_per_sample"])
second = frames[1]
with open(good_path, "rb") as f:
    base = bytearray(f.read())

cut = min(second["end_byte"] - bps, second["start_byte"] + bps * 1500)
if cut <= second["start_byte"]:
    cut = (second["start_byte"] + second["end_byte"]) // 2
with open(trunc_path, "wb") as f:
    f.write(base[:cut])
PY

# These two watch the time they take, so they run before the decoders load the machine.
need unit_ht10.iq unit_mrc.iq pair_bad.iq mcs1.iq mcs2.iq mcs3.iq mcs4.iq ht10.iq 11a10.iq mcs3_corrupt.iq \
  cfo.iq noisy.iq flag_wide.iq flag_streams.iq flag_aggregate.iq flag_few.iq
"$work/onboard_iq_cap_tests"
"$work/onboard_transport_tests"
OIPC_ONBOARD_SYNTH_HT10="$work/build/unit_ht10.iq" OIPC_ONBOARD_SYNTH_MRC="$work/build/unit_mrc.iq" \
  OIPC_ONBOARD_SYNTH_FCS_GOOD="$work/build/pair.iq" OIPC_ONBOARD_SYNTH_FCS_BAD="$work/build/pair_bad.iq" \
  "$work/onboard_ofdm_tests"
OIPC_ONBOARD_TRANSPORT_IQ="$work/build/mcs2.iq" "$work/onboard_transport_sparrow2_tests"
said_of() { # file, how the message goes on
  local said
  said="$(OIPC_ONBOARD_TRANSPORT_NONE=1 OIPC_ONBOARD_TRANSPORT_IQ="$work/build/$1" \
    "$work/onboard_transport_sparrow2_tests" 2>&1)" || { echo "$said" >&2; return 1; }
  grep -c "a station on this channel transmits $2" <<<"$said" || true
}
n="$(said_of flag_wide.iq "in a 40 MHz channel")"; require_eq "$n" 1 "40 MHz named once in the log"
n="$(said_of flag_streams.iq "two streams")"; require_eq "$n" 1 "two streams named once in the log"
n="$(said_of flag_aggregate.iq "aggregates")"; require_eq "$n" 1 "aggregates named once in the log"
n="$(said_of flag_few.iq "")"; require_eq "$n" 0 "a few frames are no reason to name a setting"

decode() { "$work/onboard_ofdm_bench_san" "$work/build/$1" --phy auto --ant "$2" --threads 1; }

case_modes() { # file, frames, ht or 11a, MCS, antenna choice
  local iq="$1" want="$2" phy="$3" mode="$4" ant="$5" out
  out="$(decode "$iq" "$ant")"
  echo "$out"
  check_delivery_output "$out" "$want" "$((want * 1308))" "$iq $ant"
  [ "$ant" = best ] || return 0
  if [ "$phy" = "ht" ]; then
    check_ht_meta "$out" "$want" "$mode" "$iq best"
  else
    check_11a_meta "$out" "$want" "$iq best"
  fi
  require_eq "$(kv_get_tok "$out" "ant_mask")" "0x04" "$iq best antenna mask"
}

case_cfo() {
  local out
  out="$(decode cfo.iq best)"
  echo "$out"
  check_delivery_output "$out" "30" "$((30 * 1308))" "cfo capture"
  check_ht_meta "$out" "30" "2" "cfo capture"
}

case_noisy() {
  local out ok bad payload_bad
  out="$(decode noisy.iq best)"
  echo "$out"
  ok="$(kv_get_num "$out" "fcs_ok")"
  bad="$(kv_get_num "$out" "fcs_bad")"
  require_eq "$(kv_get_num "$out" "mpdu_delivered")" "$ok" "noisy capture mpdu_delivered"
  payload_bad="$(kv_get_num "$out" "payload_bad")"
  require_eq "${payload_bad:-0}" "0" "noisy capture payload bytes mismatch"
  if [ "${bad:-0}" -lt 1 ] || [ "${ok:-0}" -ge 60 ] || [ "${ok:-0}" -le 0 ]; then
    echo "ERROR: noisy capture expected mixed fcs_ok/fcs_bad (ok=$ok bad=$bad)" >&2
    exit 1
  fi
}

# Announced in HT-SIG, so refused and counted by name instead of ending as bad checksums.
case_flag() {
  local flag="$1" out other n
  out="$(decode "flag_$flag.iq" best)"
  echo "$out"
  for other in wide streams aggregate ldpc stbc sgi; do
    n="$(kv_get_num "$out" "ht_$other")"
    if [ "$other" = "$flag" ]; then
      require_eq "$n" 12 "$flag frames counted"
    else
      require_eq "$n" 0 "$other in $flag frames"
    fi
  done
  require_eq "$(kv_get_num "$out" "mpdu_delivered")" 0 "$flag frames delivered"
  require_eq "$(kv_get_num "$out" "fcs_bad")" 0 "$flag frames with a bad checksum"
}

case_pair_bad() {
  local out bad
  out="$(decode pair_bad.iq best)"
  echo "$out"
  check_delivery_output "$out" "1" "$((1 * 1308))" "selected-frame fcs corruption"
  bad="$(kv_get_num "$out" "fcs_bad")"
  require_ge "${bad:-0}" 1 "selected-frame fcs corruption fcs_bad"
}

case_pair_trunc() {
  local out
  out="$(decode pair_trunc.iq best)"
  echo "$out"
  check_delivery_output "$out" "1" "$((1 * 1308))" "mid-frame truncation"
}

# Every fifth of the 80 frames is damaged, 16 in all.
case_mcs3_corrupt() {
  local out bad payload_bad
  out="$(decode mcs3_corrupt.iq best)"
  echo "$out"
  require_eq "$(kv_get_num "$out" "fcs_ok")" 64 "selected-frame corruption preserved good frames"
  require_eq "$(kv_get_num "$out" "mpdu_delivered")" 64 "selected-frame corruption delivered good frames"
  bad="$(kv_get_num "$out" "fcs_bad")"
  require_ge "${bad:-0}" 1 "selected-frame corruption should produce bad FCS"
  payload_bad="$(kv_get_num "$out" "payload_bad")"
  require_eq "${payload_bad:-0}" "0" "selected-frame corruption payload bytes mismatch"
}

case_pid=()
case_log=()
start() {
  local log="$work/case_${#case_pid[@]}.log"
  ( "$@" ) >"$log" 2>&1 &
  case_pid+=($!)
  case_log+=("$log")
}
for ant in best auto; do
  start case_modes ht10.iq 140 ht 2 "$ant"
  start case_modes 11a10.iq 140 11a 0 "$ant"
  start case_modes mcs1.iq 60 ht 1 "$ant"
  start case_modes mcs2.iq 140 ht 2 "$ant"
  start case_modes mcs3.iq 80 ht 3 "$ant"
  start case_modes mcs4.iq 80 ht 4 "$ant"
done
start case_cfo
start case_noisy
for flag in wide streams aggregate; do start case_flag "$flag"; done
start case_pair_bad
start case_pair_trunc
start case_mcs3_corrupt

failed=0
for i in "${!case_pid[@]}"; do
  wait "${case_pid[$i]}" || failed=1
  cat "${case_log[$i]}"
done
[ "$failed" = 0 ] || exit 1

echo "lane-o-onb-port passed"
