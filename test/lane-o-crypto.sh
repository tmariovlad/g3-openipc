#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

CFLAGS=(
  -std=c11
  -Wall
  -Wextra
  -Werror
  -Iinclude
  -Ithird_party/tweetnacl
)

cc -std=c11 -Wall -Wextra -Wno-sign-compare -Ithird_party/tweetnacl \
  -c third_party/tweetnacl/tweetnacl.c -o "$work/tweetnacl.o"

cc "${CFLAGS[@]}" \
  service/oipc_crypto.c \
  service/oipc_randombytes_stub.c \
  "$work/tweetnacl.o" \
  test/oipc_crypto_test.c \
  -o "$work/oipc_crypto_test" \
  -lsodium

"$work/oipc_crypto_test"

python3 test/oipc_crypto_vectors.py "$work/vectors.bin"
"$work/oipc_crypto_test" --vectors "$work/vectors.bin"