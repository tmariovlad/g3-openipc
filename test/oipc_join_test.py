#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""service/oipc_join.c against its Python twin (oipc_join_ref.py), a model of the decoder's buffer, and a real decoder.

usage: oipc_join_test.py JOIN_STRIPS JOIN_STRIPS_WITH_SANITIZERS
The streams are made here, with every header field that the joiner has to understand. With ffmpeg and libx265 in the PATH real ones are
joined as well, and decoded by one decoder: all four strips must come out as from a decoder of their own, byte for byte.
"""
import os
import random
import struct
import sys

import oipc_join_ref as ref
from oipc_strip_streams import Settings, four, in_order

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
from make_strip_film import FILMS, decode, encode, feed, ffmpeg, have_encoder, join as run_join  # noqa: E402

PLAIN, CHECKED = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
GIVE, WAIT, LATE, BAD = 1, 0, -1, -2
FIRST = 7  # the number of the first picture


def join(records, strips=4, hold=0, program=None, rate=None):
    """-> [(result, bytes)] for each fed access unit"""
    return run_join(program or CHECKED, records, strips, hold, rate)


def check_buffer(units):
    """The decoder's buffer over what it was given -> order count, reference for each"""
    b = ref.Buffer()
    out = [b.take(x) for x in units]
    assert b.most <= ref.KEEP
    return out


# ---- without a decoder ----

def test_same_bytes_as_the_reference():
    seen = {}
    for seed in range(150):
        strips = 4 if seed % 5 else 1 + seed // 5 % 3
        s = four(seed, strips=strips)
        rng = random.Random(seed)
        order = in_order(24, strips)
        if seed % 3 == 1:
            order = [x for x in order if x[0] == 0 or rng.random() > 0.04]
        if seed % 3 == 2:  # late: behind up to two later strips
            order = [x for _, x in sorted((i + (rng.choice((0, 0, 0, strips - 1.5)) if x[0] else 0), x) for i, x in enumerate(order))]
        rate = rng.choice((0, 30, 90, 500))
        m, want = ref.Merger(strips, rate=rate), []
        got = join([feed(k, FIRST + n, s[k][n]) for n, k in order], strips, rate=rate)
        for (n, k), (rc, au) in zip(order, got):
            want = m.feed(FIRST + n, k, s[k][n])
            assert rc == (GIVE if want else WAIT), (seed, n, k, rc, au)
            assert au == want, (seed, n, k)
            seen[rc] = seen.get(rc, 0) + 1
        check_buffer([au for rc, au in got if rc == GIVE])
    assert seen[GIVE] > 10000, seen


def test_first_bit_of_a_slice():
    """It is always 0 and says nothing. Turned over, the slice still counts as one everywhere: never a picture with nothing in it."""
    s = four(3)
    order = in_order(24)
    want = join([feed(k, FIRST + n, s[k][n]) for n, k in order])
    for gone in ((0, 0), (5, 1), (23, 3)):
        records = []
        for n, k in order:
            units = ref.nals(s[k][n])
            if (n, k) == gone:
                units = [bytes([x[0] | 0x80]) + x[1:] if ref.nal_type(x) < 32 else x for x in units]
            records.append(feed(k, FIRST + n, ref.annexb(units)))
        assert join(records) == want, gone


def levels(au):
    """The first two parameter sets of an access unit -> what each says about level and buffers"""
    vps, sps = (ref.unescape(x) for x in ref.nals(au)[:2])
    assert (vps[0] >> 1, sps[0] >> 1) == (ref.VPS, ref.SPS)
    r = ref.Reader(vps, 28)
    sub = r.u(3)
    r.u(17)
    ref.read_ptl(r, sub)
    r.u(1)
    return vps[17], sps[14], r.ue() + 1, ref.Sps(ref.nals(au)[1]).dpb[0][0] + 1


def test_level():
    """All strips go through one decoder, so the stream says the level of all together: 30 times the level's number."""
    for w, h, strips, rate, level in (
        (1600, 240, 4, 90, 150), (1600, 224, 4, 90, 123), (1600, 224, 4, 120, 150), (1600, 448, 2, 90, 123), (1600, 256, 4, 90, 150), (1280, 192, 4, 99, 123), (1280, 192, 4, 120, 123),
        (640, 128, 4, 100, 93), (640, 128, 4, 120, 120), (640, 160, 3, 100, 93), (1600, 240, 4, None, 150), (1600, 240, 4, 0, 93),
        (1920, 272, 4, 260, 156), (64, 64, 1, 1, 93),
    ):
        s = four(1, 1, strips=strips, w=w, h=h, dpb=1)
        au = join([feed(0, FIRST, s[0][0])], strips, rate=rate)[0][1]
        assert levels(au) == (level, level, 5 if rate != 0 else 2, 5), (w, h, strips, rate, levels(au))
    s = four(1, 1, w=1600, h=240, level=153)
    assert levels(join([feed(0, FIRST, s[0][0])], rate=90)[0][1])[:2] == (153, 153), "never lower than it came"


def test_start():
    """Nothing before a keyframe of strip 0; then each strip from its own first keyframe on."""
    s = four(3)
    order = [(n, k) for n, k in in_order(24) if n >= 2]
    got = {x: rc for x, (rc, _) in zip(order, join([feed(k, FIRST + n, s[k][n]) for n, k in order]))}
    for n, k in order:
        begins = {0: 5, 1: 8, 2: 11, 3: 14}[k]
        assert got[n, k] == (GIVE if n >= begins else WAIT), (n, k, got[n, k])


def test_lost_strip():
    """The others go on as if nothing was; the strip itself goes on from its last one, or waits for its keyframe."""
    s = four(4, poc_bits=8)
    order = [x for x in in_order(24) if x != (16, 2)]
    for hold in (0, 1):
        got = join([feed(k, FIRST + n, s[k][n]) for n, k in order], hold=hold)
        result = dict(zip(order, (rc for rc, _ in got)))
        waits = {(n, 2) for n in (17,)} if hold else set()  # the keyframe is at 18
        assert {x for x in order if result[x] != GIVE} == waits, (hold, result)
        poc = check_buffer([au for rc, au in got if rc == GIVE])
        where = {x: p for x, p in zip([x for x in order if result[x] == GIVE], poc)}
        for (n, k), (count, before, _) in where.items():
            assert count == 4 * n + k
            if before is not None:
                assert before == (4 * (n - 2) + k if (n, k) == (17, 2) else count - 4), (n, k, count, before)


def test_late_strip():
    """It comes behind its neighbours, or behind a strip of the next picture, and keeps its number. Older than its own last one: no."""
    s = four(5, poc_bits=4, apart=False)
    order = in_order(12)
    a, b = order.index((5, 1)), order.index((8, 3))
    order.insert(a + 2, order.pop(a))  # behind strips 2 and 3
    order.insert(b + 1, order.pop(b))  # behind strip 0 of the next picture
    got = join([feed(k, FIRST + n, s[k][n]) for n, k in order])
    assert all(rc == GIVE for rc, _ in got)
    assert [p for p, _, _ in check_buffer([au for _, au in got])] == [4 * n + k for n, k in order]

    order = [x for x in in_order(12) if x != (5, 1)]
    order.insert(order.index((6, 1)) + 1, (5, 1))
    order.append((11, 3))  # twice the same
    got = join([feed(k, FIRST + n, s[k][n]) for n, k in order])
    assert [x for x, (rc, _) in zip(order, got) if rc != GIVE] == [(5, 1), (11, 3)]
    assert {rc for rc, _ in got} == {GIVE, LATE}


def test_long_gap():
    """Longer than the order count's low bits can tell: the decoder and the joiner must still mean the same pictures."""
    for bits in (4, 8):
        s = four(6, 200, apart=False, poc_bits=bits)
        for gap in (1, 2, 3, 31, 32, 33, 64, 65, 150):
            order = [(n, k) for n, k in in_order(200) if not 20 <= n < 20 + gap]
            order = [x for x in order if x != (20 + gap, 0)]  # and it goes on in the middle of a picture
            got = join([feed(k, FIRST + n, s[k][n]) for n, k in order])
            assert all(rc == GIVE for rc, _ in got), (bits, gap)
            check_buffer([au for _, au in got])


def test_strip_gone_for_long():
    """A strip whose last picture is too far back to be named waits for its keyframe; the others never notice."""
    s = four(7, 30, apart=False, poc_bits=16, slices=1)
    far = 9000
    order = [(n, k) for n, k in in_order(10)] + [(n, k) for n in range(10, far) for k in (0, 2, 3)] + [(far, 1), (far + 1, 0), (far + 2, 1)]
    au = lambda n, k: s[k][0] if (n, k) == (far + 2, 1) else s[k][n if n < 10 else 10 + n % 20]
    got = join([feed(k, FIRST + n, au(n, k)) for n, k in order], program=PLAIN)
    assert [x for x, (rc, _) in zip(order, got) if rc != GIVE] == [(far, 1)]
    check_buffer([x for rc, x in got if rc == GIVE])


def test_not_taken():
    """What the decoder refused must never be named, and a parameter set that went with it has to come again."""
    s = four(8)
    order = in_order(24)
    for refused in ({(0, 0)}, {(0, 2)}, {(6, 1)}, {(6, 1), (6, 2), (7, 1)}):
        again = [((FIRST + n), k) for n, k in order]
        records, kept = [], []
        for (n, k), (p, _) in zip(order, again):
            records.append(feed(k, p, s[k][n]))
            if (n, k) in refused:
                records.append(b"N")
        got = join(records)
        kept = [au for x, (rc, au) in zip(order, got) if rc == GIVE and x not in refused]
        check_buffer(kept)
        begins = {0: 5, 2: 11}
        for (n, k), (rc, _) in zip(order, got):
            waits = (0, 0) in refused and (n, k) != (0, 0) and n < {0: 5, 1: 8, 2: 11, 3: 14}[k]
            waits = waits or ((0, 2) in refused and k == 2 and 0 < n < begins[2])
            assert rc == (WAIT if waits else GIVE), (refused, n, k, rc)


def test_reset_and_new_settings():
    """A new beginning: with an IDR picture and all parameter sets, after a reset or when strip 0 comes with another SPS."""
    a, b = four(9, sao=0), four(10, sao=1, w=640)
    for between in ([b"R"], []):
        records = [feed(k, FIRST + n, a[k][n]) for n, k in in_order(6)] + between + [feed(k, 100 + n, b[k][n]) for n, k in in_order(6)]
        got = join(records)
        assert all(rc == GIVE for rc, _ in got)
        assert [ref.nal_type(x) for x in ref.nals(got[24][1])] == [32, 33, 34, 19]
        check_buffer([au for _, au in got])
        check_buffer([au for _, au in got[24:]])
    # one strip alone with other settings is not joined
    a, b = (four(seed, sao=sao, w=640, h=192, crop=0) for seed, sao in ((9, 0), (10, 1)))
    got = join([feed(k, FIRST, a[k][0]) for k in range(3)] + [feed(3, FIRST, b[3][0]), feed(0, FIRST + 1, a[0][1])])
    assert [rc for rc, _ in got] == [GIVE, GIVE, GIVE, BAD, GIVE] and b"another SPS" in got[3][1]
    # nor one of another height, also if only the window tells them apart
    for h, crop in ((176, 0), (192, 16)):
        a, b = four(11, w=1280, h=h, crop=crop), four(11, w=1280, h=192, crop=0)
        got = join([feed(k, FIRST, a[k][0]) for k in range(3)] + [feed(3, FIRST, b[3][0])])
        assert [rc for rc, _ in got] == [GIVE, GIVE, GIVE, BAD] and b"same size" in got[3][1], got[3]


def test_refusals():
    rng = random.Random(1)
    plain = dict(sets=1, slices=1, refs=1, lists=0, wpp=1, dependent=1)
    s = Settings(rng, **plain)
    sets = [s.vps(), s.sps(), s.pps()]
    key, p = s.slice(0, 0, 0, 2, 19), s.slice(1, 0, 1, 1, 1)
    begin = feed(0, FIRST, ref.annexb(sets + [key]))

    def last(*units):
        got = join([begin, feed(0, FIRST + 1, ref.annexb(units)), feed(0, FIRST + 2, ref.annexb([p]))])
        assert got[0][0] == GIVE and got[2][0] == GIVE, "a refusal must not stop what comes after"
        return got[1]

    assert last(p)[0] == GIVE
    for why, units in (
        (b"no picture", []), (b"no picture", sets), (b"B slices", [s.slice(1, 0, 1, 0, 1)]), (b"no parameter sets", [s.slice(1, 0, 1, 1, 1, pps_id=9)]),
        (b"another reference", [s.slice(1, 0, 1, 1, 1, delta=2)]), (b"not one whole picture", [p, p]), (b"not one whole picture", [s.slice(1, 1, 1, 1, 1)]),
        (b"broken", [s.slice(1, 0, 1, 1, 19)]), (b"not known", [b"\x03\x01" + p[2:]]), (b"not known", [b"\x14\x01" + p[2:]]), (b"", [p[:3]]),
    ):
        rc, said = last(*units)
        assert rc == BAD and why in said, (why, rc, said)


def test_garbage():
    """Bits turned over, ends cut off, units left out: no step outside the buffers, and the output still fits the decoder's buffer."""
    rng = random.Random(2)
    given = 0
    for seed in range(120):
        s, records = four(seed, 12), []
        for n, k in in_order(12):
            au = bytearray(s[k][n])
            what = rng.randrange(6)
            if what == 0:
                for _ in range(rng.choice((1, 3, 20))):
                    au[rng.randrange(min(len(au), 150))] ^= 1 << rng.randrange(8)
            elif what == 1:
                del au[rng.randrange(len(au)):]
            elif what == 2:
                au = bytearray(rng.choice((b"", b"\0\0\1", b"\0\0\1\x42", b"\0\0\1\x42\1" + b"\0" * 9000, b"\0\0\1\x44\1" + b"\xff" * 9000, b"\0\0\1\x02\1" + b"\0" * 900)))
            records.append(feed(k, rng.choice((FIRST + n, FIRST + n, FIRST + n, rng.randrange(1 << 64))), bytes(au)))
            if rng.randrange(20) == 0:
                records.append(rng.choice((b"N", b"R")))
        given += sum(rc == GIVE for rc, _ in join(records))
    assert given > 200, given


# ---- with ffmpeg ----

N = 48


def joined(strips, order, hold=0, refused=(), rate=None):
    """-> what one decoder makes of it, by picture and strip"""
    records = [feed(k, FIRST + n, strips[k][n]) + (b"N" if (n, k) in refused else b"") for n, k in order]
    got = [(x, au) for x, (rc, au) in zip(order, join(records, len(strips), hold, rate=rate)) if rc == GIVE and x not in refused]
    pictures, err = decode(b"".join(au for _, au in got))
    assert err == "" and len(pictures) == len(got), (len(pictures), len(got), err)
    return {x: p for (x, _), p in zip(got, pictures)}


def real_decoder():
    for name, film, extra in (("one keyframe", FILMS["hd90"], lambda k: "keyint=1000"),
                              ("keyframes apart", FILMS["480"], lambda k: f"keyint={20 + 3 * k}:min-keyint={20 + 3 * k}"),
                              ("intra refresh", FILMS["720"], lambda k: "intra-refresh=1:keyint=30"),
                              ("two strips", FILMS["hd90x2"], lambda k: f"keyint={20 + 3 * k}"),
                              ("shared rows", FILMS["hd90s"], lambda k: f"keyint={20 + 3 * k}"),
                              ("coded as 256 rows", FILMS["hd90s"], lambda k: f"min-cu-size=32:keyint={20 + 3 * k}"),
                              ("three strips", FILMS["480x3"], lambda k: f"keyint={20 + 3 * k}")):
        count = len(film.tops)
        strips = [ref.split(encode(film, k, N, 8.0, extra(k))) for k in range(count)]
        alone = [decode(b"".join(s))[0] for s in strips]
        whole = in_order(N, count)
        right = {(n, k): alone[k][n] for n, k in whole}
        assert all(len(a) == N for a in alone) and len(set(right.values())) == count * N
        differs = lambda got: {x for x in got if got[x] != right[x]}
        if name.startswith("coded"):
            w = ref.Sps(next(x for x in ref.nals(strips[0][0]) if ref.nal_type(x) == ref.SPS))
            assert (w.w, w.h) == (1600, 256), "this film is to have a conformance window"

        m = ref.Merger(count)
        twin = [m.feed(FIRST + n, k, strips[k][n]) for n, k in whole]
        assert [au for _, au in join([feed(k, FIRST + n, strips[k][n]) for n, k in whole], count)] == twin, name + ": other bytes than the reference"
        got = joined(strips, whole)
        assert len(got) == count * N and not differs(got), name

        if name == "one keyframe":
            for rate, level in ((90, "123"), (120, "150")):
                au = join([feed(0, FIRST, strips[0][0])], count, rate=rate)[0][1]
                log = ffmpeg("-v", "info", "-f", "hevc", "-i", "-", "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-", data=au)[1]
                assert [x.split()[-1] for x in log.splitlines() if "general_level_idc" in x][:2] == [level] * 2, "FFmpeg reads another level"
                assert joined(strips, whole, rate=rate) == got, name + ": the level must change no picture"
            assert joined(strips, whole, rate=0) == got

        late = list(whole)
        for n, k, by in ((9, 1, 2), (17, 0, 3), (25, count - 1, 2), (33, 1, 1)):  # not further than behind its own next one
            i = late.index((n, k))
            late.insert(i + min(by, count - 1), late.pop(i))
        got = joined(strips, late)
        assert len(got) == count * N and not differs(got), name + ": late strips"

        gone = (10, min(2, count - 1))
        got = joined(strips, [x for x in whole if x != gone])
        off = differs(got)
        assert off and {k for _, k in off} == {gone[1]} and min(n for n, _ in off) == 11, name + ": a lost strip harms itself only"
        assert differs(joined(strips, whole, refused={gone})) == off, name + ": refused by the decoder is the same as lost"
        if name == "keyframes apart":
            assert max(n for n, _ in off) == 25, "clean again from its keyframe on"
            got = joined(strips, [x for x in whole if x != (10, 2)], hold=1)
            assert not differs(got) and set(whole) - set(got) == {(n, 2) for n in range(10, 26)}
        print(f"  {name}: {film.width}x{film.height} from {film.tops}, {count * N} pictures the same", flush=True)

    # an outage longer than the order count of x265 can tell (8 bits: 32 pictures of four strips)
    film = FILMS["480"]
    strips = [ref.split(encode(film, k, N, 3.0, f"keyint={44 + k}:min-keyint={44 + k}")) for k in range(4)]
    assert ref.Buffer().take(strips[0][0]) and ref.Sps(ref.nals(strips[0][0])[1]).poc_bits == 8
    alone = [decode(b"".join(s))[0] for s in strips]
    got = joined(strips, [(n, k) for n, k in in_order(N) if not 4 <= n < 40])
    assert all(got[n, k] == alone[k][n] for n, k in got if n < 4 or n >= 44 + k)

    m = ref.Merger(4, wrong_reference=True)
    strips = [ref.split(encode(film, k, N, 3.0, "keyint=1000")) for k in range(4)]
    wrong = decode(b"".join(m.feed(n, k, strips[k][n]) for n, k in in_order(N)))[0]
    assert wrong[9] != decode(b"".join(strips[1]))[0][2], "a wrong reference would not be noticed"


for name, test in list(globals().items()):
    if name.startswith("test_"):
        test()
        print(name + ": ok", flush=True)
if have_encoder():
    real_decoder()
    print("one real decoder: ok", flush=True)
elif os.environ.get("CI"):
    sys.exit("ffmpeg with libx265 is missing: CI installs it")
else:
    print("SKIPPED: the strips through a real decoder (no ffmpeg with libx265 here)", flush=True)
