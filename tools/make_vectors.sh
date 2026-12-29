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

install_wfb_tx_wrapper() {
  cat >"$TOOL_DIR/run_wfb_tx.sh" <<WRAP
#!/usr/bin/env bash
set -euo pipefail
have_d=0
for arg in "\$@"; do
  case "\$arg" in
    -D|-D*) have_d=1; break ;;
  esac
done
if [ "\$have_d" -eq 0 ]; then
  echo "refusing to run wfb_tx without -D" >&2
  exit 1
fi
exec "$TOOL_DIR/wfb_tx" "\$@"
WRAP
  chmod +x "$TOOL_DIR/run_wfb_tx.sh"
}

if [ ! -x "$TOOL_DIR/wfb_tx" ] || [ ! -x "$TOOL_DIR/wfb_keygen" ]; then
  build_wfb_tools
fi
install_wfb_tx_wrapper
export WFB_TX_WRAP="$TOOL_DIR/run_wfb_tx.sh"

CASES=(
  "k1_n1_s1:1:1:1:1001"
  "k1_n1_s64:1:1:64:1002"
  "k8_n12_s1448:8:12:1448:2001"
  "k4_n8_s3993:4:8:3993:3001"
  "k2_n5_s512:2:5:512:4001"
)

index_cases=()
base_port=45000

run_case() {
  local name="$1" k="$2" n="$3" plen="$4" seed="$5"
  local case_dir="$OUT_DIR/$name"
  local input_port debug_port
  input_port=$((base_port++))
  debug_port=$((base_port++))
  mkdir -p "$case_dir"

  (
    cd "$case_dir"
    chmod 700 .
    "$TOOL_DIR/wfb_keygen" "openipc-vector-${name}"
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
  "input_port": $input_port,
  "debug_port": $debug_port,
  "wlan_label": "vectordummy",
  "payloads": $payloads_json
}
EOF

  python3 - "$case_dir" "$input_port" "$debug_port" <<'PY'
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
input_port = int(sys.argv[2])
debug_port = int(sys.argv[3])
meta = json.loads((case_dir / "meta.json").read_text())
wfb_tx = os.environ["WFB_TX_WRAP"]

MAGIC = b"WFBV1\x00"


def payload_bytes(spec):
    rng = np.random.Generator(np.random.PCG64(int(spec["seed"]) & ((1 << 64) - 1)))
    n = int(spec["len"])
    if n == 0:
        return b""
    return rng.integers(0, 256, n, dtype=np.uint8).tobytes()


def capture_worker(sock, parts, done):
    while not done.wait(timeout=0.05):
        sock.settimeout(0.05)
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            continue
        parts.append(struct.pack(">I", len(data)))
        parts.append(data)


cap = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
cap.bind(("127.0.0.1", debug_port))
parts = [MAGIC]
done = threading.Event()
cap_thread = threading.Thread(target=capture_worker, args=(cap, parts, done), daemon=True)
cap_thread.start()

cmd = [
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
time.sleep(0.3)
if tx.poll() is not None:
    err = tx.stderr.read().decode(errors="replace") if tx.stderr else ""
    raise SystemExit(f"wfb_tx exited early: {err}")

send = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for spec in meta["payloads"]:
    send.sendto(payload_bytes(spec), ("127.0.0.1", input_port))

time.sleep(1.5)
done.set()
cap_thread.join(timeout=2.0)
if len(parts) <= 1:
    err = tx.stderr.read().decode(errors="replace") if tx.stderr else ""
    raise SystemExit(f"no debug packets captured for {case_dir.name}: {err}")

(case_dir / "packets.wfbv").write_bytes(b"".join(parts))

tx.terminate()
try:
    tx.wait(timeout=2)
except subprocess.TimeoutExpired:
    tx.kill()
    tx.wait(timeout=1)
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