#!/usr/bin/env bash
# Guard wrapper: refuse to run wfb_tx unless a valid -D <port> is provided.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

if [ "$#" -lt 1 ]; then
  echo "usage: $0 WFB_TX_BIN [wfb_tx args...]" >&2
  exit 2
fi

WFB_TX_BIN="$1"
shift

have_d=0
expect_port=0
for arg in "$@"; do
  if [ "$expect_port" -eq 1 ]; then
    case "$arg" in
      ''|*[!0-9]*|0)
        echo "refusing to run wfb_tx without valid -D <port>" >&2
        exit 1
        ;;
      *)
        have_d=1
        ;;
    esac
    expect_port=0
    continue
  fi

  case "$arg" in
    -D)
      expect_port=1
      ;;
    -D*)
      port="${arg#-D}"
      case "$port" in
        ''|*[!0-9]*|0)
          echo "refusing to run wfb_tx without valid -D <port>" >&2
          exit 1
          ;;
        *)
          have_d=1
          ;;
      esac
      ;;
  esac
done

if [ "$expect_port" -eq 1 ] || [ "$have_d" -eq 0 ]; then
  echo "refusing to run wfb_tx without valid -D <port>" >&2
  exit 1
fi

exec "$WFB_TX_BIN" "$@"
