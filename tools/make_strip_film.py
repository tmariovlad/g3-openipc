#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Makes a test film of pictures in strips for oipc_play, and checks it: one decoder has to give back every strip as it was coded.

usage: make_strip_film.py [--form {%s}] [--seconds S] [--mbit M] [--late] [--keep-level] FILM.h265

The form is hd90 unless another is named: 1600x896 in four strips of 224 rows, no row twice. hd90x2 is the same in two, hd90s has shared rows.

Writes two files. FILM.h265 has the strips as an air unit codes them, one after the other: play it with the -s and -r that are
printed. FILM.joined.h265 has them as oipc_view gives them to the decoder, so that the decoder can be tried alone, without -s.
--late: in that second file, one strip of every eighth picture comes behind the next ones, as after a repaired packet.
--keep-level: that second file states the level of one strip alone, as oipc_view does with OIPC_VIEW_RATE=0.

Needs ffmpeg with libx265, and cc. The picture is ffmpeg's moving test picture with noise; x265 is not the air unit's encoder.
"""
import argparse
import collections
import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

# The sizes of docs/strips.md; `rate`: pictures a second
Film = collections.namedtuple("Film", "width height tops rate")
FILMS = {
    "hd90": Film(1600, 224, (0, 224, 448, 672), 90),
    "hd90x2": Film(1600, 448, (0, 448), 90),
    "hd90s": Film(1600, 240, (0, 208, 432, 656), 90),
    "704": Film(1280, 176, (0, 176, 352, 528), 99),
    "704x2": Film(1280, 352, (0, 352), 99),
    "720": Film(1280, 192, (0, 176, 352, 528), 99),
    "480": Film(640, 128, (0, 112, 224, 352), 100),
    "480x3": Film(640, 160, (0, 160, 320), 100),
}
X265 = "bframes=0:ref=1:no-weightp=1:scenecut=0:open-gop=0:wpp=0:pmode=0:frame-threads=1:repeat-headers=1:info=0:log-level=error"
GIVE = 1


# ---- ffmpeg ----

def ffmpeg(*args, data=None):
    r = subprocess.run(["ffmpeg", "-hide_banner", "-v", "warning", "-y", *args], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.stdout, r.stderr.decode(errors="replace")


def have_encoder():
    try:
        return b"libx265" in ffmpeg("-encoders")[0]
    except FileNotFoundError:
        return False


def every_picture():
    """The option under which ffmpeg passes each picture on once: renamed in 5.1, and the old name is gone in newer ones."""
    return ["-fps_mode", "passthrough"] if "-fps_mode" in ffmpeg("-h", "full")[0].decode(errors="replace") else ["-vsync", "passthrough"]


def decode(stream):
    """-> a hash of each picture that one decoder gives back, and what it complained about"""
    out, err = ffmpeg("-threads", "1", "-f", "hevc", "-i", "-", *every_picture(), "-pix_fmt", "yuv420p", "-f", "framemd5", "-", data=stream)
    err = "\n".join(x for x in err.splitlines() if "deprecated" not in x and "Timestamps are unset" not in x)
    return [x.rsplit(b",", 1)[1].strip() for x in out.splitlines() if x and not x.startswith(b"#")], err


def encode(film, k, pictures, mbit, extra):
    """Strip k of a moving, noisy picture as H.265, at `mbit` Mb/s for all strips together"""
    rows = film.tops[-1] + film.height
    src = (f"testsrc2=size={film.width}x{rows}:rate={film.rate},noise=alls=12:allf=t:all_seed=7,rotate=0.02*n:ow=iw:oh=ih,"
           f"crop={film.width}:{film.height}:0:{film.tops[k]},format=yuv420p")
    out, err = ffmpeg("-f", "lavfi", "-i", src, "-frames:v", str(pictures), "-c:v", "libx265", "-preset", "fast", "-b:v",
                      f"{mbit / len(film.tops)}M", "-x265-params", X265 + ":" + extra, "-f", "hevc", "-")
    assert out, err
    return out


def split(stream):
    """-> the access units: each picture with the units in front of it"""
    starts, i = [], stream.find(b"\0\0\1")
    while i >= 0:
        starts.append(i)
        i = stream.find(b"\0\0\1", i + 3)
    out, now, have = [], b"", False
    for a, b in zip(starts, starts[1:] + [len(stream)]):
        nal = stream[a + 3:b].rstrip(b"\0")
        picture = (nal[0] >> 1 & 63) < 32
        if have and (not picture or nal[2] & 0x80):
            out.append(now)
            now, have = b"", False
        now += b"\0\0\0\1" + nal
        have = have or picture
    return out + [now] if have else out


# ---- tools/join_strips.c ----

def build_join(where):
    path = os.path.join(where, "join_strips")
    subprocess.run(["cc", "-std=c11", "-O2", "-I" + os.path.join(ROOT, "include"), os.path.join(ROOT, "service", "oipc_join.c"),
                    os.path.join(ROOT, "tools", "join_strips.c"), "-o", path], check=True)
    return path


def feed(strip, picture, au):
    return b"F" + struct.pack(">BQI", strip, picture, len(au)) + au


def join(program, records, strips, hold=0, rate=None):
    """-> [(result, bytes)] for each fed access unit. `rate`: pictures a second, for the level; 0 leaves it as it came"""
    r = subprocess.run([program, str(strips), str(hold)] + ([] if rate is None else [str(rate)]), input=b"".join(records), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert r.returncode == 0, r.stderr.decode(errors="replace")
    out, at = [], 0
    while at < len(r.stdout):
        rc, n = struct.unpack_from(">bI", r.stdout, at)
        out.append((rc, r.stdout[at + 5:at + 5 + n]))
        at += 5 + n
    return out


# ----

def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--form", choices=FILMS, default="hd90")
    p.add_argument("film")
    p.add_argument("--seconds", type=float, default=5)
    p.add_argument("--mbit", type=float, default=8)
    p.add_argument("--late", action="store_true")
    p.add_argument("--keep-level", action="store_true")
    a = p.parse_args()
    if not have_encoder():
        sys.exit("ffmpeg with libx265 is needed")
    film = FILMS[a.form]
    strips, pictures = len(film.tops), max(1, round(a.seconds * film.rate))

    # a keyframe about every second, at another time in each strip
    coded = [encode(film, k, pictures, a.mbit, f"keyint={film.rate + 7 * k}:min-keyint={film.rate + 7 * k}") for k in range(strips)]
    units = [split(x) for x in coded]
    assert all(len(x) == pictures for x in units), [len(x) for x in units]
    order = [(n, k) for n in range(pictures) for k in range(strips)]
    with open(a.film, "wb") as f:
        f.write(b"".join(units[k][n] for n, k in order))

    if a.late:
        for n in range(4, pictures, 8):
            i = order.index((n, 1))
            order.insert(i + strips - 1, order.pop(i))
    with tempfile.TemporaryDirectory() as work:
        got = join(build_join(work), [feed(k, 1 + n, units[k][n]) for n, k in order], strips, rate=0 if a.keep_level else film.rate)
    bad = [(x, rc, au) for x, (rc, au) in zip(order, got) if rc != GIVE]
    assert not bad, f"not joined: {bad[0]}"
    stream = b"".join(au for _, au in got)
    joined_path = os.path.splitext(a.film)[0] + ".joined.h265"
    with open(joined_path, "wb") as f:
        f.write(stream)

    alone = [decode(x)[0] for x in coded]
    shown, err = decode(stream)
    same = sum(h == alone[k][n] for h, (n, k) in zip(shown, order))
    print(f"{same} of {len(order)} pictures come out of one decoder as out of their strip's own ({len(shown)} came out)")
    if err:
        print(err, file=sys.stderr)
    if same != len(order) or len(shown) != len(order) or err:
        sys.exit("the film is not good")
    print(f"{a.film}: {len(stream) * 8 * film.rate / pictures / 1e6:.1f} Mb/s; at the speed of {film.rate} pictures a second:")
    print(f"  oipc_play -s {','.join(map(str, film.tops))} -r {film.rate * strips} {os.path.basename(a.film)}")
    print(f"  oipc_play -r {film.rate * strips} {os.path.basename(joined_path)}")


__doc__ %= ",".join(FILMS)
if __name__ == "__main__":
    main()
