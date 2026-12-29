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
  "$ONB/ofdm_rx.c"
)

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/build"

cc -std=gnu11 -Wall -Wextra -Werror "${SAN[@]}" \
  -I"$ONB" \
  "${OFDM_SRCS[@]}" \
  "$ROOT/test/onboard/test_ofdm.c" \
  -lm -lpthread -o "$work/onboard_ofdm_tests"
synth() {
  python3 "$ROOT/tools/onboard_ofdm_forensics.py" --synth --flc - --out "$1" "${@:2}"
}
kv_get_num() {
  local text="$1" key="$2"
  python3 - "$key" "$text" <<'PY'
import re, sys
key = re.escape(sys.argv[1])
text = sys.argv[2]
m = re.findall(rf'{key}=([0-9]+)', text)
print(m[-1] if m else "")
PY
}
kv_get_tok() {
  local text="$1" key="$2"
  python3 - "$key" "$text" <<'PY'
import re, sys
key = re.escape(sys.argv[1])
text = sys.argv[2]
m = re.findall(rf'{key}=([^\s]+)', text)
print(m[-1] if m else "")
PY
}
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

(
  export OIPC_ONBOARD_SYNTH_HT10="$work/build/synth_ht10_mcs2.iq"
  synth "$work/build/synth_ht10_mcs2.iq" --phy ht10 --mcs 2 --snr 22 --cfo-ppm 8 --multipath 0.10 \
    --duty 0.68 --max-packets 40 --seed 42
  synth "$work/build/synth_mrc_awgn.iq" --phy ht10 --mcs 2 --snr 9 --cfo-ppm 8 --multipath 0.10 \
    --duty 0.68 --max-packets 60 --seed 48 --ant-gains 1,1,1,1 --ant-snr-off 0,0,0,0 \
    --ant-phases-deg 0,90,180,270
  synth "$work/build/synth_fcs_pair.iq" --frame-map "$work/build/synth_fcs_pair.map.json" \
    --phy ht10 --mcs 2 --snr 26 --cfo-ppm 8 --multipath 0.08 --duty 0.70 --max-packets 2 --seed 77
  synth "$work/build/synth_fcs_pair_bad.iq" \
    --phy ht10 --mcs 2 --snr 26 --cfo-ppm 8 --multipath 0.08 --duty 0.70 --max-packets 2 --seed 77 \
    --bad-fcs-indexes 1
  python3 - "$work/build/synth_fcs_pair.iq" "$work/build/synth_fcs_pair.map.json" \
    "$work/build/synth_fcs_pair_trunc.iq" <<'PY'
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
  export OIPC_ONBOARD_SYNTH_FCS_GOOD="$work/build/synth_fcs_pair.iq"
  export OIPC_ONBOARD_SYNTH_FCS_BAD="$work/build/synth_fcs_pair_bad.iq"
  export OIPC_ONBOARD_SYNTH_MRC="$work/build/synth_mrc_awgn.iq"
  "$work/onboard_ofdm_tests"
)

cc -std=gnu11 -Wall -Wextra -Werror "${SAN[@]}" \
  -I"$ONB" \
  "$ONB/iq_cap_safety.c" \
  "$ROOT/test/onboard/test_iq_cap.c" \
  -o "$work/onboard_iq_cap_tests"
"$work/onboard_iq_cap_tests"

cc -std=gnu11 -Wall -Wextra -Werror "${SAN[@]}" \
  -I"$ONB" \
  "${OFDM_SRCS[@]}" \
  "$ONB/ofdm_bench_main.c" \
  -lm -lpthread -o "$work/onboard_ofdm_bench_san"

cc -std=gnu11 -Wall -Wextra -Werror "${SAN[@]}" \
  -I"$ONB" \
  "${OFDM_SRCS[@]}" \
  "$ONB/iq_cap_safety.c" \
  "$ONB/transport_sparrow2_sdr.c" \
  "$ROOT/test/onboard/test_transport_sparrow2.c" \
  -lm -lpthread -o "$work/onboard_transport_sparrow2_tests"

synth "$work/build/synth_ht10.iq" --phy ht10 --mcs 2 --snr 22 --cfo-ppm 8 --multipath 0.10 \
  --duty 0.68 --max-packets 140 --seed 42
synth "$work/build/synth_11a10.iq" --phy 11a10 --snr 22 --cfo-ppm -8 --multipath 0.10 \
  --duty 0.68 --max-packets 140 --seed 43
for spec in "mcs1:1:60:45" "mcs2:2:140:46" "mcs3:3:80:53" "mcs4:4:80:54"; do
  IFS=: read -r tag mcs want seed <<<"$spec"
  extra=()
  [ "$tag" = "mcs3" ] && extra+=( --frame-map "$work/build/synth_ht10_mcs3.map.json" )
  synth "$work/build/synth_ht10_${tag}.iq" "${extra[@]}" --phy ht10 --mcs "$mcs" --snr 28 --cfo-ppm 8 \
    --multipath 0.10 --duty 0.68 --max-packets "$want" --seed "$seed"
done

for spec in \
  "$work/build/synth_ht10.iq:140:ht:2" \
  "$work/build/synth_11a10.iq:140:11a:0" \
  "$work/build/synth_ht10_mcs1.iq:60:ht:1" \
  "$work/build/synth_ht10_mcs2.iq:140:ht:2" \
  "$work/build/synth_ht10_mcs3.iq:80:ht:3" \
  "$work/build/synth_ht10_mcs4.iq:80:ht:4"; do
  IFS=: read -r iq want phy mode <<<"$spec"
  want_bytes=$((want * 1308))
  out=$("$work/onboard_ofdm_bench_san" "$iq" --phy auto --ant best --threads 1)
  echo "$out"
  check_delivery_output "$out" "$want" "$want_bytes" "$iq best"
  if [ "$phy" = "ht" ]; then
    check_ht_meta "$out" "$want" "$mode" "$iq best"
  else
    check_11a_meta "$out" "$want" "$iq best"
  fi
  ant_mask="$(kv_get_tok "$out" "ant_mask")"
  require_eq "$ant_mask" "0x04" "$iq best antenna mask"

  out=$("$work/onboard_ofdm_bench_san" "$iq" --phy auto --ant auto --threads 1)
  echo "$out"
  check_delivery_output "$out" "$want" "$want_bytes" "$iq auto"
done

synth "$work/build/synth_ht10_cfo.iq" --phy ht10 --mcs 2 --snr 24 --cfo-ppm -94.865 \
  --multipath 0.05 --duty 0.68 --max-packets 30 --seed 44
out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_ht10_cfo.iq" --phy auto --ant best --threads 1)
echo "$out"
check_delivery_output "$out" "30" "$((30 * 1308))" "cfo capture"
check_ht_meta "$out" "30" "2" "cfo capture"

synth "$work/build/synth_ht10_noisy.iq" --phy ht10 --mcs 2 --snr 10 --cfo-ppm 8 \
  --multipath 0.05 --duty 0.68 --max-packets 60 --seed 55
out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_ht10_noisy.iq" --phy auto --ant best --threads 1)
echo "$out"
ok="$(kv_get_num "$out" "fcs_ok")"
bad="$(kv_get_num "$out" "fcs_bad")"
deliv="$(kv_get_num "$out" "mpdu_delivered")"
require_eq "$deliv" "$ok" "noisy capture mpdu_delivered"
payload_bad="$(kv_get_num "$out" "payload_bad")"
require_eq "${payload_bad:-0}" "0" "noisy capture payload bytes mismatch"
if [ "${bad:-0}" -lt 1 ] || [ "${ok:-0}" -ge 60 ] || [ "${ok:-0}" -le 0 ]; then
  echo "ERROR: noisy capture expected mixed fcs_ok/fcs_bad (ok=$ok bad=$bad)" >&2
  exit 1
fi

out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_fcs_pair_bad.iq" --phy auto --ant best --threads 1)
echo "$out"
check_delivery_output "$out" "1" "$((1 * 1308))" "selected-frame fcs corruption"
bad_pair_fcs_bad="$(kv_get_num "$out" "fcs_bad")"
require_ge "${bad_pair_fcs_bad:-0}" 1 "selected-frame fcs corruption fcs_bad"

out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_fcs_pair_trunc.iq" --phy auto --ant best --threads 1)
echo "$out"
check_delivery_output "$out" "1" "$((1 * 1308))" "mid-frame truncation"

bad_fcs_list="$(python3 - "$work/build/synth_ht10_mcs3.map.json" <<'PY'
import json
import sys

map_path = sys.argv[1]
with open(map_path, "r", encoding="utf-8") as f:
    meta = json.load(f)
frames = meta["frames"]
selected = [i for i in range(len(frames)) if i % 5 == 2]
print(",".join(str(i) for i in selected))
PY
)"
corrupt_expect="$(python3 - "$work/build/synth_ht10_mcs3.map.json" <<'PY'
import json
import sys
with open(sys.argv[1], "r", encoding="utf-8") as f:
    meta = json.load(f)
frames = meta["frames"]
selected = [i for i in range(len(frames)) if i % 5 == 2]
print(len(frames) - len(selected))
PY
)"
synth "$work/build/synth_ht10_mcs3_selected_corrupt.iq" \
  --phy ht10 --mcs 3 --snr 28 --cfo-ppm 8 --multipath 0.10 --duty 0.68 --max-packets 80 --seed 53 \
  --bad-fcs-indexes "$bad_fcs_list"
out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_ht10_mcs3_selected_corrupt.iq" --phy auto --ant best --threads 1)
echo "$out"
cok="$(kv_get_num "$out" "fcs_ok")"
cbad="$(kv_get_num "$out" "fcs_bad")"
cdeliv="$(kv_get_num "$out" "mpdu_delivered")"
require_eq "$cok" "$corrupt_expect" "selected-frame corruption preserved good frames"
require_eq "$cdeliv" "$corrupt_expect" "selected-frame corruption delivered good frames"
require_ge "${cbad:-0}" 1 "selected-frame corruption should produce bad FCS"
cpayload_bad="$(kv_get_num "$out" "payload_bad")"
require_eq "${cpayload_bad:-0}" "0" "selected-frame corruption payload bytes mismatch"

OIPC_ONBOARD_TRANSPORT_IQ="$work/build/synth_ht10_mcs2.iq" \
  "$work/onboard_transport_sparrow2_tests"

echo "lane-o-onb-port passed"