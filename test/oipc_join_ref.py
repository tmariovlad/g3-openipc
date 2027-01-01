# SPDX-License-Identifier: AGPL-3.0-or-later
"""The strips' H.265 streams made into one, written in Python to be compared with service/oipc_join.c, and a reader for the result.

Picture n of strip k gets the order count strips * n + k and names as reference the picture of its own strip that was handed on last. The
others that are still needed are listed as "kept, not used". The first picture stays an IDR; later keyframes of a strip become
ordinary pictures with intra slices, or they would throw the other strips' references away. VPS and SPS state the level of all strips together.

It knows neither long outages nor refused pictures: for those the test checks the C program's output with `Buffer`, a model of what the
decoder holds.
"""
import math

KEEP = 5  # pictures in the decoder: one per strip, and the one that is being decoded
VPS, SPS, PPS = 32, 33, 34
START = b"\0\0\0\1"


def nals(s):
    out = []
    i = s.find(b"\0\0\1")
    while i >= 0:
        j = s.find(b"\0\0\1", i + 3)
        out.append((s[i + 3:j] if j >= 0 else s[i + 3:]).rstrip(b"\0"))
        i = j
    return out


def annexb(units):
    return b"".join(START + x for x in units)


def nal_type(x):
    return x[0] >> 1 & 63


def unescape(x):
    out, z = bytearray(), 0
    for b in x:
        if z >= 2 and b == 3:
            z = 0
            continue
        out.append(b)
        z = z + 1 if b == 0 else 0
    return bytes(out)


def escape(x):
    out, z = bytearray(), 0
    for b in x:
        if z >= 2 and b <= 3:
            out.append(3)
            z = 0
        out.append(b)
        z = z + 1 if b == 0 else 0
    return bytes(out)


class Reader:
    def __init__(self, b, at=0):
        self.b, self.v, self.n, self.at = b, int.from_bytes(b, "big"), 8 * len(b), at

    def u(self, n):
        if self.at + n > self.n:
            raise ValueError("header runs past its end")
        r = self.v >> self.n - self.at - n & (1 << n) - 1
        self.at += n
        return r

    def ue(self):
        z = 0
        while not self.u(1):
            z += 1
            if z > 32:
                raise ValueError("bad number")
        return (1 << z) - 1 + self.u(z)

    def se(self):
        k = self.ue()
        return (k + 1) // 2 if k & 1 else -(k // 2)


class Writer:
    def __init__(self):
        self.s = []

    def u(self, v, n):
        assert 0 <= v < 1 << n
        self.s.append(format(v, f"0{n}b") if n else "")

    def ue(self, v):
        b = format(v + 1, "b")
        self.s.append("0" * (len(b) - 1) + b)

    def se(self, v):
        self.ue(2 * v - 1 if v > 0 else -2 * v)

    def copy(self, r, a, b):
        self.u(r.v >> r.n - b & (1 << b - a) - 1, b - a)

    def trail(self):
        n = sum(map(len, self.s))
        self.u(1 << 7 - n % 8, 8 - n % 8)

    def bytes(self):
        s = "".join(self.s)
        assert len(s) % 8 == 0
        return int(s, 2).to_bytes(len(s) // 8, "big")


def copy_to_stop_bit(w, r, a):
    end = r.n
    while not r.v >> r.n - end & 1:
        end -= 1
    w.copy(r, a, end - 1)
    w.trail()


LEVELS = (  # 30 times the level, samples in a picture, samples in a second
    (30, 36864, 552960), (60, 122880, 3686400), (63, 245760, 7372800), (90, 552960, 16588800), (93, 983040, 33177600), (120, 2228224, 66846720),
    (123, 2228224, 133693440), (150, 8912896, 267386880), (153, 8912896, 534773760), (156, 8912896, 1069547520), (180, 35651584, 1069547520),
    (183, 35651584, 2139095040), (186, 35651584, 4278190080))


def level_for(w, h, per_second):
    return next(idc for idc, picture, second in LEVELS if w * h <= picture and w * h * per_second <= second and max(w, h) ** 2 <= 8 * picture)


def put_dpb(w, dpb):
    """Room for every strip's reference and no waiting for pictures out of order"""
    for d, _, _ in dpb:
        w.ue(max(d, KEEP - 1))
        w.ue(0)
        w.ue(0)


def with_level(r, at, level):
    """A reader of the same with another byte there"""
    b = bytearray(r.b)
    b[at] = level
    return Reader(bytes(b), r.at)


def merged_vps(nal, level):
    r = Reader(unescape(nal), 28)
    sub = r.u(3)
    r.u(17)
    read_ptl(r, sub)
    each = r.u(1)
    at = r.at
    dpb = [(r.ue(), r.ue(), r.ue()) for _ in range(sub + 1 if each else 1)]
    w, r = Writer(), with_level(r, 17, level)
    w.copy(r, 0, at)
    put_dpb(w, dpb)
    copy_to_stop_bit(w, r, r.at)
    return escape(w.bytes())


def read_ptl(r, sub):
    r.u(96)
    present = [(r.u(1), r.u(1)) for _ in range(sub)]
    if sub:
        r.u(2 * (8 - sub))
    for profile, level in present:
        r.u(88 * profile + 8 * level)


def read_scaling(r):
    for s in range(4):
        for _ in range(0, 6, 3 if s == 3 else 1):
            if not r.u(1):
                r.ue()
                continue
            if s > 1:
                r.se()
            for _ in range(min(64, 1 << 4 + 2 * s)):
                r.se()


def read_rps(r, i, sets, in_slice=False):
    """A short-term reference picture set -> [(delta, used)], nearest first, those before the picture first"""
    if i and r.u(1):
        k = i - 1 - (r.ue() if in_slice else 0)
        sign = r.u(1)
        d = (1 - 2 * sign) * (r.ue() + 1)
        out = []
        for x, _ in sets[k] + [(0, 1)]:
            used = r.u(1)
            if (used or r.u(1)) and x + d:
                out.append((x + d, used))
        return sorted([x for x in out if x[0] < 0], reverse=True) + sorted(x for x in out if x[0] > 0)
    counts = r.ue(), r.ue()
    out = []
    for count, sign in zip(counts, (-1, 1)):
        d = 0
        for _ in range(count):
            d += sign * (r.ue() + 1)
            out.append((d, r.u(1)))
    return out


class Sps:
    def __init__(self, nal):
        r = self.r = Reader(unescape(nal), 16)
        r.u(4)
        sub = r.u(3)
        r.u(1)
        read_ptl(r, sub)
        self.id = r.ue()
        self.chroma = r.ue()
        self.planes = r.u(1) if self.chroma == 3 else 0
        self.w, self.h = r.ue(), r.ue()
        if r.u(1):
            for _ in range(4):
                r.ue()
        r.ue()
        r.ue()
        self.poc_bits = r.ue() + 4
        each = r.u(1)
        self.dpb_at = r.at
        self.dpb = [(r.ue(), r.ue(), r.ue()) for _ in range(sub + 1 if each else 1)]
        self.dpb_end = r.at
        self.ctb = r.ue() + 3 + r.ue()
        for _ in range(4):
            r.ue()
        if r.u(1) and r.u(1):
            read_scaling(r)
        r.u(1)
        self.sao = r.u(1)
        if r.u(1):
            r.u(8)
            r.ue()
            r.ue()
            r.u(1)
        self.sets = []
        for i in range(r.ue()):
            self.sets.append(read_rps(r, i, self.sets))
        if r.u(1):
            raise ValueError("long-term references")
        self.tmvp = r.u(1)
        size = 1 << self.ctb
        self.ctbs = ((self.w + size - 1) // size) * ((self.h + size - 1) // size)

    def merged(self, per_second=0):
        """As the one decoder gets it; `per_second`: how many strips, 0 leaves the level alone"""
        self.level = self.r.b[14]
        if per_second:
            self.level = max(self.level, level_for(self.w, self.h, per_second))
        w, r = Writer(), with_level(self.r, 14, self.level)
        w.copy(r, 0, self.dpb_at)
        put_dpb(w, self.dpb)
        copy_to_stop_bit(w, r, self.dpb_end)
        return escape(w.bytes())


class Pps:
    def __init__(self, nal):
        r = self.r = Reader(unescape(nal), 16)
        self.id = r.ue()
        self.after_id = r.at
        self.sps = r.ue()
        self.dependent, self.output, self.extra, _, self.cabac = r.u(1), r.u(1), r.u(3), r.u(1), r.u(1)
        self.refs = r.ue() + 1
        r.ue()
        r.se()
        r.u(2)
        if r.u(1):
            r.ue()
        r.se()
        r.se()
        self.chroma_qp = r.u(1)
        self.weighted = r.u(1)
        r.u(2)
        if r.u(1):
            raise ValueError("tiles")
        self.wpp = r.u(1)
        self.across = r.u(1)
        self.dbf_override = self.dbf_off = 0
        if r.u(1):
            self.dbf_override, self.dbf_off = r.u(1), r.u(1)
            if not self.dbf_off:
                r.se()
                r.se()
        if r.u(1):
            read_scaling(r)
        self.lists = r.u(1)
        r.ue()
        self.ext = r.u(1)

    def renamed(self, k):
        w = Writer()
        w.copy(self.r, 0, 16)
        w.ue(k)
        copy_to_stop_bit(w, self.r, self.after_id)
        return escape(w.bytes())


def log2_up(n):
    return math.ceil(math.log2(n)) if n > 1 else 0


class Slice:
    """Header of a slice: what is replaced, and where the coded data begins"""

    def __init__(self, nal, ps):
        b = unescape(nal)
        self.type = nal_type(nal)
        r = self.r = Reader(b, 16)
        self.first = r.u(1)
        self.irap, self.idr = 16 <= self.type <= 23, self.type in (19, 20)
        if self.irap:
            r.u(1)
        self.pps_id = r.ue()
        p = self.pps = ps[1][self.pps_id]
        s = self.sps = ps[0][p.sps]
        self.a = r.at
        if not self.first:
            if p.dependent and r.u(1):
                raise ValueError("dependent slices")
            r.u(log2_up(s.ctbs))
        r.u(p.extra)
        self.kind = r.ue()  # 0 B, 1 P, 2 I
        if p.output:
            r.u(1)
        if s.planes:
            r.u(2)
        self.b = r.at
        self.refs, self.tmvp, self.poc_lsb = [], 0, 0
        if not self.idr:
            self.poc_lsb = r.u(s.poc_bits)
            if not r.u(1):
                self.refs = read_rps(r, len(s.sets), s.sets, True)
            else:
                self.refs = s.sets[r.u(log2_up(len(s.sets)))]
            self.c = r.at
            if s.tmvp:
                self.tmvp = r.u(1)
        else:
            self.c = r.at
        self.d = r.at
        sao = s.sao and r.u(1) | (r.u(1) if s.chroma and not s.planes else 0)
        if self.kind == 0:
            raise ValueError("B slices")
        if self.kind == 1:
            self.active = r.ue() + 1 if r.u(1) else p.refs
            if p.lists and sum(u for _, u in self.refs) > 1:
                raise ValueError("reordered references")
            if p.cabac:
                r.u(1)
            if self.tmvp and self.active > 1:
                r.ue()
            if p.weighted:
                raise ValueError("weighted prediction")
            r.ue()
        r.se()
        if p.chroma_qp:
            r.se()
            r.se()
        off = p.dbf_off
        if p.dbf_override and r.u(1):
            off = r.u(1)
            if not off:
                r.se()
                r.se()
        if p.across and (sao or not off):
            r.u(1)
        if p.wpp and r.ue():
            raise ValueError("entry points")
        if p.ext:
            raise ValueError("extension of the slice header")
        self.end = r.at
        if not r.u(1):
            raise ValueError("the header does not end where it should")
        while r.at % 8:
            if r.u(1):
                raise ValueError("the header does not end where it should")
        self.data = b[r.at // 8:]


def units(stream, ps=None):
    """Walks over a stream: gives every NAL unit with the parameter sets that hold for it"""
    ps = ps or ({}, {})
    for x in nals(stream):
        if nal_type(x) == SPS:
            s = Sps(x)
            ps[0][s.id] = s
        elif nal_type(x) == PPS:
            p = Pps(x)
            ps[1][p.id] = p
        yield x, ps


def split(stream):
    """-> the stream's access units, each as bytes: a picture with the parameter sets in front of it"""
    out, now, have = [], [], False
    for x in nals(stream):
        vcl = nal_type(x) < 32
        if have and (not vcl or x[2] & 0x80):
            out.append(annexb(now))
            now, have = [], False
        now.append(x)
        have = have or vcl
    return out + [annexb(now)] if have else out


class Merger:
    def __init__(self, strips=4, wrong_reference=False, rate=120):
        self.n, self.wrong, self.rate = strips, wrong_reference, rate
        self.last, self.told = {}, {}
        self.ps = [({}, {}) for _ in range(strips)]
        self.vps = [None] * strips
        self.begun, self.sps, self.base = False, None, 0

    def feed(self, frame, k, au):
        """Picture `frame` of strip k -> the access unit for the one decoder; empty before the first keyframe of strip 0"""
        parts = []
        for x, ps in units(au, self.ps[k]):
            if nal_type(x) == VPS:
                self.vps[k] = x
            elif nal_type(x) < 32:
                parts.append(Slice(x, ps))
        s0 = parts[0]
        intra = all(s.kind == 2 for s in parts)
        if not self.begun and not (k == 0 and s0.irap):
            return b""
        if k not in self.last and not intra:
            return b""  # this strip has no picture to start from yet
        out, first, sps = [], not self.begun, s0.sps.merged(self.n * self.rate)
        if first:
            out += [merged_vps(self.vps[k], s0.sps.level) if self.rate else self.vps[k], sps]
            self.base, self.begun, self.sps = self.n * frame, True, sps
        elif sps != self.sps:
            raise ValueError("the strips' SPS differ")
        pps = s0.pps.renamed(k)
        if self.told.get(k) != pps:
            out.append(pps)
            self.told[k] = pps
        poc = self.n * frame + k - self.base
        own = None if intra else self.last[(k - 1) % self.n if self.wrong and frame > 0 else k]
        keep = sorted((p - poc, int(p == own)) for j, p in self.last.items() if not (intra and j == k))
        before, after = [x for x in keep if x[0] < 0][::-1], [x for x in keep if x[0] > 0]
        for s in parts:
            # x265 lists a second picture as usable, but with one active entry only the nearest can be named
            if s.kind == 1 and (s.active != 1 or [r for r in s.refs if r[1]][0] != (-1, 1)):
                raise ValueError(f"not the picture before alone: {s.active} of {s.refs}")
            w = Writer()
            w.u((19 if first else 1) << 9 | 1, 16)
            w.u(s.first, 1)
            if first:
                w.u(0, 1)
            w.ue(k)
            w.copy(s.r, s.a, s.b)
            if not first:
                w.u(poc & (1 << s.sps.poc_bits) - 1, s.sps.poc_bits)
                w.u(0, 1)
                if s.sps.sets:
                    w.u(0, 1)
                w.ue(len(before))
                w.ue(len(after))
                for side in (before, after):
                    d = 0
                    for delta, used in side:
                        w.ue(abs(delta - d) - 1)
                        w.u(used, 1)
                        d = delta
                if s.sps.tmvp:
                    # 0 would tell the decoder that no later picture uses motion from before this one; the other strips do
                    w.u(1 if intra else s.tmvp, 1)
            w.copy(s.r, s.d, s.end)
            w.trail()
            out.append(escape(w.bytes() + s.data))
        self.last[k] = poc
        return annexb(out)


class Buffer:
    """What a decoder holds (H.265 8.3.1, 8.3.2, as in FFmpeg's hevc_refs.c): every picture that a header names or keeps has to be there."""

    def __init__(self):
        self.ps, self.held, self.before, self.most = ({}, {}), set(), 0, 0

    def take(self, au):
        """-> (order count, the one it is predicted from or None, its slices)"""
        parts = [Slice(x, ps) for x, ps in units(au, self.ps) if nal_type(x) < 32]
        s = parts[0]
        assert s.first and not any(x.first for x in parts[1:]), "not one picture"
        assert len({(x.poc_lsb, tuple(x.refs), x.tmvp, x.pps_id) for x in parts}) == 1, "the slices of a picture disagree"
        if s.idr:
            poc, self.held = 0, set()
        else:
            size = 1 << s.sps.poc_bits
            poc = self.before - self.before % size + s.poc_lsb
            if s.poc_lsb < self.before % size and self.before % size - s.poc_lsb >= size // 2:
                poc += size
            elif s.poc_lsb > self.before % size and s.poc_lsb - self.before % size > size // 2:
                poc -= size
            named = {poc + d for d, _ in s.refs}
            assert named <= self.held, f"picture {poc} names {sorted(named - self.held)}, the decoder holds {sorted(self.held)}"
            self.held = named
        used = [poc + d for d, u in s.refs if u]
        assert len(used) == (0 if all(x.kind == 2 for x in parts) else 1), "one reference, or none"
        assert poc not in self.held
        self.held.add(poc)
        self.before = poc
        self.most = max(self.most, len(self.held))
        assert len(self.held) <= max(d + 1 for d, _, _ in s.sps.dpb), "more pictures than the SPS says"
        return poc, used[0] if used else None, parts
