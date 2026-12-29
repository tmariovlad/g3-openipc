#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Host ASan/UBSan tests for the onboard 10 MHz OFDM decoder (no falcon-link). Run from repo root.
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ONB="$ROOT/service/onboard"
SAN=( -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer )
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

(
  export OIPC_ONBOARD_SYNTH_HT10="$work/build/synth_ht10_mcs2.iq"
  synth "$work/build/synth_ht10_mcs2.iq" --phy ht10 --mcs 2 --snr 22 --cfo-ppm 8 --multipath 0.10 \
    --duty 0.68 --max-packets 40 --seed 42
  synth "$work/build/synth_mrc_awgn.iq" --phy ht10 --mcs 2 --snr 9 --cfo-ppm 8 --multipath 0.10 \
    --duty 0.68 --max-packets 60 --seed 48 --ant-gains 1,1,1,1 --ant-snr-off 0,0,0,0 \
    --ant-phases-deg 0,90,180,270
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

synth "$work/build/synth_ht10.iq" --phy ht10 --mcs 2 --snr 22 --cfo-ppm 8 --multipath 0.10 \
  --duty 0.68 --max-packets 140 --seed 42
synth "$work/build/synth_11a10.iq" --phy 11a10 --snr 22 --cfo-ppm -8 --multipath 0.10 \
  --duty 0.68 --max-packets 140 --seed 43
for spec in "mcs1:1:60:45" "mcs2:2:140:46" "mcs3:3:80:53" "mcs4:4:80:54"; do
  IFS=: read -r tag mcs want seed <<<"$spec"
  synth "$work/build/synth_ht10_${tag}.iq" --phy ht10 --mcs "$mcs" --snr 28 --cfo-ppm 8 \
    --multipath 0.10 --duty 0.68 --max-packets "$want" --seed "$seed"
done

for spec in "$work/build/synth_ht10.iq:140" "$work/build/synth_11a10.iq:140" \
            "$work/build/synth_ht10_mcs1.iq:60" "$work/build/synth_ht10_mcs2.iq:140" \
            "$work/build/synth_ht10_mcs3.iq:80" "$work/build/synth_ht10_mcs4.iq:80"; do
  iq="${spec%:*}"
  want="${spec##*:}"
  out=$("$work/onboard_ofdm_bench_san" "$iq" --phy auto --ant best --threads 1)
  echo "$out"
  echo "$out" | grep -q "fcs_ok=${want} " || { echo "ERROR: $iq best fcs_ok != $want" >&2; exit 1; }
  out=$("$work/onboard_ofdm_bench_san" "$iq" --phy auto --ant auto --threads 1)
  echo "$out"
  echo "$out" | grep -q "fcs_ok=${want} " || { echo "ERROR: $iq auto fcs_ok != $want" >&2; exit 1; }
done

synth "$work/build/synth_ht10_cfo.iq" --phy ht10 --mcs 2 --snr 24 --cfo-ppm -94.865 \
  --multipath 0.05 --duty 0.68 --max-packets 30 --seed 44
out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_ht10_cfo.iq" --phy auto --ant best --threads 1)
echo "$out"
echo "$out" | grep -q "fcs_ok=30 " || { echo "ERROR: CFO alias fcs_ok != 30" >&2; exit 1; }

synth "$work/build/synth_ht10_noisy.iq" --phy ht10 --mcs 2 --snr 10 --cfo-ppm 8 \
  --multipath 0.05 --duty 0.68 --max-packets 60 --seed 55
out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_ht10_noisy.iq" --phy auto --ant best --threads 1)
echo "$out"
ok=$(echo "$out" | sed -n 's/.*fcs_ok=\([0-9]*\).*/\1/p')
bad=$(echo "$out" | sed -n 's/.*fcs_bad=\([0-9]*\).*/\1/p')
if [ "${bad:-0}" -lt 1 ] || [ "${ok:-0}" -ge 60 ]; then
  echo "ERROR: noisy capture expected mixed fcs_ok/fcs_bad (ok=$ok bad=$bad)" >&2
  exit 1
fi

head -c 4096 "$work/build/synth_ht10_mcs2.iq" >"$work/build/synth_trunc.iq"
if "$work/onboard_ofdm_bench_san" "$work/build/synth_trunc.iq" --phy auto --ant best --threads 1 >/dev/null 2>&1; then
  out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_trunc.iq" --phy auto --ant best --threads 1)
  bursts=$(echo "$out" | sed -n 's/.*bursts=\([0-9]*\).*/\1/p')
  if [ "${bursts:-0}" -gt 20 ]; then
    echo "ERROR: truncated FIQ1 should not decode full burst count (bursts=$bursts)" >&2
    exit 1
  fi
else
  echo "[PASS] truncated FIQ1 rejected by bench (invalid/short capture)"
fi

cp "$work/build/synth_ht10_mcs3.iq" "$work/build/synth_corrupt.iq"
python3 - "$work/build/synth_corrupt.iq" <<'PY'
import sys
path = sys.argv[1]
hdr_size = 64
with open(path, "r+b") as f:
    f.seek(hdr_size)
    chunk = bytearray(f.read())
    for i, b in enumerate(chunk):
        chunk[i] = b ^ (0x55 ^ (i & 0xFF))
    f.seek(hdr_size)
    f.write(chunk)
PY
out=$("$work/onboard_ofdm_bench_san" "$work/build/synth_corrupt.iq" --phy auto --ant best --threads 1)
echo "$out"
cok=$(echo "$out" | sed -n 's/.*fcs_ok=\([0-9]*\).*/\1/p')
if [ "${cok:-0}" -ge 80 ]; then
  echo "ERROR: corrupt IQ should not retain perfect fcs_ok (got $cok)" >&2
  exit 1
fi

cc -std=gnu11 -Wall -Wextra -Werror "${SAN[@]}" \
  -I"$ONB" \
  -c "$ONB/transport_sparrow2_sdr.c" -o "$work/transport_sparrow2_sdr.o"

echo "lane-o-onb-port passed"