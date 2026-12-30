#!/usr/bin/env bash
# The goggles build of oipc_onboard against a radio behind faked USB calls. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

WRAP=()
for call in ioctl poll iqcap_radio_open_hooked iqcap_radio_load_unmodified \
  ofdm_rx_create iqcap_gfsk_quiet iqcap_radio_put_back iqcap_radio_is_back \
  iqcap_radio_resume oipc_soc_read oipc_heat_step fork; do
  WRAP+=("-Wl,--wrap=$call")
done

build() { # output directory, extra flags
  local dir="$work/$1"
  shift
  mkdir -p "$dir/mods/openipc/bin"
  # Without fortify: it turns poll() into a call that --wrap does not see.
  cc -std=gnu11 -Wall -Wextra -Werror -O2 -U_FORTIFY_SOURCE -D__ANDROID__ "$@" \
    -Itest/onboard/fake_android -Iinclude -Iservice/onboard \
    service/onboard/ofdm_{tables,squelch,resample,fft_eq,viterbi,ldpc,rx}.c \
    service/onboard/{iq_cap_safety,iq_cap_radio,radio_guard,transport_sparrow2_sdr}.c \
    service/oipc_onboard_fwd.c service/oipc_onboard.c service/oipc_wire.c \
    test/onboard/fake_radio.c "${WRAP[@]}" -lm -lpthread -o "$dir/mods/openipc/bin/oipc_onboard"
}
build on &
built=$!
build off -DOIPC_ONBOARD_20MHZ=0
wait "$built"

# 40 packets each, for four antennas (.four) and the third antenna alone (.one). The generator's offsets are those at
# 10 MHz: 43.5 ppm of 5745 MHz is 250 kHz there and 500 kHz at 20 MHz, 63.5 ppm is 730 kHz.
export OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1
mkdir "$work/iq"
synth() { # name, generator options
  local name="$1"
  shift
  python3 tools/onboard_ofdm_forensics.py --synth --flc - --phy ht10 --multipath 0.08 --duty 0.68 --max-packets 40 \
    --seed 77 --out "$work/iq/$name.fiq1" "$@" >"$work/iq/$name.log" || { cat "$work/iq/$name.log"; return 1; }
  python3 - "$work/iq/$name" <<'PY'
import sys
import numpy as np
name = sys.argv[1]
four = np.fromfile(name + ".fiq1", np.int8, offset=64)
four.tofile(name + ".four")
four.reshape(-1, 4, 2)[:, 2].tofile(name + ".one")
PY
}
# As many at a time as half of the cores this may use.
many=$((($(nproc) + 1) / 2))
jobs=()
started() {
  jobs+=("$!")
  if ((${#jobs[@]} >= many)); then wait "${jobs[0]}"; jobs=("${jobs[@]:1}"); fi
}
for mcs in 1 2 3 4; do synth "mcs$mcs" --mcs "$mcs" --snr 28 & started; done
synth centred --mcs 2 --snr 24 --cfo-ppm 0 & started
synth up --mcs 2 --snr 24 --cfo-ppm 43.5 & started
synth down --mcs 2 --snr 24 --cfo-ppm -43.5 & started
synth up_far --mcs 2 --snr 24 --cfo-ppm 63.5 & started
synth down_far --mcs 2 --snr 24 --cfo-ppm -63.5 & started
synth low --mcs 4 --snr 30 --amp-scale 9 & started
for job in "${jobs[@]}"; do wait "$job"; done

timeout 170 python3 -u test/oipc_onboard_radio_test.py "$work/on/mods/openipc/bin/oipc_onboard" "$work/iq" \
  "$work/off/mods/openipc/bin/oipc_onboard"
echo "lane-o-onb-radio: ok"
