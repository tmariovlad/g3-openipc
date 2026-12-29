#!/usr/bin/env bash
# Build wfb_tx/wfb_keygen outside the tree, capture -D loopback UDP vectors.
# Usage: tools/make_vectors.sh OUT_DIR [TOOL_DIR]
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
exec 2>&1

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WFB_SRC="$REPO_ROOT/third_party/wfb-ng"

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
  echo "usage: $0 OUT_DIR [TOOL_DIR]" >&2
  exit 2
fi

OUT_DIR="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
OWN_TOOL_DIR=0
if [ "$#" -eq 2 ]; then
  TOOL_DIR="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
else
  TOOL_DIR="$(mktemp -d)"
  OWN_TOOL_DIR=1
fi
mkdir -p "$OUT_DIR" "$TOOL_DIR"

repo_real="$(cd "$REPO_ROOT" && pwd)"
out_real="$(cd "$OUT_DIR" && pwd)"
tool_real="$(cd "$TOOL_DIR" && pwd)"
case "$out_real" in
  "$repo_real" | "$repo_real"/*)
    echo "OUT_DIR must be outside the repository" >&2
    exit 1
    ;;
esac
case "$tool_real" in
  "$repo_real" | "$repo_real"/*)
    echo "TOOL_DIR must be outside the repository" >&2
    exit 1
    ;;
esac

cleanup() {
  if [ "$OWN_TOOL_DIR" -eq 1 ]; then
    rm -rf "$TOOL_DIR"
  fi
}
trap cleanup EXIT

build_wfb_tools() {
  local bd="$TOOL_DIR/build"
  mkdir -p "$bd"
  local ver vstr
  ver="$(python3 "$WFB_SRC/version.py" 0 unknown)"
  vstr="${ver}-release"
  local -a cflags=(
    -Wall -O2 -fno-strict-aliasing
    -DZFEX_UNROLL_ADDMUL_SIMD=8
    -DZFEX_USE_INTEL_SSSE3
    -DZFEX_USE_ARM_NEON
    -DZFEX_INLINE_ADDMUL
    -DZFEX_INLINE_ADDMUL_SIMD
    "-DWFB_VERSION=\"${vstr}\""
  )
  local ldflags=(-lrt -lsodium)

  cc "${cflags[@]}" -std=gnu99 -c -o "$bd/zfex.o" "$WFB_SRC/src/zfex.c"
  g++ "${cflags[@]}" -std=gnu++11 -c -o "$bd/wifibroadcast.o" "$WFB_SRC/src/wifibroadcast.cpp"
  g++ "${cflags[@]}" -std=gnu++11 -c -o "$bd/tx.o" "$WFB_SRC/src/tx.cpp"
  g++ "${cflags[@]}" -std=gnu++11 -o "$TOOL_DIR/wfb_tx" \
    "$bd/tx.o" "$bd/zfex.o" "$bd/wifibroadcast.o" "${ldflags[@]}"

  cc "${cflags[@]}" -std=gnu99 -c -o "$bd/keygen.o" "$WFB_SRC/src/keygen.c"
  cc "${cflags[@]}" -std=gnu99 -o "$TOOL_DIR/wfb_keygen" "$bd/keygen.o" "${ldflags[@]}"

}

if [ ! -x "$TOOL_DIR/wfb_tx" ] || [ ! -x "$TOOL_DIR/wfb_keygen" ]; then
  build_wfb_tools
fi
export WFB_TX_GUARD="$REPO_ROOT/tools/run_wfb_tx_guard.sh"
export TOOL_DIR

CASES=(
  "k1_n1_s1:1:1:1:1001"
  "k1_n1_s64:1:1:64:1002"
  "k8_n12_s1448:8:12:1448:2001"
  "k4_n8_s3993:4:8:3993:3001"
  "k2_n5_s512:2:5:512:4001"
)

index_cases=()

run_case() {
  local name="$1" k="$2" n="$3" plen="$4" seed="$5"
  local case_dir="$OUT_DIR/$name"
  mkdir -p "$case_dir"

  (
    cd "$case_dir"
    chmod 700 .
    "$TOOL_DIR/wfb_keygen"
    chmod 600 gs.key drone.key
  )

  local payloads_json="["
  local sep="" i ps
  for ((i = 0; i < k; i++)); do
    ps=$((seed + i))
    payloads_json+="${sep}{\"seed\": $ps, \"len\": $plen}"
    sep=", "
  done
  payloads_json+="]"

  cat >"$case_dir/meta.json" <<EOF
{
  "k": $k,
  "n": $n,
  "epoch": 0,
  "link_id": 0,
  "radio_port": 0,
  "wlan_label": "vectordummy",
  "payloads": $payloads_json
}
EOF

  python3 - "$case_dir" <<'PY'
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import numpy as np

case_dir = Path(sys.argv[1])
meta = json.loads((case_dir / "meta.json").read_text())
k = int(meta["k"])
n = int(meta["n"])


def bind_ephemeral():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", 0))
    port = int(sock.getsockname()[1])
    return sock, port


cap, debug_port = bind_ephemeral()
_send_probe, input_port = bind_ephemeral()
_send_probe.close()
meta["input_port"] = input_port
meta["debug_port"] = debug_port
(case_dir / "meta.json").write_text(json.dumps(meta, indent=2) + "\n")
wfb_tx_guard = os.environ["WFB_TX_GUARD"]
wfb_tx = str(Path(os.environ["TOOL_DIR"]) / "wfb_tx")

MAGIC = b"WFBV1\x00"


def payload_bytes(spec):
    rng = np.random.Generator(np.random.PCG64(int(spec["seed"]) & ((1 << 64) - 1)))
    n = int(spec["len"])
    if n == 0:
        return b""
    return rng.integers(0, 256, n, dtype=np.uint8).tobytes()


def datagram_count(parts):
    return (len(parts) - 1) // 2


def capture_worker(sock, parts, done, need_datagrams):
    sock.settimeout(0.2)
    while True:
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            if done.is_set() and datagram_count(parts) >= need_datagrams:
                return
            continue
        parts.append(struct.pack(">I", len(data)))
        parts.append(data)
        if done.is_set() and datagram_count(parts) >= need_datagrams:
            return


def stop_tx(proc):
    if proc.poll() is None:
        proc.terminate()
    try:
        _, stderr_data = proc.communicate(timeout=2.0)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, stderr_data = proc.communicate(timeout=1.0)
    return stderr_data.decode(errors="replace") if stderr_data else ""


parts = [MAGIC]
done = threading.Event()
need_datagrams = 1 + int(meta["n"])
cap_thread = threading.Thread(
    target=capture_worker, args=(cap, parts, done, need_datagrams), daemon=True
)
cap_thread.start()

cmd = [
    "bash",
    wfb_tx_guard,
    wfb_tx,
    "-D",
    str(debug_port),
    "-K",
    str(case_dir / "drone.key"),
    "-k",
    str(meta["k"]),
    "-n",
    str(meta["n"]),
    "-u",
    str(input_port),
    "-e",
    "0",
    "-p",
    "0",
    "-l",
    "60000",
    meta["wlan_label"],
]
tx = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
deadline = time.monotonic() + 5.0
while time.monotonic() < deadline:
    if tx.poll() is not None:
        break
    time.sleep(0.05)
if tx.poll() is not None:
    err = stop_tx(tx)
    raise SystemExit(f"wfb_tx exited early: {err}")

send = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for spec in meta["payloads"]:
    send.sendto(payload_bytes(spec), ("127.0.0.1", input_port))

deadline = time.monotonic() + 5.0
while time.monotonic() < deadline and datagram_count(parts) < need_datagrams:
    time.sleep(0.05)
done.set()
cap_thread.join(timeout=3.0)
if len(parts) <= 1:
    err = stop_tx(tx)
    raise SystemExit(f"no debug packets captured for {case_dir.name}: {err}")

(case_dir / "packets.wfbv").write_bytes(b"".join(parts))
stop_tx(tx)
PY

  index_cases+=("$name")
}

for spec in "${CASES[@]}"; do
  IFS=: read -r name k n plen seed <<<"$spec"
  run_case "$name" "$k" "$n" "$plen" "$seed"
done

python3 - "$OUT_DIR" "${index_cases[@]}" <<'PY'
import json
import sys
from pathlib import Path

out = Path(sys.argv[1])
cases = sys.argv[2:]
out.joinpath("index.json").write_text(
    json.dumps({"cases": list(cases)}, indent=2) + "\n"
)
PY

echo "wrote vectors under $OUT_DIR"