#!/usr/bin/env bash
# Report mod ELF size and DT_NEEDED; enforce tinkerglass 3 MiB code budget.
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LIMIT=$((3 * 1024 * 1024))
ALLOWED_RE='^(libc\.so|libdl\.so|libm\.so|liblog\.so)$'

usage() {
  echo "usage: $0 --manifest" >&2
  echo "       $0 [--host] ELF..." >&2
  exit 2
}

check_needed() {
  local elf=$1 host=${2:-0}
  local bad=0 out
  if ! out="$(readelf -d "$elf" 2>&1)"; then
    echo "$elf: readelf failed: $out" >&2
    return 1
  fi
  while IFS= read -r lib; do
    [ -n "$lib" ] || continue
    printf '%s: NEEDED %s\n' "$elf" "$lib"
    if [ "$host" = 1 ]; then
      case "$lib" in
        libc.so.6|libm.so.6|libdl.so.2|ld-linux-*|ld-musl-*) ;;
        *)
          if ! [[ $lib =~ $ALLOWED_RE ]]; then
            echo "$elf: disallowed NEEDED $lib" >&2
            bad=1
          fi
          ;;
      esac
    elif ! [[ $lib =~ $ALLOWED_RE ]]; then
      echo "$elf: disallowed NEEDED $lib (allowed: libc.so libdl.so libm.so liblog.so)" >&2
      bad=1
    fi
  done < <(printf '%s\n' "$out" | sed -n 's/.*Shared library: \[\([^]]*\)\].*/\1/p')
  if printf '%s\n' "$out" | grep -q TEXTREL; then
    echo "$elf: has TEXTREL" >&2
    bad=1
  fi
  return "$bad"
}

manifest_mode() {
  exec python3 - "$ROOT/mod.json" "$ROOT/docs/device-build.md" <<'PY'
import json, os, re, sys

mod_path, doc_path = sys.argv[1], sys.argv[2]
mod = json.load(open(mod_path))
fetch = mod.get("build", {}).get("fetch", {})
for name in ("devourer", "libusb"):
    ent = fetch.get(name)
    assert ent and re.fullmatch(r"[0-9a-f]{40}", ent.get("commit", "")), (
        f"build.fetch.{name}.commit must be a 40-char git commit"
    )
    assert ent.get("url", "").startswith("https://"), f"build.fetch.{name}.url must be https"

bins = mod["build"]["bins"]
required = ("openipc_info", "oipc_session", "oipc_onboard", "oipc_rx", "oipc_view", "oipc_play")
for b in required:
    assert b in bins, f"missing build.bins.{b}"

assert "oipc_usb" not in bins, (
    "oipc_usb must not be in build.bins: stock tinkerglass eb2565f9 compiles C only "
    "(see docs/device-build.md); declaring it breaks ./tg dev pack in CI"
)
assert "oipc_onboard" in bins, "oipc_onboard is the default source: it must be built"
onb = bins["oipc_onboard"]
on_disk = sorted("service/onboard/" + f for f in os.listdir(os.path.join(os.path.dirname(mod_path), "service/onboard"))
                 if f.endswith(".c") and f != "ofdm_bench_main.c")
assert on_disk == sorted(x for x in onb["src"] if x.startswith("service/onboard/")), "a source of service/onboard/ is not built"

mod_dir = os.path.dirname(mod_path)
for rel in ("usb/oipc_usb.cpp", "usb/oipc_usb_devourer.cpp"):
    assert os.path.isfile(os.path.join(mod_dir, rel)), (
        rel + " must exist while oipc_usb is undeclared in build.bins"
    )
assert os.path.isfile(os.path.join(mod_dir, "service/oipc_onboard.c")), (
    "service/oipc_onboard.c must exist: the description names the program"
)

desc = mod.get("description", "")
assert re.search(
    r"onboard radio program \(oipc_onboard, service/onboard/\) is compiled for the goggles but has never run on them",
    desc,
    re.I,
), "description must state that oipc_onboard has never run on goggles"

for unit in bins.values():
    for src in unit["src"]:
        if "*" in src:
            continue
        p = os.path.join(os.path.dirname(mod_path), src)
        assert os.path.isfile(p), "mod.json names a missing file: " + src

# Programs for the radio's own cores. The builder gives them no include directories and no flags.
images = mod["build"].get("images", {})
assert "openipc_radio_hook.bin" in images, "missing build.images.openipc_radio_hook.bin: the loader looks for that name"
assert "openipc_radio_cp.bin" in images, "missing build.images.openipc_radio_cp.bin: the second core's part of the four-antenna stream"
for name, img in images.items():
    for key in ("src", "ld"):
        assert os.path.isfile(os.path.join(mod_dir, img[key])), f"build.images.{name}: no such file: {img[key]}"
    assert isinstance(img.get("max"), int) and img["max"] > 0, f"build.images.{name}: max must be a size in bytes"

assert os.path.isfile(doc_path), "docs/device-build.md must document NDK limits"
doc = open(doc_path).read()
assert "oipc_usb" in doc and "cannot" in doc.lower(), "device-build.md must state oipc_usb limits"

wf = os.path.join(os.path.dirname(mod_path), ".github/workflows/ci.yml")
if os.path.isfile(wf):
    text = open(wf).read()
    assert not re.search(r"^\s+release:\s*$", text, re.M), "do not add a publishing release job"
    assert "workflow_dispatch" in text or "pull_request" in text

print("check_build: manifest ok")
print(f"  binaries: {', '.join(required)}")
print(f"  images:   {', '.join(images)}")
print(f"  devourer: {fetch['devourer']['commit']}")
print(f"  libusb:   {fetch['libusb']['commit']} ({fetch['libusb'].get('tag', '')})")
print(f"  budget:   {3 * 1024 * 1024} bytes code (tinkerglass build.ts BUDGET_BYTES)")
PY
}

if [ "${1:-}" = "--manifest" ]; then
  manifest_mode
  exit 0
fi

host_mode=0
if [ "${1:-}" = "--host" ]; then
  host_mode=1
  shift
fi

if [ $# -lt 1 ]; then
  usage
fi

total=0
for elf in "$@"; do
  if [ ! -f "$elf" ]; then
    echo "missing: $elf" >&2
    exit 1
  fi
  sz=$(stat -c%s "$elf")
  total=$((total + sz))
  printf '%s: %s bytes\n' "$elf" "$sz"
  check_needed "$elf" "$host_mode"
done

printf 'total: %s bytes (limit %s)\n' "$total" "$LIMIT"
if [ "$total" -gt "$LIMIT" ]; then
  echo "total size exceeds ${LIMIT}-byte release budget" >&2
  exit 1
fi