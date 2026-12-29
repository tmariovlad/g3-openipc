#!/usr/bin/env bash
# Host tests (canonical list). Every test/lane-*.sh is run from here: add a test
# by adding such a script, run with bash from the repository root.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

cc -std=c11 -Wall -Wextra -Werror service/openipc_info.c -o "$work/openipc_info"
"$work/openipc_info" >/dev/null

python3 - <<'PY'
import json, os
mod = json.load(open('mod.json'))
assert mod['id'] == 'openipc' and mod['schema'] == 3
for unit in mod['build'].get('bins', {}).values():
    for src in unit['src']:
        assert '*' in src or os.path.isfile(src), 'mod.json names a missing file: ' + src
PY

# This mod is receive only.
dirs=()
for d in service usb include preload; do
  if [ -d "$d" ]; then dirs+=("$d"); fi
done
if grep -rnwE 'pcap_inject|pcap_sendpacket|send_packet|AF_PACKET|PF_PACKET' "${dirs[@]}"; then
  echo "transmit call referenced in mod sources" >&2
  exit 1
fi

# Keys are made at run time or uploaded by the user, never stored here.
if [ -n "$(find . -name '*.key' -not -path './.git/*' -not -path './tinkerglass/*')" ]; then
  echo "key file in the tree" >&2
  exit 1
fi

for t in test/lane-*.sh; do
  [ -e "$t" ] || continue
  echo "== $t"
  bash -e "$t"
done

# every program in mod.json must compile with only the include directories and flags it declares
python3 - <<'PY'
import json, platform, subprocess
arm = platform.machine() == "aarch64"
for name, unit in json.load(open("mod.json"))["build"]["bins"].items():
    # the goggles' CPU level means nothing to another host's compiler
    flags = [f for f in unit.get("cflags", []) if arm or not f.startswith("-march=armv8")] + ["-I" + d for d in unit.get("include", [])]
    print("== manifest build check:", name)
    subprocess.run(["cc", "-std=gnu11", "-fsyntax-only"] + flags + unit["src"], check=True)
PY
echo "host tests passed"
