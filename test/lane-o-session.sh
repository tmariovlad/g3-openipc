#!/usr/bin/env bash
# Supervisor host tests: fake sysfs and fake oipc_usb/oipc_rx children.
# SPDX-License-Identifier: AGPL-3.0-or-later
# Run from repo root:
#   bash test/lane-o-session.sh
#
# Exact commands:
#   python3 -c 'import numpy'
#   cc -std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE \
#     test/oipc_session_child.c -o "$work/oipc_session_child"
#   cc -std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE -DOIPC_SESSION_TEST_BUILD \
#     service/oipc_session.c service/oipc_settings.c service/oipc_wire.c test/oipc_session_test.c \
#     -o "$work/oipc_session_test"
#   "$work/oipc_session_test" "$work/oipc_session_child"
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

python3 -c 'import numpy'

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

CFLAGS=(-std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE)

cc "${CFLAGS[@]}" test/oipc_session_child.c -o "$work/oipc_session_child"
cc "${CFLAGS[@]}" -DOIPC_SESSION_TEST_BUILD \
  service/oipc_session.c service/oipc_settings.c service/oipc_wire.c test/oipc_session_test.c \
  -o "$work/oipc_session_test"

"$work/oipc_session_test" "$work/oipc_session_child"

echo "lane-o-session: ok"