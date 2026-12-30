#!/usr/bin/env bash
# Who has the goggles' radio, when it must stop, and how DJI's firmware gets back. Run from repo root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cc -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -Iservice/onboard service/onboard/radio_guard.c test/onboard/test_radio_guard.c -Wl,--wrap=kill -o "$work/guard"
"$work/guard"

# The boot loader's console, which every load goes through. Fortify would add its warnings on unused results.
cc -std=gnu11 -Wall -Wextra -Werror -O1 -U_FORTIFY_SOURCE -D__ANDROID__ -Itest/onboard/fake_android -Iservice/onboard \
  test/onboard/test_radio_console.c service/onboard/iq_cap_safety.c -o "$work/console"
"$work/console"

# The real session changes the channel while a restore takes 3 s: the next receiver must not load before its end.
cc -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -Iinclude \
  service/oipc_session.c service/oipc_settings.c service/oipc_wire.c -o "$work/session"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -Iservice/onboard \
  service/onboard/radio_guard.c test/onboard/test_radio_guard.c -Wl,--wrap=kill -o "$work/onboard"
printf '#!/bin/sh\nexec sleep 60\n' > "$work/idle"
chmod +x "$work/idle"
mkdir -p "$work/root/openipc" "$work/data" "$work/analog"
head -c 64 /dev/zero | tr '\0' 'k' > "$work/data/gs.key"
chmod 600 "$work/data/gs.key"
printf 'source=onboard\nchannel=161\n' > "$work/conf"
(
  export TG_RUN_ROOT="$work/root" TG_RUN_DIR="$work/root/openipc" TG_DATA_DIR="$work/data" TG_CONFIG_FILE="$work/conf"
  export OIPC_SESSION_LOG="$work/log" OIPC_SESSION_ONBOARD_BIN="$work/onboard"
  export OIPC_SESSION_RX_BIN="$work/idle" OIPC_SESSION_VIEW_BIN="$work/idle"
  export OIPC_FAKE_RADIO_LOG="$work/events" OIPC_FAKE_ANALOG_DIR="$work/analog"
  exec "$work/session"
) &
session=$!
wait_events() { # number of lines, seconds
  for _ in $(seq $(($2 * 10))); do
    [ "$(cat "$work/events" 2>/dev/null | wc -l)" -ge "$1" ] && return 0
    sleep 0.1
  done
  echo "ERROR: expected $1 radio events, got:" >&2
  cat "$work/events" "$work/log" >&2 || true
  kill "$session" 2>/dev/null || true
  exit 1
}
wait_events 1 10
printf 'source=onboard\nchannel=165\n' > "$work/conf"
wait_events 4 20
kill -TERM "$session"
wait "$session" || true
wait_events 6 10
want=$'load\nrestore begins\nrestore ends\nload\nrestore begins\nrestore ends'
[ "$(cat "$work/events")" = "$want" ] || { echo "ERROR: wrong order:" >&2; cat "$work/events" >&2; exit 1; }
[ ! -e "$work/analog/radio" ] || { echo "ERROR: the marker of a used radio is still there" >&2; exit 1; }

echo "lane-o-onb-guard: ok"
