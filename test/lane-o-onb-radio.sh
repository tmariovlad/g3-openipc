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
for call in ioctl poll iqcap_radio_open_hooked iqcap_radio_park_and_tune iqcap_radio_load_unmodified \
  iqcap_gfsk_quiet iqcap_radio_put_back iqcap_radio_is_back oipc_soc_read oipc_heat_step; do
  WRAP+=("-Wl,--wrap=$call")
done

build() { # output directory, extra flags
  local dir="$work/$1"
  shift
  mkdir -p "$dir/mods/openipc/bin"
  # Without fortify: it turns poll() into a call that --wrap does not see.
  cc -std=gnu11 -Wall -Wextra -Werror -O2 -U_FORTIFY_SOURCE -D__ANDROID__ "$@" \
    -Itest/onboard/fake_android -Iinclude -Iservice/onboard \
    service/onboard/ofdm_{tables,squelch,resample,fft_eq,viterbi,rx}.c \
    service/onboard/{iq_cap_safety,iq_cap_radio,radio_guard,transport_sparrow2_sdr}.c \
    service/oipc_onboard_fwd.c service/oipc_onboard.c service/oipc_wire.c \
    test/onboard/fake_radio.c "${WRAP[@]}" -lm -lpthread -o "$dir/mods/openipc/bin/oipc_onboard"
}
build on

timeout 170 python3 -u test/oipc_onboard_radio_test.py "$work/on/mods/openipc/bin/oipc_onboard"
echo "lane-o-onb-radio: ok"
