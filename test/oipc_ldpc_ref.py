#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Reference for the 802.11n LDPC decoder: PPDU encoding (IEEE 802.11n-2009 20.3.11.6), written apart from the C code.

The shift tables are those of simgunz/802.11n-ldpc (MIT, see THIRD-PARTY-NOTICES), not the ones the decoder was
transcribed from, so a typing mistake in either shows up as a decoding failure.

  oipc_ldpc_ref.py selftest           the two worked examples in the annex of the standard
  oipc_ldpc_ref.py plans OUT          expected layout of every frame of 1..2000 bytes, MCS 0-7, with and without STBC
  oipc_ldpc_ref.py frames OUT         encoded frames on both sides of every change of layout
  oipc_ldpc_ref.py words OUT N        N random code words of each of the twelve codes, neither shortened nor punctured
"""
import hashlib
import struct
import sys
import zlib
from fractions import Fraction

import numpy as np

SHIFTS = {
    (648, "1/2"): """
         0  -  -  -  0  0  -  -  0  -  -  0  1  0  -  -  -  -  -  -  -  -  -  -
        22  0  -  - 17  -  0  0 12  -  -  -  -  0  0  -  -  -  -  -  -  -  -  -
         6  -  0  - 10  -  -  - 24  -  0  -  -  -  0  0  -  -  -  -  -  -  -  -
         2  -  -  0 20  -  -  - 25  0  -  -  -  -  -  0  0  -  -  -  -  -  -  -
        23  -  -  -  3  -  -  -  0  -  9 11  -  -  -  -  0  0  -  -  -  -  -  -
        24  - 23  1 17  -  3  - 10  -  -  -  -  -  -  -  -  0  0  -  -  -  -  -
        25  -  -  -  8  -  -  -  7 18  -  -  0  -  -  -  -  -  0  0  -  -  -  -
        13 24  -  -  0  -  8  -  6  -  -  -  -  -  -  -  -  -  -  0  0  -  -  -
         7 20  - 16 22 10  -  - 23  -  -  -  -  -  -  -  -  -  -  -  0  0  -  -
        11  -  -  - 19  -  -  - 13  -  3 17  -  -  -  -  -  -  -  -  -  0  0  -
        25  -  8  - 23 18  - 14  9  -  -  -  -  -  -  -  -  -  -  -  -  -  0  0
         3  -  -  - 16  -  -  2 25  5  -  -  1  -  -  -  -  -  -  -  -  -  -  0
        """,
    (648, "2/3"): """
        25 26 14  - 20  -  2  -  4  -  -  8  - 16  - 18  1  0  -  -  -  -  -  -
        10  9 15 11  -  0  -  1  -  - 18  -  8  - 10  -  -  0  0  -  -  -  -  -
        16  2 20 26 21  -  6  -  1 26  -  7  -  -  -  -  -  -  0  0  -  -  -  -
        10 13  5  0  -  3  -  7  -  - 26  -  - 13  - 16  -  -  -  0  0  -  -  -
        23 14 24  - 12  - 19  - 17  -  -  - 20  - 21  -  0  -  -  -  0  0  -  -
         6 22  9 20  - 25  - 17  -  8  - 14  - 18  -  -  -  -  -  -  -  0  0  -
        14 23 21 11 20  - 24  - 18  - 19  -  -  -  - 22  -  -  -  -  -  -  0  0
        17 11 11 20  - 21  - 26  -  3  -  - 18  - 26  -  1  -  -  -  -  -  -  0
        """,
    (648, "3/4"): """
        16 17 22 24  9  3 14  -  4  2  7  - 26  -  2  - 21  -  1  0  -  -  -  -
        25 12 12  3  3 26  6 21  - 15 22  - 15  -  4  -  - 16  -  0  0  -  -  -
        25 18 26 16 22 23  9  -  0  -  4  -  4  -  8 23 11  -  -  -  0  0  -  -
         9  7  0  1 17  -  -  7  3  -  3 23  - 16  -  - 21  -  0  -  -  0  0  -
        24  5 26  7  1  -  - 15 24 15  -  8  - 13  - 13  - 11  -  -  -  -  0  0
         2  2 19 14 24  1 15 19  - 21  -  2  - 24  -  3  -  2  1  -  -  -  -  0
        """,
    (648, "5/6"): """
        17 13  8 21  9  3 18 12 10  0  4 15 19  2  5 10 26 19 13 13  1  0  -  -
         3 12 11 14 11 25  5 18  0  9  2 26 26 10 24  7 14 20  4  2  -  0  0  -
        22 16  4  3 10 21 12  5 21 14 19  5  -  8  5 18 11  5  5 15  0  -  0  0
         7  7 14 14  4 16 16 24 24 10  1  7 15  6 10 26  8 18 21 14  1  -  -  0
        """,
    (1296, "1/2"): """
        40  -  -  - 22  - 49 23 43  -  -  -  1  0  -  -  -  -  -  -  -  -  -  -
        50  1  -  - 48 35  -  - 13  - 30  -  -  0  0  -  -  -  -  -  -  -  -  -
        39 50  -  -  4  -  2  -  -  -  - 49  -  -  0  0  -  -  -  -  -  -  -  -
        33  -  - 38 37  -  -  4  1  -  -  -  -  -  -  0  0  -  -  -  -  -  -  -
        45  -  -  -  0 22  -  - 20 42  -  -  -  -  -  -  0  0  -  -  -  -  -  -
        51  -  - 48 35  -  -  - 44  - 18  -  -  -  -  -  -  0  0  -  -  -  -  -
        47 11  -  -  - 17  -  - 51  -  -  -  0  -  -  -  -  -  0  0  -  -  -  -
         5  - 25  -  6  - 45  - 13 40  -  -  -  -  -  -  -  -  -  0  0  -  -  -
        33  -  - 34 24  -  -  - 23  -  - 46  -  -  -  -  -  -  -  -  0  0  -  -
         1  - 27  -  1  -  -  - 38  - 44  -  -  -  -  -  -  -  -  -  -  0  0  -
         - 18  -  - 23  -  -  8  0 35  -  -  -  -  -  -  -  -  -  -  -  -  0  0
        49  - 17  - 30  -  -  - 34  -  - 19  1  -  -  -  -  -  -  -  -  -  -  0
        """,
    (1296, "2/3"): """
        39 31 22 43  - 40  4  - 11  -  - 50  -  -  -  6  1  0  -  -  -  -  -  -
        25 52 41  2  6  - 14  - 34  -  -  - 24  - 37  -  -  0  0  -  -  -  -  -
        43 31 29  0 21  - 28  -  -  2  -  -  7  - 17  -  -  -  0  0  -  -  -  -
        20 33 48  -  4 13  - 26  -  - 22  -  - 46 42  -  -  -  -  0  0  -  -  -
        45  7 18 51 12 25  -  -  - 50  -  -  5  -  -  -  0  -  -  -  0  0  -  -
        35 40 32 16  5  -  - 18  -  - 43 51  - 32  -  -  -  -  -  -  -  0  0  -
         9 24 13 22 28  -  - 37  -  - 25  -  - 52  - 13  -  -  -  -  -  -  0  0
        32 22  4 21 16  -  -  - 27 28  - 38  -  -  -  8  1  -  -  -  -  -  -  0
        """,
    (1296, "3/4"): """
        39 40 51 41  3 29  8 36  - 14  -  6  - 33  - 11  -  4  1  0  -  -  -  -
        48 21 47  9 48 35 51  - 38  - 28  - 34  - 50  - 50  -  -  0  0  -  -  -
        30 39 28 42 50 39  5 17  -  6  - 18  - 20  - 15  - 40  -  -  0  0  -  -
        29  0  1 43 36 30 47  - 49  - 47  -  3  - 35  - 34  -  0  -  -  0  0  -
         1 32 11 23 10 44 12  7  - 48  -  4  -  9  - 17  - 16  -  -  -  -  0  0
        13  7 15 47 23 16 47  - 43  - 29  - 52  -  2  - 53  -  1  -  -  -  -  0
        """,
    (1296, "5/6"): """
        48 29 37 52  2 16  6 14 53 31 34  5 18 42 53 31 45  - 46 52  1  0  -  -
        17  4 30  7 43 11 24  6 14 21  6 39 17 40 47  7 15 41 19  -  -  0  0  -
         7  2 51 31 46 23 16 11 53 40 10  7 46 53 33 35  - 25 35 38  0  -  0  0
        19 48 41  1 10  7 36 47  5 29 52 52 31 10 26  6  3  2  - 51  1  -  -  0
        """,
    (1944, "1/2"): """
        57  -  -  - 50  - 11  - 50  - 79  -  1  0  -  -  -  -  -  -  -  -  -  -
         3  - 28  -  0  -  -  - 55  7  -  -  -  0  0  -  -  -  -  -  -  -  -  -
        30  -  -  - 24 37  -  - 56 14  -  -  -  -  0  0  -  -  -  -  -  -  -  -
        62 53  -  - 53  -  -  3 35  -  -  -  -  -  -  0  0  -  -  -  -  -  -  -
        40  -  - 20 66  -  - 22 28  -  -  -  -  -  -  -  0  0  -  -  -  -  -  -
         0  -  -  -  8  - 42  - 50  -  -  8  -  -  -  -  -  0  0  -  -  -  -  -
        69 79 79  -  -  - 56  - 52  -  -  -  0  -  -  -  -  -  0  0  -  -  -  -
        65  -  -  - 38 57  -  - 72  - 27  -  -  -  -  -  -  -  -  0  0  -  -  -
        64  -  -  - 14 52  -  - 30  -  - 32  -  -  -  -  -  -  -  -  0  0  -  -
         - 45  - 70  0  -  -  - 77  9  -  -  -  -  -  -  -  -  -  -  -  0  0  -
         2 56  - 57 35  -  -  -  -  - 12  -  -  -  -  -  -  -  -  -  -  -  0  0
        24  - 61  - 60  -  - 27 51  -  - 16  1  -  -  -  -  -  -  -  -  -  -  0
        """,
    (1944, "2/3"): """
        61 75  4 63 56  -  -  -  -  -  -  8  -  2 17 25  1  0  -  -  -  -  -  -
        56 74 77 20  -  -  - 64 24  4 67  -  7  -  -  -  -  0  0  -  -  -  -  -
        28 21 68 10  7 14 65  -  -  - 23  -  -  - 75  -  -  -  0  0  -  -  -  -
        48 38 43 78 76  -  -  -  -  5 36  - 15 72  -  -  -  -  -  0  0  -  -  -
        40  2 53 25  - 52 62  - 20  -  - 44  -  -  -  -  0  -  -  -  0  0  -  -
        69 23 64 10 22  - 21  -  -  -  -  - 68 23 29  -  -  -  -  -  -  0  0  -
        12  0 68 20 55 61  - 40  -  -  - 52  -  -  - 44  -  -  -  -  -  -  0  0
        58  8 34 64 78  -  - 11 78 24  -  -  -  -  - 58  1  -  -  -  -  -  -  0
        """,
    (1944, "3/4"): """
        48 29 28 39  9 61  -  -  - 63 45 80  -  -  - 37 32 22  1  0  -  -  -  -
         4 49 42 48 11 30  -  -  - 49 17 41 37 15  - 54  -  -  -  0  0  -  -  -
        35 76 78 51 37 35 21  - 17 64  -  -  - 59  7  -  - 32  -  -  0  0  -  -
         9 65 44  9 54 56 73 34 42  -  -  - 35  -  -  - 46 39  0  -  -  0  0  -
         3 62  7 80 68 26  - 80 55  - 36  - 26  -  9  - 72  -  -  -  -  -  0  0
        26 75 33 21 69 59  3 38  -  -  - 35  - 62 36 26  -  -  1  -  -  -  -  0
        """,
    (1944, "5/6"): """
        13 48 80 66  4 74  7 30 76 52 37 60  - 49 73 31 74 73 23  -  1  0  -  -
        69 63 74 56 64 77 57 65  6 16 51  - 64  - 68  9 48 62 54 27  -  0  0  -
        51 15  0 80 24 25 42 54 44 71 71  9 67 35  - 58  - 29  - 53  0  -  0  0
        16 29 36 41 44 56 59 37 50 24  - 65  4 65 52  -  4  - 73 52  1  -  -  0
        """,
}

RATES = ["1/2", "2/3", "3/4", "5/6"]
# HT MCS 0-7, one spatial stream: bits per tone, rate
MCS = [(1, "1/2"), (2, "1/2"), (2, "3/4"), (4, "1/2"), (4, "3/4"), (6, "2/3"), (6, "3/4"), (6, "5/6")]
TONES = 52  # data tones of a 20 MHz HT symbol; a 10 MHz channel has the same symbol at half the clock
FIELDS = ("n_pld", "n_avbits", "n_sym", "n_cw", "n_shrt", "n_punc", "n_rep", "cw_len", "rate", "extra")


def base(n, rate):
    return [[-1 if v == "-" else int(v) for v in row.split()] for row in SHIFTS[n, rate].strip().splitlines()]


def gather(n, rate, cache={}):
    """For every block row, the positions of the bits each of its z checks adds up."""
    if (n, rate) not in cache:
        z = n // 24
        # row i of the identity turned right by s has its one in column i + s
        cache[n, rate] = [np.array([c * z + (np.arange(z) + s) % z for c, s in enumerate(row) if s >= 0])
                          for row in base(n, rate)]
    return cache[n, rate]


def encode(n, rate, info):
    """One code word: parity bits along the dual diagonal, then every check verified."""
    z, rows = n // 24, gather(n, rate)
    k = n - len(rows) * z
    word = np.zeros(n, dtype=np.uint8)
    word[:k] = info
    part = [np.bitwise_xor.reduce(word[r]) for r in rows]
    # the first parity column has three entries, two of them with the same shift: the sum of all rows leaves one
    word[k:k + z] = np.bitwise_xor.reduce(part)
    for i, r in enumerate(rows[:-1]):
        # what is still missing in row i is the parity column i + 1, whose shift is 0
        word[k + (i + 1) * z:k + (i + 2) * z] = np.bitwise_xor.reduce(word[r])
    assert not any(np.bitwise_xor.reduce(word[r]).any() for r in rows)
    return word


def layout(length, n_cbps, rate, m_stbc):
    """20.3.11.6.5 a) to e), in fractions."""
    r = Fraction(rate)
    n_pld = length * 8 + 16
    avail = int(n_cbps * m_stbc * -(-n_pld // (n_cbps * r * m_stbc)))
    if avail <= 648:
        n_cw, n = 1, 1296 if avail >= n_pld + 912 * (1 - r) else 648
    elif avail <= 1296:
        n_cw, n = 1, 1944 if avail >= n_pld + 1464 * (1 - r) else 1296
    elif avail <= 1944:
        n_cw, n = 1, 1944
    elif avail <= 2592:
        n_cw, n = 2, 1944 if avail >= n_pld + 2916 * (1 - r) else 1296
    else:
        n_cw, n = int(-(-n_pld // (1944 * r))), 1944
    parity = n_cw * n * (1 - r)
    shrt = int(max(0, n_cw * n * r - n_pld))
    punc = max(0, n_cw * n - avail - shrt)
    extra = (punc > Fraction(1, 10) * parity and shrt < Fraction(12, 10) * punc * r / (1 - r)) \
        or punc > Fraction(3, 10) * parity
    if extra:
        avail += n_cbps * m_stbc
        punc = max(0, n_cw * n - avail - shrt)
    rep = int(max(0, avail - parity - n_pld))
    return dict(n_pld=n_pld, n_avbits=avail, n_sym=avail // n_cbps, n_cw=n_cw, n_shrt=shrt, n_punc=punc,
                n_rep=rep, cw_len=n, rate=RATES.index(rate), extra=int(extra))


def share(total, n_cw, i):
    return total // n_cw + (i < total % n_cw)


def encode_frame(data, p):
    n, rate, out, at = p["cw_len"], RATES[p["rate"]], [], 0
    k = int(n * Fraction(rate))
    for i in range(p["n_cw"]):
        shrt, punc, rep = (share(p[f], p["n_cw"], i) for f in ("n_shrt", "n_punc", "n_rep"))
        info = np.zeros(k, dtype=np.uint8)
        info[:k - shrt] = data[at:at + k - shrt]
        at += k - shrt
        word = encode(n, rate, info)
        sent = np.concatenate([word[:k - shrt], word[k:n - punc]])
        out.append(np.concatenate([sent, np.resize(sent, rep)]))
    assert at == len(data) == p["n_pld"]
    out = np.concatenate(out)
    assert len(out) == p["n_avbits"]
    return out


def scramble(bits, state):
    out = []
    for b in bits:
        fb = (state >> 6 ^ state >> 3) & 1
        state = (state << 1 | fb) & 127
        out.append(b ^ fb)
    return np.array(out, dtype=np.uint8)


def selftest():
    """Annex G.2 (puncturing) and G.3 (STBC, two code words, repetition): layout, and the digest of the coded bits."""
    ode = (b"Joy, bright spark of divinity,\nDaughter of Elysium,\nFire-insired we tread\nThy sanctuary.\n"
           b"Thy magic power re-unites\n")
    mac = bytes.fromhex("040200%s00" "6008cd37a6" "0020d6013c" "f1006008ad" "3baf0000" % "2e")
    mac2 = mac[:3] + b"\x36" + mac[4:]
    for hdr, n_text, args, want, digest in (
            (mac, 72, (208, "3/4", 1), dict(n_cw=1, cw_len=1944, n_avbits=1248, n_shrt=642, n_punc=54, n_sym=6, n_rep=0),
             "50e0083b5de965d6bad1160f6e0363832f6b48d63198bb651f92d42c76aa62da"),
            (mac2, 112, (216, "1/2", 2), dict(n_cw=2, cw_len=1296, n_avbits=2592, n_shrt=160, n_punc=0, n_sym=12, n_rep=160),
             "3f37a8732297e903bc14a211cbacb76d2ba60dd446839076b4d61730fdfa4665")):
        psdu = hdr + ode[:n_text]
        psdu += struct.pack("<I", zlib.crc32(psdu))
        p = layout(len(psdu), *args)
        assert {k: p[k] for k in want} == want, p
        bits = np.unpackbits(np.frombuffer(b"\0\0" + psdu, dtype=np.uint8), bitorder="little")
        sent = encode_frame(scramble(bits, 0x5D), p)
        assert hashlib.sha256(np.packbits(sent).tobytes()).hexdigest() == digest, "coded bits differ from the annex"
    print("PASS reference encoder agrees with both examples of the standard")


def frame_record(rng, length, n_cbps, rate, m_stbc, p=None):
    p = p or layout(length, n_cbps, rate, m_stbc)
    data = rng.integers(0, 2, p["n_pld"], dtype=np.uint8)
    sent = encode_frame(data, p)
    return struct.pack("<4I", length, n_cbps, RATES.index(rate), m_stbc) + struct.pack("<10I", *(p[f] for f in FIELDS)) \
        + np.packbits(data, bitorder="little").tobytes() + np.packbits(sent, bitorder="little").tobytes()


def settings():
    for bits, rate in MCS:
        for m_stbc in (1, 2):
            yield TONES * bits, rate, m_stbc


def main():
    what = sys.argv[1]
    if what == "selftest":
        return selftest()
    rng = np.random.default_rng(20)
    with open(sys.argv[2], "wb") as f:
        n = 0
        if what == "plans":
            for s in settings():
                for length in [*range(1, 2001), 4095, 7935, 32767, 65535]:
                    p = layout(length, *s)
                    f.write(struct.pack("<14I", length, s[0], RATES.index(s[1]), s[2], *(p[k] for k in FIELDS)))
                    n += 1
        elif what == "frames":
            for s in settings():
                pick, last = {1, 2, 1468, 1500, 2000}, None
                for length in range(1, 2001):
                    p = layout(length, *s)
                    kind = (p["n_cw"], p["cw_len"], p["extra"], p["n_punc"] > 0, p["n_rep"] > 0)
                    # all changes while frames are short; later the pattern repeats with every code word
                    if last is not None and kind != last and (length < 500 or rng.random() < 0.15):
                        pick |= {length - 1, length}
                    last = kind
                for length in sorted(pick):
                    f.write(frame_record(rng, length, *s))
                    n += 1
        elif what == "words":
            for size in (648, 1296, 1944):
                for r, rate in enumerate(RATES):
                    k = int(size * Fraction(rate))
                    # decoded frames are whole bytes: at most seven bits are shortened
                    p = dict(n_pld=k & ~7, n_avbits=size - k % 8, n_sym=1, n_cw=1, n_shrt=k % 8, n_punc=0, n_rep=0,
                             cw_len=size, rate=r, extra=0)
                    for _ in range(int(sys.argv[3])):
                        f.write(frame_record(rng, 0, 0, rate, 1, p))
                        n += 1
        else:
            sys.exit(__doc__)
    print(what, n)


if __name__ == "__main__":
    main()
