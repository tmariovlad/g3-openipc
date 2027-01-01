#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""service/oipc_join.c against its Python twin (oipc_join_ref.py), a model of the decoder's buffer, and a real decoder.

usage: oipc_join_test.py JOIN_STRIPS JOIN_STRIPS_WITH_SANITIZERS
The streams are made here, with every header field that the joiner has to understand. With ffmpeg and libx265 in the PATH real ones are
joined as well, and decoded by one decoder: all four strips must come out as from a decoder of their own, byte for byte.
"""
import os
import random
import shutil
import struct
import subprocess
import sys

import oipc_join_ref as ref

PLAIN, CHECKED = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
GIVE, WAIT, LATE, BAD = 1, 0, -1, -2
FIRST = 7  # the number of the first picture


def feed(strip, picture, au):
    return b"F" + struct.pack(">BQI", strip, picture, len(au)) + au


def join(records, strips=4, hold=0, program=None):
    """-> [(result, bytes)] for each fed access unit"""
    r = subprocess.run([program or CHECKED, str(strips), str(hold)], input=b"".join(records), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert r.returncode == 0, r.stderr.decode(errors="replace")
    out, at = [], 0
    while at < len(r.stdout):
        rc, n = struct.unpack_from(">bI", r.stdout, at)
        out.append((rc, r.stdout[at + 5:at + 5 + n]))
        at += 5 + n
    return out


# ---- streams made here ----

class Settings:
    """One way to code: everything random that the headers can say."""

    def __init__(self, rng, **fixed):
        self.__dict__.update(
            w=rng.choice((64, 640, 1280, 1600)), h=rng.choice((64, 192, 232)), sub=rng.choice((0, 0, 2)), sps_id=rng.choice((0, 0, 3)),
            pps_id=rng.choice((0, 0, 5)), poc_bits=rng.choice((4, 8, 16)), dpb=rng.choice((1, 2, 6)), each=rng.randrange(2),
            ctb=rng.choice((4, 5, 6)), scaling=rng.randrange(3), sao=rng.randrange(2), pcm=rng.randrange(2), sets=rng.choice((0, 1, 2, 5)),
            tmvp=rng.randrange(2), crop=rng.randrange(2), vui=rng.randrange(2), dependent=rng.randrange(2), output=rng.randrange(2),
            extra=rng.choice((0, 0, 2)), cabac=rng.randrange(2), refs=rng.choice((1, 1, 3)), chroma_qp=rng.randrange(2), wpp=rng.randrange(2),
            across=rng.randrange(2), dbf=rng.randrange(2), dbf_override=rng.randrange(2), dbf_off=rng.randrange(2), lists=rng.randrange(2),
            slices=rng.choice((1, 1, 1, 3)), pps_scaling=rng.randrange(2), escape=rng.randrange(2))
        self.__dict__.update(fixed)
        self.rng = rng

    def header(self, t):
        w = ref.Writer()
        w.u(t << 9 | 1, 16)
        return w

    def done(self, w):
        w.trail()
        return ref.escape(w.bytes())

    def scaling_list(self, w):
        for size in range(4):
            for _ in range(0, 6, 3 if size == 3 else 1):
                if self.rng.randrange(2):
                    w.u(0, 1)
                    w.ue(0)
                    continue
                w.u(1, 1)
                if size > 1:
                    w.se(self.rng.randrange(-7, 200))
                for _ in range(min(64, 1 << 4 + 2 * size)):
                    w.se(self.rng.randrange(-128, 128))

    def vps(self):
        w = self.header(ref.VPS)
        w.u(0x0C01FFFF, 32)
        w.u(self.rng.randrange(1 << 16), 16)
        return self.done(w)

    def sps(self):
        w = self.header(ref.SPS)
        w.u(0, 4)
        w.u(self.sub, 3)
        w.u(1, 1)
        w.u(0x01600000 if self.escape else 0x01611111, 32)  # with zeros: the emulation prevention has work
        w.u(0x900000 if self.escape else 0x911111, 32)
        w.u(0, 24)
        w.u(93, 8)
        for _ in range(self.sub):
            w.u(3, 2)
        if self.sub:
            w.u(0, 2 * (8 - self.sub))
        for _ in range(self.sub):
            w.u(1, 88)
            w.u(60, 8)
        w.ue(self.sps_id)
        w.ue(1)
        w.ue(self.w)
        w.ue(self.h)
        w.u(self.crop, 1)
        if self.crop:
            for v in (0, 0, 0, 4):
                w.ue(v)
        w.ue(0)
        w.ue(0)
        w.ue(self.poc_bits - 4)
        w.u(self.each, 1)
        for _ in range(self.sub + 1 if self.each else 1):
            w.ue(self.dpb)
            w.ue(0)
            w.ue(2)
        w.ue(0)
        w.ue(self.ctb - 3)
        for v in (0, 3, 1, 1):
            w.ue(v)
        w.u(self.scaling > 0, 1)
        if self.scaling:
            w.u(self.scaling > 1, 1)
            if self.scaling > 1:
                self.scaling_list(w)
        w.u(1, 1)
        w.u(self.sao, 1)
        w.u(self.pcm, 1)
        if self.pcm:
            w.u(0x77, 8)
            w.ue(0)
            w.ue(1)
            w.u(1, 1)
        w.ue(self.sets)
        self.own = []
        for i in range(self.sets):
            self.own.append(self.put_set(w, i))
        w.u(0, 1)
        w.u(self.tmvp, 1)
        w.u(1, 1)
        w.u(self.vui, 1)
        if self.vui:
            w.u(0, 30)
            w.u(1, 9)
        w.u(0, 1)
        return self.done(w)

    def put_set(self, w, i):
        """Set 0 is the picture before; the others say the same and more, some by way of the set before them."""
        if i == 0:
            out = [(-1, 1)]
        elif i % 2:
            w.u(1, 1)  # from the set before, moved by -1, which gives (-2) and (-1)
            w.u(1, 1)
            w.ue(0)
            for _ in self.own[i - 1]:
                w.u(0, 1)
                w.u(0, 1)
            w.u(1, 1)
            return [(-1, 1)]
        else:
            w.u(0, 1)
            out = [(-1, 1), (-3, 0), (4, 0)]
        w.ue(sum(d < 0 for d, _ in out))
        w.ue(sum(d > 0 for d, _ in out))
        before = 0
        for d, used in out:
            before = 0 if d > 0 > before else before
            w.ue(abs(d - before) - 1)
            w.u(used, 1)
            before = d
        return out

    def pps(self):
        w = self.header(ref.PPS)
        w.ue(self.pps_id)
        w.ue(self.sps_id)
        w.u(self.dependent, 1)
        w.u(self.output, 1)
        w.u(self.extra, 3)
        w.u(1, 1)
        w.u(self.cabac, 1)
        w.ue(self.refs - 1)
        w.ue(0)
        w.se(-3)
        w.u(0, 2)
        w.u(1, 1)
        w.ue(1)
        w.se(2)
        w.se(-2)
        w.u(self.chroma_qp, 1)
        w.u(0, 3)
        w.u(0, 1)
        w.u(self.wpp, 1)
        w.u(self.across, 1)
        w.u(self.dbf, 1)
        if self.dbf:
            w.u(self.dbf_override, 1)
            w.u(self.dbf_off, 1)
            if not self.dbf_off:
                w.se(1)
                w.se(-1)
        w.u(self.pps_scaling, 1)
        if self.pps_scaling:
            self.scaling_list(w)
        w.u(self.lists, 1)
        w.ue(0)
        w.u(0, 2)
        return self.done(w)

    def slice(self, n, at, since_idr, kind, nal, **odd):
        """Slice number `at` of picture n. `odd`: what the joiner must refuse"""
        w, key = self.header(nal), nal in (19, 20)
        w.u(at == 0, 1)
        if nal >= 16:
            w.u(0, 1)
        w.ue(odd.get("pps_id", self.pps_id))
        if at:
            if self.dependent:
                w.u(0, 1)
            size = 1 << self.ctb
            bits = ref.log2_up(((self.w + size - 1) // size) * ((self.h + size - 1) // size))
            w.u(min(at, (1 << bits) - 1), bits)
        w.u(0, self.extra)
        w.ue(kind)
        if self.output:
            w.u(1, 1)
        if not key:
            w.u(since_idr & (1 << self.poc_bits) - 1, self.poc_bits)
            if self.sets and "delta" not in odd:
                w.u(1, 1)
                w.u(n % self.sets, ref.log2_up(self.sets))
            else:
                w.u(0, 1)
                if self.sets:
                    w.u(0, 1)
                w.ue(1)
                w.ue(0)
                w.ue(odd.get("delta", 1) - 1)
                w.u(1, 1)
            if self.tmvp:
                w.u(1, 1)
        if self.sao:
            w.u(n % 2, 1)
            w.u(at % 2, 1)
        if kind == 1:
            w.u(self.refs != 1, 1)
            if self.refs != 1:
                w.ue(0)
            if self.cabac:
                w.u(1, 1)
            w.ue(2)
        w.se(n % 9 - 4)
        if self.chroma_qp:
            w.se(1)
            w.se(-1)
        off = self.dbf and self.dbf_off
        if self.dbf and self.dbf_override:
            w.u(n % 3 == 0, 1)
            if n % 3 == 0:
                off = n % 2
                w.u(off, 1)
                if not off:
                    w.se(2)
                    w.se(-2)
        if self.across and ((self.sao and (n % 2 or at % 2)) or not off):
            w.u(1, 1)
        if self.wpp:
            w.ue(0)
        w.trail()
        # coded data with zeros: after the header, emulation prevention has to begin anew
        data = bytes(self.rng.choice((0, 0, 0, 1, 2, 3, 77, 255)) for _ in range(self.rng.choice((3, 40, 900)))) + b"\x80"
        return ref.escape(w.bytes() + data)

    def stream(self, pictures, keys):
        """-> access units; `keys`: at these pictures a keyframe. Some of them are CRA pictures, which have an order count"""
        sets = [self.vps(), self.sps(), self.pps()]
        out, idr = [], 0
        for n in range(pictures):
            key = n in keys
            nal = (19 if n % 2 == 0 else 21) if key else 1
            idr = n if nal == 19 else idr
            kinds = [2] * self.slices if key else [2 if self.slices > 1 and (n + k) % 4 == 0 else 1 for k in range(self.slices)]
            units = (sets if key else []) + [b"\x4e\x01\x05\x01\x11\x80"] * (n % 5 == 1)  # with an SEI now and then
            out.append(ref.annexb(units + [self.slice(n, k, n - idr, kind, nal) for k, kind in enumerate(kinds)]))
        return out


def four(seed, pictures=24, apart=True, **fixed):
    """Four strips with the same settings, their later keyframes at different times"""
    rng = random.Random(seed)
    s = Settings(rng, **fixed)
    sets = (s.vps(), s.sps(), s.pps())
    s.vps, s.sps, s.pps = (lambda x=x: x for x in sets)
    return [s.stream(pictures, {0} | ({5 + 3 * k, 14 + 2 * k} if apart else set())) for k in range(4)]


def in_order(pictures, strips=4):
    return [(n, k) for n in range(pictures) for k in range(strips)]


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
        s = four(seed)[:strips]
        rng = random.Random(seed)
        order = in_order(24, strips)
        if seed % 3 == 1:
            order = [x for x in order if x[0] == 0 or rng.random() > 0.04]
        if seed % 3 == 2 and strips == 4:  # late: behind up to two later strips
            order = [x for _, x in sorted((i + (rng.choice((0, 0, 0, 2.5)) if x[0] else 0), x) for i, x in enumerate(order))]
        m, want = ref.Merger(strips), []
        got = join([feed(k, FIRST + n, s[k][n]) for n, k in order], strips)
        for (n, k), (rc, au) in zip(order, got):
            want = m.feed(FIRST + n, k, s[k][n])
            assert rc == (GIVE if want else WAIT), (seed, n, k, rc, au)
            assert au == want, (seed, n, k)
            seen[rc] = seen.get(rc, 0) + 1
        check_buffer([au for rc, au in got if rc == GIVE])
    assert seen[GIVE] > 10000, seen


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
    got = join([feed(k, FIRST, a[k][0]) for k in range(3)] + [feed(3, FIRST, b[3][0]), feed(0, FIRST + 1, a[0][1])])
    assert [rc for rc, _ in got] == [GIVE, GIVE, GIVE, BAD, GIVE] and b"another SPS" in got[3][1]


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
                au = bytearray(rng.choice((b"", b"\0\0\1", b"\0\0\1\x42", b"\0\0\1\x42\1" + b"\0" * 3000, b"\0\0\1\x44\1" + b"\xff" * 2000, b"\0\0\1\x02\1" + b"\0" * 900)))
            records.append(feed(k, rng.choice((FIRST + n, FIRST + n, FIRST + n, rng.randrange(1 << 64))), bytes(au)))
            if rng.randrange(20) == 0:
                records.append(rng.choice((b"N", b"R")))
        given += sum(rc == GIVE for rc, _ in join(records))
    assert given > 200, given


# ---- with ffmpeg ----

W, ROWS, CODED, N = 640, 448, 136, 48
TOPS = (0, 104, 208, 312)
X265 = "bframes=0:ref=1:no-weightp=1:scenecut=0:open-gop=0:wpp=0:pmode=0:frame-threads=1:repeat-headers=1:info=0:log-level=error"


def ffmpeg(*args, data=None):
    r = subprocess.run(["ffmpeg", "-hide_banner", "-v", "warning", "-y", *args], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.stdout, r.stderr.decode(errors="replace")


def every_picture():
    """The option under which ffmpeg passes each picture on once: renamed in 5.1, and the old name is gone in newer ones."""
    return ["-fps_mode", "passthrough"] if "-fps_mode" in ffmpeg("-h", "full")[0].decode(errors="replace") else ["-vsync", "passthrough"]


def decode(stream):
    raw, err = ffmpeg("-threads", "1", "-f", "hevc", "-i", "-", *every_picture(), "-pix_fmt", "yuv420p", "-f", "rawvideo", "-", data=stream)
    size = W * CODED * 3 // 2
    err = "\n".join(x for x in err.splitlines() if "deprecated" not in x and "Timestamps are unset" not in x)
    return [raw[i:i + size] for i in range(0, len(raw), size)], err


def encode(k, extra="keyint=1000"):
    """Strip k of a moving, noisy picture"""
    src = f"testsrc2=size={W}x{ROWS}:rate=90,noise=alls=12:allf=t:all_seed=7,rotate=0.02*n:ow=iw:oh=ih,crop={W}:{CODED}:0:{TOPS[k]},format=yuv420p"
    out, err = ffmpeg("-f", "lavfi", "-i", src, "-frames:v", str(N), "-c:v", "libx265", "-preset", "fast", "-b:v", "3M", "-x265-params", X265 + ":" + extra,
                      "-f", "hevc", "-")
    assert out, err
    return ref.split(out)


def joined(strips, order, hold=0, refused=()):
    """-> what one decoder makes of it, by picture and strip"""
    records = [feed(k, FIRST + n, strips[k][n]) + (b"N" if (n, k) in refused else b"") for n, k in order]
    got = [(x, au) for x, (rc, au) in zip(order, join(records, hold=hold)) if rc == GIVE and x not in refused]
    pictures, err = decode(b"".join(au for _, au in got))
    assert err == "" and len(pictures) == len(got), (len(pictures), len(got), err)
    return {x: p for (x, _), p in zip(got, pictures)}


def real_decoder():
    for name, extra in (("one keyframe", ["keyint=1000"] * 4), ("keyframes apart", [f"keyint={20 + 3 * k}:min-keyint={20 + 3 * k}" for k in range(4)]),
                        ("intra refresh", ["intra-refresh=1:keyint=30"] * 4)):
        strips = [encode(k, e) for k, e in enumerate(extra)]
        alone = [decode(b"".join(s))[0] for s in strips]
        right = {(n, k): alone[k][n] for n, k in in_order(N)}
        assert all(len(a) == N for a in alone) and len(set(right.values())) == 4 * N
        whole = in_order(N)
        differs = lambda got: {x for x in got if got[x] != right[x]}

        m = ref.Merger(4)
        twin = [m.feed(FIRST + n, k, strips[k][n]) for n, k in whole]
        assert [au for _, au in join([feed(k, FIRST + n, strips[k][n]) for n, k in whole])] == twin, name + ": other bytes than the reference"
        got = joined(strips, whole)
        assert len(got) == 4 * N and not differs(got), name

        late = list(whole)
        for n, k, by in ((9, 1, 2), (17, 0, 3), (25, 2, 2), (33, 3, 1)):  # the last two: behind strips of the next picture
            i = late.index((n, k))
            late.insert(i + by, late.pop(i))
        got = joined(strips, late)
        assert len(got) == 4 * N and not differs(got), name + ": late strips"

        got = joined(strips, [x for x in whole if x != (10, 2)])
        off = differs(got)
        assert off and {k for _, k in off} == {2} and min(n for n, _ in off) == 11, name + ": a lost strip harms itself only"
        assert differs(joined(strips, whole, refused={(10, 2)})) == off, name + ": refused by the decoder is the same as lost"
        if name == "keyframes apart":
            assert max(n for n, _ in off) == 25, "clean again from its keyframe on"
            got = joined(strips, [x for x in whole if x != (10, 2)], hold=1)
            assert not differs(got) and set(whole) - set(got) == {(n, 2) for n in range(10, 26)}
        print(f"  {name}: {4 * N} pictures the same", flush=True)

    # an outage longer than the order count of x265 can tell (8 bits: 32 pictures of four strips)
    strips = [encode(k, f"keyint={44 + k}:min-keyint={44 + k}") for k in range(4)]
    assert ref.Buffer().take(strips[0][0]) and ref.Sps(ref.nals(strips[0][0])[1]).poc_bits == 8
    alone = [decode(b"".join(s))[0] for s in strips]
    got = joined(strips, [(n, k) for n, k in in_order(N) if not 4 <= n < 40])
    assert all(got[n, k] == alone[k][n] for n, k in got if n < 4 or n >= 44 + k)

    m = ref.Merger(4, wrong_reference=True)
    strips = [encode(k) for k in range(4)]
    wrong = decode(b"".join(m.feed(n, k, strips[k][n]) for n, k in in_order(N)))[0]
    assert wrong[9] != decode(b"".join(strips[1]))[0][2], "a wrong reference would not be noticed"


for name, test in list(globals().items()):
    if name.startswith("test_"):
        test()
        print(name + ": ok", flush=True)
if shutil.which("ffmpeg") and b"libx265" in ffmpeg("-encoders")[0]:
    real_decoder()
    print("one real decoder: ok", flush=True)
elif os.environ.get("CI"):
    sys.exit("ffmpeg with libx265 is missing: CI installs it")
else:
    print("SKIPPED: the strips through a real decoder (no ffmpeg with libx265 here)", flush=True)
