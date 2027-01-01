# SPDX-License-Identifier: AGPL-3.0-or-later
"""H.265 streams of a picture's strips, made without an encoder: every header field that the joiner has to understand, and noise as data."""
import random

import oipc_join_ref as ref


class Settings:
    """One way to code: everything random that the headers can say."""

    def __init__(self, rng, **fixed):
        self.__dict__.update(
            w=rng.choice((64, 640, 1280, 1600)), h=rng.choice((64, 192, 240)), sub=rng.choice((0, 0, 2)), sps_id=rng.choice((0, 0, 3)),
            pps_id=rng.choice((0, 0, 5)), poc_bits=rng.choice((4, 8, 16)), dpb=rng.choice((1, 2, 6)), each=rng.randrange(2),
            ctb=rng.choice((4, 5, 6)), scaling=rng.randrange(3), sao=rng.randrange(2), pcm=rng.randrange(2), sets=rng.choice((0, 1, 2, 5)),
            tmvp=rng.randrange(2), crop=rng.choice((0, 8)), vui=rng.randrange(2), dependent=rng.randrange(2), output=rng.randrange(2),
            extra=rng.choice((0, 0, 2)), cabac=rng.randrange(2), refs=rng.choice((1, 1, 3)), chroma_qp=rng.randrange(2), wpp=rng.randrange(2),
            across=rng.randrange(2), dbf=rng.randrange(2), dbf_override=rng.randrange(2), dbf_off=rng.randrange(2), lists=rng.randrange(2),
            slices=rng.choice((1, 1, 1, 3)), pps_scaling=rng.randrange(2), escape=rng.randrange(2), level=93)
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
        w.u(0x0C01 | self.sub << 1, 16)
        w.u(0xFFFF, 16)
        self.ptl(w)
        self.buffers(w)
        w.u(0, 6)
        w.ue(0)
        w.u(self.vui, 1)
        if self.vui:  # so many pictures a second
            w.u(1, 32)
            w.u(90, 32)
            w.u(0, 1)
            w.ue(0)
        w.u(0, 1)
        return self.done(w)

    def ptl(self, w):
        w.u(0x01600000 if self.escape else 0x01611111, 32)  # with zeros: the emulation prevention has work
        w.u(0x900000 if self.escape else 0x911111, 32)
        w.u(0, 24)
        w.u(self.level, 8)
        for _ in range(self.sub):
            w.u(3, 2)
        if self.sub:
            w.u(0, 2 * (8 - self.sub))
        for _ in range(self.sub):
            w.u(1, 88)
            w.u(60, 8)

    def buffers(self, w):
        w.u(self.each, 1)
        for _ in range(self.sub + 1 if self.each else 1):
            w.ue(self.dpb)
            w.ue(0)
            w.ue(2)

    def sps(self):
        w = self.header(ref.SPS)
        w.u(0, 4)
        w.u(self.sub, 3)
        w.u(1, 1)
        self.ptl(w)
        w.ue(self.sps_id)
        w.ue(1)
        w.ue(self.w)
        w.ue(self.h)
        w.u(self.crop > 0, 1)
        if self.crop:  # so many rows at the bottom are not shown; counted in rows of chroma
            for v in (0, 0, 0, self.crop // 2):
                w.ue(v)
        w.ue(0)
        w.ue(0)
        w.ue(self.poc_bits - 4)
        self.buffers(w)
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


def four(seed, pictures=24, apart=True, strips=4, **fixed):
    """Four strips, or `strips`, with the same settings, their later keyframes at different times"""
    rng = random.Random(seed)
    s = Settings(rng, **fixed)
    sets = (s.vps(), s.sps(), s.pps())
    s.vps, s.sps, s.pps = (lambda x=x: x for x in sets)
    return [s.stream(pictures, {0} | ({5 + 3 * k, 14 + 2 * k} if apart else set())) for k in range(strips)]


def in_order(pictures, strips=4):
    return [(n, k) for n in range(pictures) for k in range(strips)]
