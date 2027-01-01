#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""oipc_play into the real oipc_view with a fake decoder: what the decoder is given must be the film, picture by picture.

usage: oipc_play_test.py OIPC_PLAY OIPC_VIEW [FILM PICTURES]
With a film of your own, only that one is played, once.
"""
import os
import random
import signal
import socket
import subprocess
import sys
import tempfile
import time

PLAY, VIEW = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
WORK = tempfile.mkdtemp(prefix="oipc_play_")
random.seed(5)

# parameter sets for 1280x720 as x265 and x264 write them
H265_VPS = bytes.fromhex("40010c01ffff0160")
H265_SPS = bytes.fromhex("420101016000000300900000030000030078a00280802d165959a4932bc05a020000030002000003007810")
H265_PPS = bytes.fromhex("4401c001")
H264_SPS = bytes.fromhex("6742c032da014016e4")
H264_PPS = bytes.fromhex("68ce3880")
H265_SEI, H264_SEI = bytes.fromhex("4e0105") + b"\x11" * 5, bytes.fromhex("0605") + b"\x11" * 5
H265_AUD, H264_AUD = bytes.fromhex("460150"), bytes.fromhex("0910") + b"\x80"


def body(n):
    return bytes(random.randrange(1, 256) for _ in range(n))  # no zeros: no start code can come out of it


def slice_nal(h265, key, first, n):
    """n: length of the whole unit."""
    if h265:
        return bytes([0x26 if key else 0x02, 0x01, (0x80 if first else 0) | 0x2F]) + body(n - 3)
    return bytes([0x65 if key else 0x41, (0x80 if first else 0) | 0x08]) + body(n - 2)


def film(h265, pictures=12, gop=6):
    """Pictures as lists of NAL units: one or three slices, from 4 bytes to many packets, with SEI and delimiters between."""
    sets = [H265_VPS, H265_SPS, H265_PPS] if h265 else [H264_SPS, H264_PPS]
    out = []
    # 1399 to 1401: around the size where a unit no longer fits in one packet; 2796: two full parts of an H.265 one
    sizes = [30000, 4, 1399, 1400, 1401, 2796, 2797, 2795, 5000, 90, 60000, 1402]
    for i in range(pictures):
        key = i % gop == 0
        nals = [H265_AUD if h265 else H264_AUD] if i % 4 == 3 else []
        nals += sets if key else []
        nals += [H265_SEI if h265 else H264_SEI] if i % 3 == 1 else []
        nals.append(slice_nal(h265, key, True, sizes[i % len(sizes)]))
        if i % 5 == 0:
            nals += [slice_nal(h265, key, False, 2000), slice_nal(h265, key, False, 7)]
        out.append(nals)
    return out


def annexb(pictures, short=False):
    """`short`: start codes of three bytes, and zero bytes after some units, as an encoder may write them."""
    out = b""
    for p in pictures:
        for k, n in enumerate(p):
            out += (b"\0\0\1" if short and k else b"\0\0\0\1") + n + (b"\0\0" if short and k == 1 else b"")
    return out


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def write(name, data):
    path = os.path.join(WORK, name)
    with open(path, "wb") as f:
        f.write(data)
    return path


def read(path):
    with open(path, "rb") as f:
        return f.read()


def env(**more):
    e = dict(os.environ, OIPC_PLAY_VIEW=VIEW, OIPC_VIEW_HIDE_GUI="0", OIPC_PLAY_DECODERS=os.path.join(WORK, "no-decoder"))
    e.update(more)
    return e


def run(args, timeout=30, **more):
    r = subprocess.run([PLAY, *args], env=env(**more), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, text=True)
    return r.returncode, r.stdout


def test_whole_film():
    for h265 in (True, False):
        for short in (False, True):
            pics = film(h265)
            path, dump = write("film", annexb(pics, short)), write("dump", b"")
            rc, log = run(["-p", str(free_port()), "-l", "4", path], OIPC_FAKE_DUMP=dump)
            assert rc == 0, log
            assert f"codec={'H.265' if h265 else 'H.264'} size=1280x720 pictures=48 refused=0 decoded=48 ready=48 skipped=0 errors=0\n" in log, log
            assert "oipc_play: sent pictures=48 " in log, log
            assert read(dump) == annexb(pics) * 4, f"h265={h265} short={short}: another film came out\n{log}"


def packets_of(args, path):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 21)
        s.settimeout(1.0)
        cmd = [PLAY, "-n", "-p", str(s.getsockname()[1]), *args, path]
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        got = []
        try:
            for _ in range(100000):
                data = s.recv(65535)
                got.append((time.monotonic(), data))
        except socket.timeout:
            pass
        log = p.communicate(timeout=10)[0].decode()
        assert p.returncode == 0, log
        return got


def test_packets():
    """One RTP stream: no hole in the sequence, the marker on each picture's last packet, one time stamp per picture, on time."""
    got = packets_of(["-r", "50", "-l", "3"], write("film", annexb(film(True))))
    data = [d for _, d in got]
    assert max(map(len, data)) <= 1412
    seq = [int.from_bytes(d[2:4], "big") for d in data]
    assert all((b - a) & 0xFFFF == 1 for a, b in zip(seq, seq[1:]))
    assert len({d[8:12] for d in data}) == 1 and len({d[1] & 0x7F for d in data}) == 1
    stamps = []
    for i, d in enumerate(data):
        ts = int.from_bytes(d[4:8], "big")
        if not stamps or stamps[-1] != ts:
            stamps.append(ts)
        last = i + 1 == len(data) or data[i + 1][4:8] != d[4:8]
        assert bool(d[1] & 0x80) == last, "the marker belongs on the last packet of a picture, only there"
    assert len(stamps) == 36 and all((b - a) & 0xFFFFFFFF == 1800 for a, b in zip(stamps, stamps[1:]))
    took = got[-1][0] - got[0][0]
    assert 0.68 < took < 1.5, f"36 pictures at 50 a second took {took:.2f} s"
    # the first picture has 25 packets: spread out, not sent in one go
    first = [t for t, d in got if d[4:8] == data[0][4:8]]
    assert first[-1] - first[0] > 0.005


def test_cut_film():
    """Begins in the middle and ends with the parameter sets of a picture that is not there."""
    pics, dump = film(True), write("dump", b"")
    path = write("film", annexb([[slice_nal(True, False, True, 50)], *pics, pics[0][:3]]))
    rc, log = run(["-p", str(free_port()), "-l", "1", path], OIPC_FAKE_DUMP=dump)
    assert rc == 0 and read(dump) == annexb(pics), log


def test_refusals():
    port = str(free_port())
    good = write("good", annexb(film(True)))
    for name, data in (("empty", b""), ("text", b"hello" * 1000), ("mp4", b"\0\0\0\x18ftypmp42" + body(3000)),
                       ("sets only", annexb([film(True)[0][:3]]))):
        rc, log = run(["-p", port, write(name, data)])
        assert rc == 2 and "no H.264 or H.265" in log, (name, rc, log)
    assert run(["-p", port, os.path.join(WORK, "missing")])[0] == 2
    assert run(["-p", port, WORK])[0] == 2
    assert run([])[0] == 2
    for bad in (["-p", "0"], ["-p", "70000"], ["-r", "0"], ["-r", "x"], ["-l", "-1"]):
        assert run([*bad, good])[0] == 2, bad

    # the switch is on: something else already takes the stream
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        rc, log = run(["-p", str(s.getsockname()[1]), good])
        assert rc == 1 and "switch OpenIPC off" in log, (rc, log)
        s.settimeout(0.1)
        try:
            s.recv(10)
        except socket.timeout:
            pass
        else:
            raise AssertionError("it sent to another program")

    # nobody takes it, with -n
    began = time.monotonic()
    rc, log = run(["-n", "-p", port, good])
    assert rc == 1 and "nothing takes the stream" in log and 2.5 < time.monotonic() - began < 8, (rc, log)

    # a viewer that cannot start, or ends by itself
    rc, log = run(["-p", port, good], OIPC_PLAY_VIEW="/bin/false")
    assert rc == 1 and "oipc_view ended (code 1)" in log, (rc, log)
    rc, log = run(["-p", port, good], OIPC_PLAY_VIEW=os.path.join(WORK, "missing"))
    assert rc == 1 and "cannot start" in log, (rc, log)
    big = [[bytes.fromhex("6742c032da00a002d640"), H264_PPS, slice_nal(False, True, True, 90)]] * 5
    rc, log = run(["-p", port, write("big", annexb(big))])
    assert rc == 1 and "2560x1440 are too large" in log and "oipc_view ended" in log, (rc, log)


def test_decoder_in_use():
    """Another program has the decoder open: not without -f."""
    good, node = write("good", annexb(film(True))), write("vdec0", b"")
    nodes = {"OIPC_PLAY_DECODERS": os.path.join(WORK, "vdec")}
    with open(node, "rb"):
        rc, log = run(["-p", str(free_port()), "-l", "1", good], **nodes)
        assert rc == 1 and f"(pid {os.getpid()})" in log and "sent pictures" not in log, (rc, log)
        rc, log = run(["-f", "-p", str(free_port()), "-l", "1", good], **nodes)
        assert rc == 0 and f"(pid {os.getpid()})" in log and "sent pictures=12 " in log, (rc, log)
    rc, log = run(["-p", str(free_port()), "-l", "1", good], **nodes)
    assert rc == 0 and "pid" not in log, (rc, log)


def gone(pid):
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0] == "Z"
    except OSError:
        return True


def test_ending():
    """However it ends, no viewer stays behind."""
    good = write("good", annexb(film(True)))
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP, signal.SIGKILL):
        cmd = [PLAY, "-p", str(free_port()), "-l", "0", good]
        p = subprocess.Popen(cmd, env=env(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        time.sleep(1.0)
        kids = read(f"/proc/{p.pid}/task/{p.pid}/children").split()
        assert p.poll() is None and len(kids) == 1, kids
        p.send_signal(sig)
        log = p.communicate(timeout=10)[0].decode()
        for _ in range(60):
            if gone(int(kids[0])):
                break
            time.sleep(0.05)
        assert gone(int(kids[0])), f"{sig}: the viewer still runs\n{log}"
        assert p.returncode == (-sig if sig == signal.SIGKILL else 0), (sig, p.returncode, log)


def test_last_picture():
    """oipc_view reads nothing more once it is told to end, so it gets time for the last picture, however fast the film."""
    seen = os.path.join(WORK, "seen")
    viewer = write("viewer", f"""#!{sys.executable}
import signal, socket, sys, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", int(sys.argv[2])))
def end(*_):
    with open({seen!r}, "w") as f:
        f.write(str(time.monotonic() - last))
    sys.exit(0)
signal.signal(signal.SIGTERM, end)
while True:
    s.recv(2000)
    last = time.monotonic()
""".encode())
    os.chmod(viewer, 0o755)
    rc, log = run(["-l", "2", "-r", "400", "-p", str(free_port()), write("good", annexb(film(True)))], OIPC_PLAY_VIEW=viewer)
    assert rc == 0, log
    assert float(read(seen)) > 0.1, read(seen)


def own_film(path, pictures):
    rc, log = run(["-p", str(free_port()), "-l", "1", path], timeout=300)
    print(log)
    assert rc == 0 and f" pictures={pictures} refused=0 decoded={pictures} ready={pictures} skipped=0 errors=0\n" in log and f"sent pictures={pictures} " in log


if len(sys.argv) > 3:
    own_film(sys.argv[3], int(sys.argv[4]))
else:
    for name, test in list(globals().items()):
        if name.startswith("test_"):
            test()
            print(name + ": ok", flush=True)
