#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# 802.11n LDPC decoder (service/onboard/ofdm_ldpc.c) against an encoder of its own, written from other tables, and
# against the examples of the standard. Run from the repository root.
#
# The NEON code is compared with the portable code only where it can run: on an AArch64 host, or with a cross compiler
# and qemu. AARCH64_CC and QEMU_AARCH64 name them when they are not aarch64-linux-gnu-gcc and qemu-aarch64[-static].
set -euo pipefail
exec 2>&1

cd "$(dirname "$0")/.."
SRC=service/onboard/ofdm_ldpc.c
TEST=test/oipc_ldpc_test.c
WARN=(-std=gnu11 -Wall -Wextra -Werror -Iservice/onboard)
LIBS=(-lm -lpthread)
export OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

ref() { python3 test/oipc_ldpc_ref.py "$@"; }
ref selftest
ref plans "$work/plans"
ref frames "$work/frames"
ref words "$work/words" 32

cc "${WARN[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined "$SRC" "$TEST" "${LIBS[@]}" -o "$work/san"
cc "${WARN[@]}" -O3 "$SRC" "$TEST" "${LIBS[@]}" -o "$work/fast"

"$work/san" plans "$work/plans"
"$work/san" frames "$work/frames"
"$work/san" garbage 1 1200

echo "-- frame error rates in white noise, with 4-bit soft values"
# Sum-product decoding by tavildar/LDPC, read off results/wifi_ldpc_qpsk.png: 7.2e-3, 2.1e-2 and 2.3e-2. Twice that is
# less than 0.1 dB away.
"$work/fast" fer "$work/words" 8 1.75 4000 20 57
"$work/fast" fer "$work/words" 9 2.25 4000 20 168
"$work/fast" fer "$work/words" 10 2.75 4000 20 184
# aff3ct/error_rate_references, LDPC_N648_K540_hlayered_NMS_i10_Wi-Fi.txt: 7.68e-2, layered min-sum as here
"$work/fast" fer "$work/words" 3 3.80 2000 10 153

echo "-- changes that must be noticed"
sed 's/^static const int8_t k_shift/static int8_t k_shift/' "$SRC" >"$work/table.c"
if cmp -s "$SRC" "$work/table.c"; then echo "ERROR: the shift table has another name now" >&2; exit 1; fi
cc "${WARN[@]}" -O2 "-DLDPC_SOURCE=\"$work/table.c\"" "$TEST" "${LIBS[@]}" -o "$work/table"
"$work/table" mutants "$work/words"
mutant() { # sed expression, test
  sed "$1" "$SRC" >"$work/mutant.c"
  if cmp -s "$SRC" "$work/mutant.c"; then echo "ERROR: nothing to change for: $1" >&2; exit 1; fi
  cc "${WARN[@]}" -O1 "$work/mutant.c" "$TEST" "${LIBS[@]}" -o "$work/mutant"
  local rc=0
  "$work/mutant" "$2" "$work/$2" >"$work/mutant.log" || rc=$?
  # 1 is a failed comparison; a crash or a missing file would prove nothing
  [ "$rc" = 1 ] || { echo "ERROR: exit $rc with: $1" >&2; exit 1; }
  echo "noticed: $1"
}
mutant 's/10u \* punc > 3u \* parity/10u * punc > 4u * parity/' plans
mutant 's/parity - share(plan->n_punc, cw, c)/parity - plan->n_punc \/ cw/' frames

echo "-- NEON against portable"
qemu="${QEMU_AARCH64:-$(command -v qemu-aarch64-static || command -v qemu-aarch64 || true)}"
cross="${AARCH64_CC:-$(command -v aarch64-linux-gnu-gcc || true)}"
if [ "$(uname -m)" = aarch64 ]; then cross=cc; qemu=env; fi
if [ -z "$cross" ] || [ -z "$qemu" ]; then
  echo "SKIPPED: the NEON decoder was NOT tested, no AArch64 compiler or no qemu-aarch64 here"
else
  for b in neon portable; do
    def=(); [ "$b" = neon ] || def=(-DOFDM_LDPC_PORTABLE)
    $cross "${WARN[@]}" -O3 -march=armv8.2-a+dotprod+fp16 -static "${def[@]}" "$SRC" "$TEST" "${LIBS[@]}" -o "$work/$b"
    {
      $qemu "$work/$b" frames "$work/frames"
      $qemu "$work/$b" garbage 2 1200
      for code in 0 1 2 3 4 5 6 7 8 9 10 11; do
        $qemu "$work/$b" fer "$work/words" "$code" "$(cut -d' ' -f$((code + 1)) <<<"1.7 2.3 2.8 3.6 1.6 2.1 2.6 3.4 1.5 2.0 2.5 3.3")" 40 12
      done
    } >"$work/$b.log"
  done
  cmp "$work/neon.log" "$work/portable.log"
  tail -1 "$work/neon.log"
  echo "PASS NEON and portable code return the same bits and counts"
fi
echo "PASS lane-o-ldpc"
