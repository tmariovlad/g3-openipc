#!/usr/bin/env bash
# mod.json settings, parsing, and config wiring into oipc_session.
# SPDX-License-Identifier: AGPL-3.0-or-later
# Run from repo root:
#   bash test/lane-o-menu.sh
#
# Exact commands:
#   python3 -c 'import numpy'
#   python3 test/oipc_mod_manifest_test.py
#   cc -std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE \
#     service/oipc_settings.c test/oipc_settings_test.c -o "$work/oipc_settings_test"
#   "$work/oipc_settings_test"
#   cc -std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE \
#     test/oipc_session_child.c -o "$work/oipc_session_child"
#   cc -std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE -DOIPC_SESSION_TEST_BUILD \
#     service/oipc_session.c service/oipc_settings.c service/oipc_wire.c test/oipc_session_menu_test.c \
#     -o "$work/oipc_session_menu_test"
#   "$work/oipc_session_menu_test" "$work/oipc_session_child"
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

python3 -c 'import numpy'
python3 test/oipc_mod_manifest_test.py

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

CFLAGS=(-std=c11 -Wall -Wextra -Werror -Iinclude -D_GNU_SOURCE)

cc "${CFLAGS[@]}" service/oipc_settings.c test/oipc_settings_test.c -o "$work/oipc_settings_test"
"$work/oipc_settings_test"

cc "${CFLAGS[@]}" test/oipc_session_child.c -o "$work/oipc_session_child"
cc "${CFLAGS[@]}" -DOIPC_SESSION_TEST_BUILD \
  service/oipc_session.c service/oipc_settings.c service/oipc_wire.c test/oipc_session_menu_test.c \
  -o "$work/oipc_session_menu_test"

"$work/oipc_session_menu_test" "$work/oipc_session_child"

echo "lane-o-menu: ok"