#!/usr/bin/env bash
# Guard wrapper: refuse to run wfb_tx unless argv matches the vector generator shape.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

REFUSAL_MSG="refusing to run wfb_tx without valid -D <port>"

refuse() {
  echo "$REFUSAL_MSG" >&2
  exit 1
}

if [ "$#" -lt 1 ]; then
  echo "usage: $0 WFB_TX_BIN [wfb_tx args...]" >&2
  exit 2
fi

WFB_TX_BIN="$1"
shift
wfb_args=("$@")

declare -A OPT_SEEN=()
d_port=""
iface=""
need_val=""

consume_value() {
  local opt="$1"
  local val="$2"
  if [ -z "$val" ]; then
    refuse
  fi
  case "$val" in
    -*)
      refuse
      ;;
  esac
  if [ -n "${OPT_SEEN[$opt]+x}" ]; then
    refuse
  fi
  OPT_SEEN[$opt]=1
  case "$opt" in
    -D)
      case "$val" in
        [1-9]|[1-9][0-9]|[1-9][0-9][0-9]|[1-9][0-9][0-9][0-9]|[1-9][0-9][0-9][0-9][0-9])
          if [ "$val" -gt 65535 ]; then
            refuse
          fi
          d_port="$val"
          ;;
        *)
          refuse
          ;;
      esac
      ;;
  esac
  need_val=""
}

for arg in "${wfb_args[@]}"; do
  if [ -n "$need_val" ]; then
    consume_value "$need_val" "$arg"
    continue
  fi

  case "$arg" in
    --)
      refuse
      ;;
    -D|-K|-k|-n|-u|-e|-p|-l)
      need_val="$arg"
      ;;
    -*)
      refuse
      ;;
    *)
      if [ -n "$iface" ]; then
        refuse
      fi
      iface="$arg"
      ;;
  esac
done

if [ -n "$need_val" ] || [ -z "$d_port" ] || [ -z "$iface" ]; then
  refuse
fi

exec "$WFB_TX_BIN" "${wfb_args[@]}"