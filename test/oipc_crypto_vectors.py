#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Random AEAD vectors (numpy); box vectors stay in test/oipc_crypto_test.c."""
import struct
import sys

import numpy as np


def write_u32(f, v):
    f.write(struct.pack("<I", v))


def main():
    if len(sys.argv) != 2:
        print("usage: oipc_crypto_vectors.py <output-path>", file=sys.stderr)
        return 2

    rng = np.random.default_rng(0x0C1FFC0)
    path = sys.argv[1]
    cases = []

    aead_lens = [0, 1, 15, 16, 17, 512, 3994]
    ad_lens = [0, 1, 9]
    for mlen in aead_lens:
        for adlen in ad_lens:
            cases.append((mlen, adlen, 0xFFFFFFFF))

    for mlen in (0, 17, 3994):
        for adlen in (0, 9):
            cases.append((mlen, adlen, 0))

    with open(path, "wb") as f:
        f.write(b"OIPCCRV1")
        write_u32(f, len(cases))
        for mlen, adlen, corrupt_at in cases:
            msg = rng.integers(0, 256, size=mlen, dtype=np.uint8).tobytes()
            ad = rng.integers(0, 256, size=adlen, dtype=np.uint8).tobytes()
            key = rng.integers(0, 256, size=32, dtype=np.uint8).tobytes()
            npub = rng.integers(0, 256, size=8, dtype=np.uint8).tobytes()
            f.write(struct.pack("<B", 1))
            write_u32(f, mlen)
            write_u32(f, adlen)
            write_u32(f, corrupt_at)
            if mlen:
                f.write(msg)
            if adlen:
                f.write(ad)
            f.write(key + npub)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())