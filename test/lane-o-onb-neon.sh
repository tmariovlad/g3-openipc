#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# The onboard decoder's NEON code against its portable code. Run from repo root.
#
# NEON runs on an AArch64 host, or with a cross compiler and qemu. AARCH64_CC and QEMU_AARCH64 name them when they are not
# aarch64-linux-gnu-gcc and qemu-aarch64[-static].
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
ONB=service/onboard
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
export OPENBLAS_NUM_THREADS=1
WARN=(-std=gnu11 -Wall -Wextra -Werror "-I$ONB")

# The test includes squelch and fft_eq to reach what is static in them.
build() { # compiler, output directory, flags
  local cc="$1" dir="$2"; shift 2
  mkdir -p "$dir"
  $cc "${WARN[@]}" "$@" test/oipc_onboard_neon_test.c "$ONB"/ofdm_{tables,resample,viterbi,ldpc,rx}.c -lm -lpthread -o "$dir/forms"
  $cc "${WARN[@]}" "$@" "$ONB"/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx,bench_main}.c -lm -lpthread -o "$dir/bench"
}
build cc "$work/host" -O2
"$work/host/forms"

qemu="${QEMU_AARCH64:-$(command -v qemu-aarch64-static || command -v qemu-aarch64 || true)}"
cross="${AARCH64_CC:-$(command -v aarch64-linux-gnu-gcc || true)}"
if [ "$(uname -m)" = aarch64 ]; then cross=cc; qemu=env; fi
if [ -z "$cross" ] || [ -z "$qemu" ]; then
  echo "SKIPPED: the NEON code was NOT tested, no AArch64 compiler or no qemu-aarch64 here"
  exit 0
fi
build "$cross" "$work/neon" -O3 -march=armv8.2-a+dotprod+fp16 -static
$qemu "$work/neon/forms"

# Captures strong enough that every packet has to arrive in both builds
same() { # antennas, generator arguments
  local ants="$1" b out; shift
  python3 test/onboard_ht_modes.py "$work/c.iq" --packets 3 --antennas "$ants" "$@"
  for b in host neon; do
    out="$($([ "$b" = host ] || echo "$qemu") "$work/$b/bench" "$work/c.iq" --phy auto --ant "$([ "$ants" = 4 ] && echo auto || echo best)" --threads 1 2>&1 || true)"
    if ! grep -q "fcs_ok=3 " <<<"$out" || ! grep -q "payload_bad=0" <<<"$out"; then
      echo "ERROR: $b, $ants antennas, $*"; grep -E "^PHY|^META" <<<"$out" || true; exit 1
    fi
  done
  echo "both builds: $ants antennas, $*"
}
for mcs in 0 1 2 3 4 5 6 7; do
  same 1 --mcs "$mcs" --echo 0.3 --snr 34
  same 1 --mcs "$mcs" --stbc --ldpc --echo 0.3 --snr 34
done
same 1 --mcs 7 --stbc --ldpc --bytes 2468 --snr 34
same 4 --mcs 7 --stbc --ldpc --bytes 2468 --snr 34
same 4 --mcs 4 --sgi --echo 0.3 --snr 34
# Much too strong: a quarter and six tenths of the samples are clipped
for level in 120 200; do
  for mcs in 0 1; do same 1 --mcs "$mcs" --level "$level" --snr 34; done
done
echo "lane-o-onb-neon passed"
