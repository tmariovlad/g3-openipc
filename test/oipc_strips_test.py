#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Pictures in strips from oipc_play's packets to the decoder: what it is given, under which number, and what a loss does.

usage: oipc_strips_test.py OIPC_PLAY OIPC_VIEW OIPC_STRIPS_RIG
"""
import collections
import os
import random
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

import oipc_join_ref as ref
from oipc_strip_streams import four, in_order

PLAY, VIEW, RIG = (os.path.abspath(x) for x in sys.argv[1:4])
WORK = tempfile.mkdtemp(prefix="oipc_strips_")
RUNNING, SIZE_CHANGED, TOO_LARGE = 0, 1, 3
PICTURES = 24

# width, rows of a strip, rows that the SPS cuts off below, first rows, the seams that come of it
Form = collections.namedtuple("Form", "width height cut tops seams")
HD = Form(1600, 224, 0, (0, 224, 448, 672), (224, 448, 672, 896))  # no row twice
HALVES = Form(1600, 448, 0, (0, 448), (448, 896, 896, 896))
SHARED = Form(1600, 240, 0, (0, 208, 432, 656), (224, 440, 664, 896))
CUT = SHARED._replace(cut=16)
HD720 = Form(1280, 192, 0, (0, 176, 352, 528), (184, 360, 536, 720))
SMALL = Form(640, 128, 0, (0, 112, 224, 352), (120, 232, 352, 480))
THREE = Form(640, 160, 0, (0, 160, 320), (160, 320, 480, 480))
FORMS = (HD, HALVES, SHARED, CUT, HD720, SMALL, THREE,
         Form(1280, 176, 0, (0, 176, 352, 528), (176, 352, 528, 704)), Form(1280, 352, 0, (0, 352), (352, 704, 704, 704)),
         Form(1280, 336, 0, (0, 336), (336, 672, 672, 672)), Form(1280, 160, 0, (0, 160, 320, 480), (160, 320, 480, 640)))


def film(form, seed=1, **more):
    return four(seed, PICTURES, strips=len(form.tops), w=form.width, h=form.height + form.cut, crop=form.cut, **more)


def one_film(strips):
    return b"".join(strips[k][n] for n, k in in_order(PICTURES, len(strips)))


def write(name, data):
    path = os.path.join(WORK, name)
    with open(path, "wb") as f:
        f.write(data)
    return path


def rows(form):
    return ",".join(map(str, form.tops))


def play(path, *args):
    """-> the packets that oipc_play sends"""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 21)
        s.settimeout(0.7)
        p = subprocess.Popen([PLAY, "-n", "-l", "1", "-p", str(s.getsockname()[1]), *args, path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        got = []
        try:
            while True:
                got.append(s.recv(65535))
        except socket.timeout:
            pass
        log = p.communicate(timeout=10)[0].decode()
        assert p.returncode == 0, log
        return got


Ext = collections.namedtuple("Ext", "strips strip last packet picture rows tops")


def ext(p):
    """Read after docs/strips.md, not with the code under test"""
    assert p[0] == 0x90 and p[12:16] == b"QS\0\4" and p[16] >> 4 == 1 and p[17] & 0x0D == 0
    return Ext(p[16] & 15, p[17] >> 4, p[17] >> 1 & 1, *struct.unpack(">HHH", p[18:24]), struct.unpack(">4H", p[24:32]))


Result = collections.namedtuple("Result", "opened given refused state counts form seams log")
Counts = collections.namedtuple("Counts", "given lost late waited unusable")


def decoder_gets(packets, hold=0, rate=None):
    """`packets`: packets, or b"X" and b"R" (see the rig). `given`: [(number, access unit)]"""
    data = b"".join(p if p in (b"X", b"R") else b"P" + struct.pack(">H", len(p)) + p for p in packets)
    r = subprocess.run([RIG, str(hold)] + ([] if rate is None else [str(rate)]), input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert r.returncode == 0, r.stderr.decode(errors="replace")
    out, at, opened, given, refused = r.stdout, 0, [], [], []
    while out[at:at + 1] != b"E":
        op, at = out[at:at + 1], at + 1
        if op == b"O":
            opened.append(struct.unpack_from(">II", out, at))
            at += 8
        elif op == b"A":
            pts, n = struct.unpack_from(">QI", out, at)
            given.append((pts, out[at + 12:at + 12 + n]))
            at += 12 + n
        else:
            assert op == b"N", op
            refused += struct.unpack_from(">Q", out, at)
            at += 8
    v = struct.unpack_from(">18I", out, at + 1)
    return Result(opened, given, refused, v[0], Counts(*v[1:6]), v[6:14], v[14:18], r.stderr.decode())


def expected(strips, order, rate=120):
    m = ref.Merger(len(strips), rate=rate)
    return [m.feed(1 + n, k, strips[k][n]) for n, k in order]


def where(result, count):
    """-> picture, counted from the first one that came, and strip of each access unit"""
    first = result.given[0][0] // count
    return [(pts // count - first, pts % count) for pts, _ in result.given]


def by_strip(packets):
    out = collections.OrderedDict()
    for p in packets:
        out.setdefault((ext(p).picture, ext(p).strip), []).append(p)
    return out


def test_document():
    """docs/strips.md is what others build from: its example has the bytes that are pinned, and its table is what is tested here."""
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "docs", "strips.md"), encoding="utf-8") as f:
        text = f.read()
    block = text.split("Example: ")[1].split("```text\n")[1].split("```")[0]
    packet = bytes.fromhex("".join(re.match(r"((?:[0-9a-f]{2} {1,2})+)", line + " ").group(1) for line in block.splitlines()))
    assert packet.hex() == "9060123400015f90aabbccdd" "51530004" "14220000" "00070380" "000000e0" "01c002a0" "0201"
    assert ext(packet) == (4, 2, 1, 0, 7, 896, (0, 224, 448, 672))

    numbers = lambda cell: tuple(int(x) for x in cell.split(","))
    table = [[c.strip(" *") for c in line.split("|")[1:-1]] for line in text.split("| Picture |")[1].split("\n\n")[0].splitlines()[2:]]
    assert {(int(h), numbers(tops), numbers(seams)) for _, h, tops, _, seams in table} == {(f.height, f.tops, f.seams[:len(f.tops) - 1]) for f in FORMS}
    for picture, h, tops, shared, _ in table:
        tops, h = numbers(tops), int(h)
        both = tuple(a + h - b for a, b in zip(tops, tops[1:]))
        assert (numbers(shared) if shared != "none" else (0,) * len(both)) == both and h >= 128 and all(t % 16 == 0 for t in tops), picture
        assert str(tops[-1] + h) in re.split(r"\D+", picture), picture


def test_packets():
    """What oipc_play sends is what docs/strips.md says."""
    for form in FORMS:
        strips, count = film(form), len(form.tops)
        packets = play(write("film", one_film(strips)), "-s", rows(form), "-r", "400")
        assert max(map(len, packets)) <= 1412
        groups = by_strip(packets)
        assert list(groups) == in_order(PICTURES, count), "strip after strip, picture after picture"
        for (n, k), g in groups.items():
            e = [ext(p) for p in g]
            assert {(x.strips, x.rows, x.tops) for x in e} == {(count, form.seams[count - 1], form.tops + (0,) * (4 - count))}
            assert [x.packet for x in e] == list(range(len(g))) and [x.last for x in e] == [0] * (len(g) - 1) + [1]
            assert [p[1] >> 7 for p in g] == [0] * (len(g) - 1) + [int(k == count - 1)], "the marker ends the picture, not the strip"
            assert {p[4:8] for p in g} == {groups[n, 0][0][4:8]}
        seq = [int.from_bytes(p[2:4], "big") for p in packets]
        assert all((b - a) & 0xFFFF == 1 for a, b in zip(seq, seq[1:]))


def test_all_forms():
    """The decoder gets what the joiner's Python twin makes, each picture under its number, and the strips say where they belong."""
    for form in FORMS:
        strips, count = film(form), len(form.tops)
        r = decoder_gets(play(write("film", one_film(strips)), "-s", rows(form), "-r", "400"))
        assert r.state == RUNNING and r.opened == [(form.width, form.height + form.cut)], (form, r.opened)
        assert where(r, count) == in_order(PICTURES, count) and r.given[0][0] > 0
        assert [au for _, au in r.given] == expected(strips, in_order(PICTURES, count)), form
        assert r.counts == (count * PICTURES, 0, 0, 0, 0)
        assert r.form == (count, form.width, form.height, form.seams[count - 1], *form.tops, *[0] * (4 - count))
        assert r.seams == form.seams, (form, r.seams)


def packets_for(form, **more):
    strips = film(form, **more)
    return strips, by_strip(play(write("film", one_film(strips)), "-s", rows(form), "-r", "400"))


def flat(groups):
    return [p for g in groups for p in g]


def test_lost_strip():
    """None of its packets, or one of them: the other strips come as before, and the lost one is named by nobody."""
    for form in (HD, HALVES, SHARED, THREE):
        strips, groups = packets_for(form, apart=False)
        for gone in ((10, 1), (3, 0), (7, len(strips) - 1)):
            order = [x for x in groups if x != gone]
            for some in (groups[gone][1:], []):
                r = decoder_gets(flat(some if x == gone else g for x, g in groups.items()))
                assert where(r, len(strips)) == order and [au for _, au in r.given] == expected(strips, order), (form, gone)
                assert r.counts.lost == 1 and r.counts.given == len(order) and r.state == RUNNING


def test_repaired_packet():
    """It comes behind later strips. They do not wait for it, and its strip still goes to the decoder when it is there."""
    for form in (HD, HALVES, SHARED, THREE):
        strips, groups = packets_for(form, apart=False)
        late = (9, 0)
        group = groups[late]
        behind = (9, min(2, len(strips) - 1))
        sent = flat(group[:-1] if x == late else g + group[-1:] * (x == behind) for x, g in groups.items())
        order = [x for x in groups if x != late]
        order.insert(order.index(behind) + 1, late)
        r = decoder_gets(sent)
        assert where(r, len(strips)) == order and [au for _, au in r.given] == expected(strips, order), form
        assert r.counts == (len(order), 0, 0, 0, 0)
        # a packet twice, or a strip that comes when its next picture was already shown: nothing
        sent = flat(g + g[-1:] for g in groups.values()) + groups[9, 0]
        assert decoder_gets(sent).given == decoder_gets(flat(groups.values())).given


def listens(port):
    with open("/proc/net/udp") as f:
        return port in {int(line.split()[1].split(":")[1], 16) for line in f.readlines()[1:]}


def nothing_unread(log, **sent):
    """Every packet that was sent has to be in the viewer's counts: one that vanished elsewhere is no fault of the strips."""
    n = sent.get("packets") or int(re.search(r"oipc_play: sent pictures=\d+ packets=(\d+) ", log).group(1))
    read, unread = (int(x) for x in re.search(r"oipc_view: packets=(\d+) [^$]*^oipc_view: unread=(\d+)$", log, re.M).groups())
    assert (read, unread) == (n, 0), f"sent {n}, read {read}, left unread {unread}:\n{log}"


def view_gets(packets, held=(), then=(), codec="h265", **more):
    """Packets straight into oipc_view -> what it says. It reads them without a gap, however busy the computer is. `then`: more of them
    after a pause. `held`: more of them, which come while it is held up, until it is told to end"""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    view = subprocess.Popen([VIEW, "-p", str(port), "-c", codec], env=dict(os.environ, OIPC_VIEW_HIDE_GUI="0", OIPC_FAKE_2D="1", **more),
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        for _ in range(250):
            if listens(port):
                break
            time.sleep(0.02)
        assert listens(port), "oipc_view does not listen"
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            view.send_signal(signal.SIGSTOP)
            for p in packets:
                s.sendto(p, ("127.0.0.1", port))
            view.send_signal(signal.SIGCONT)
            time.sleep(1.0)
            if then:
                for p in then:
                    s.sendto(p, ("127.0.0.1", port))
                time.sleep(0.5)
            if held:
                view.send_signal(signal.SIGSTOP)
                for p in held:
                    s.sendto(p, ("127.0.0.1", port))
    finally:
        view.terminate()
        view.send_signal(signal.SIGCONT)
    return view.communicate(timeout=10)[0]


def test_left_unread():
    """The viewer is held up, and then told to end: it says how much it did not look at, which no other count can show."""
    sent = flat(packets_for(THREE)[1].values())
    log = view_gets(sent[:60], held=sent[60:])
    assert "oipc_view: packets=60 " in log and f"\noipc_view: unread={len(sent) - 60}\n" in log, log
    log = view_gets(sent)
    nothing_unread(log, packets=len(sent))


def test_gap_at_a_beginning():
    """After a silence everything begins anew, but the picture numbers of an air unit that kept running say what was missed."""
    _, groups = packets_for(THREE)
    before, after = ([p for (n, _), g in groups.items() for p in g if n in some] for some in (range(10), range(16, PICTURES)))
    assert decoder_gets(before + after).counts.lost == 18
    assert decoder_gets(before + [b"R"] + after).counts.lost == 18
    assert decoder_gets(before + [b"R"] + [p for p in after if ext(p).strip != 1]).counts.lost == 12
    # more than a camera makes in that time, or numbers that go back: it was switched on again, and nobody knows what was missed
    far = [p[:20] + struct.pack(">H", ext(p).picture + 300) + p[22:] for p in after]
    assert decoder_gets(before + [b"R"] + far).counts.lost == 0
    assert decoder_gets(after + [b"R"] + before).counts.lost == 0


def test_repair_behind_the_next_picture():
    """With few packets a picture, a repaired one comes when the same strip of the next picture is already there. That one waits for it,
    but no longer than the repair can take, and not for ever when the packets stop."""
    _, groups = packets_for(THREE)
    late, after = (9, 1), (10, 1)
    order = list(groups)
    until, rest = order[:order.index(after) + 1], order[order.index(after) + 1:]
    sent = [p for x in until for p in (groups[x][:-1] if x == late else groups[x])]
    behind = sum(len(groups[x]) for x in until[until.index(late) + 1:])
    assert behind < 64, behind
    repaired, rest = groups[late][-1:], flat(groups[x] for x in rest)
    total = len(groups)
    for k, pause, lost in ((str(behind + 1), False, 0), ("0", False, 1), (str(behind), False, 1), (str(behind + 1), True, 1)):
        # After a pause longer than any block takes, the next strip has gone, and the repaired one is too late.
        log = view_gets(sent, then=repaired + rest, OIPC_VIEW_FEC_K=k) if pause else view_gets(sent + repaired + rest, OIPC_VIEW_FEC_K=k)
        assert f"given={total - lost} lost={lost} late=0 waited=0 unusable=0\n" in log, (k, pause, log)
    # As it is without the variable
    assert behind < 8, behind
    assert f"given={total} lost=0 " in view_gets(sent + repaired + rest)
    # It ends while a strip waits: that one counts, too.
    assert f"given={len(until) - 1} lost=1 " in view_gets(sent, OIPC_VIEW_FEC_K="64")


def told(k):
    """What oipc_rx tells of the repair blocks: see docs/strips.md"""
    return b"OIPCFEC" + bytes([k])


def far_repairs(pictures=60):
    """A film of few packets, with one that comes 15 packets late, and one that is 10 late"""
    strips = four(3, pictures, strips=3, w=THREE.width, h=THREE.height, crop=0, apart=False)
    sent = play(write("film", b"".join(strips[k][n] for n, k in in_order(pictures, 3))), "-s", rows(THREE), "-r", "400")
    assert 130 < len(sent) < 4 * pictures, len(sent)
    for at, late in ((60, 15), (120, 10)):
        sent.insert(at + late, sent.pop(at))
    return sent, 3 * pictures


def test_told_the_block():
    """oipc_view learns from oipc_rx how long a strip may have to wait."""
    sent, total = far_repairs()
    nobody, one = f"given={total} lost=0 ", f"given={total - 1} lost=1 "
    for k, want in ((16, nobody), (12, one), (64, nobody)):
        for codec in ("h265", "auto"):  # with auto there is no decoder yet when it comes
            log = view_gets([told(k)] + sent, codec=codec)
            assert want in log and f"packets={len(sent)} other_streams=0 " in log, (k, codec, log)
            assert (f"oipc_view: a repair block has {k} packets\n" in log) == (k != 12), log
    # 12 until it is told
    assert one in view_gets(sent)
    # It changes on the way, and is told again and again
    log = view_gets([told(16)] * 3 + sent[:100] + [told(4)] + [told(4)] + sent[100:110] + [told(12)] + sent[110:])
    assert nobody in log and re.findall(r"a repair block has (\d+)", log) == ["16", "4", "12"], log
    log = view_gets([told(16)] + sent[:100] + [told(4)] + sent[100:])
    assert one in log, log
    # The variable wins
    log = view_gets([told(4)] + sent, OIPC_VIEW_FEC_K="16")
    assert nobody in log and "repair block" not in log, log


def test_told_nonsense():
    """Values that cannot be, and what only looks like them, change nothing."""
    sent, total = far_repairs()
    wrong = [told(0), told(65), told(255), told(16)[:7], told(4) + b"\0", b"OIPCFEX\4", b"oipcfec\4", b"OIPCFEC"]
    log = view_gets([told(16)] + wrong + sent[:65] + wrong + sent[65:] + wrong)
    assert f"given={total} lost=0 " in log and re.findall(r"a repair block has (\d+)", log) == ["16"], log
    # those of the right form are ours and not counted; the others are packets of somebody else
    assert f"packets={len(sent) + 15} other_streams=15 " in log, log


def test_film_from_a_file():
    """oipc_play repairs nothing, so nobody has to wait: it says so to the viewer, unless the user did."""
    path = write("film", one_film(film(THREE)))
    view = write("view", b'#!/bin/sh\necho "a block of $OIPC_VIEW_FEC_K"\nexec ' + VIEW.encode() + b' "$@"\n')
    os.chmod(view, 0o755)
    assert "a block of 0\n" in through_view(THREE, path, write("dump", b""), 400, 1, OIPC_PLAY_VIEW=view)
    assert "a block of 9\n" in through_view(THREE, path, write("dump", b""), 400, 1, OIPC_PLAY_VIEW=view, OIPC_VIEW_FEC_K="9")


def test_held_up_while_a_strip_waits():
    """The viewer is held up (its decoder can do that) for longer than a strip waits. The repair is among what it reads then: not too late."""
    _, groups = packets_for(THREE)
    late, after = (9, 1), (10, 1)
    order = list(groups)
    cut = order.index(after) + 1
    sent = [p for x in order[:cut] for p in (groups[x][:-1] if x == late else groups[x])]
    rest = flat(groups[x] for x in order[cut:])
    for _ in range(50):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s, tempfile.TemporaryFile("w+") as log:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
            s.close()
            view = subprocess.Popen([VIEW, "-p", str(port), "-c", "h265"], stdout=log, stderr=subprocess.STDOUT,
                                    env=dict(os.environ, OIPC_VIEW_HIDE_GUI="0", OIPC_FAKE_2D="1", OIPC_VIEW_FEC_K="16"))
            try:
                while not listens(port) and view.poll() is None:
                    time.sleep(0.02)
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as out:
                    view.send_signal(signal.SIGSTOP)
                    for p in sent:
                        out.sendto(p, ("127.0.0.1", port))
                    began = time.monotonic()
                    view.send_signal(signal.SIGCONT)
                    time.sleep(0.02)
                    view.send_signal(signal.SIGSTOP)
                    in_time = time.monotonic() - began < 0.045  # else the strip may have waited long enough before
                    time.sleep(0.25)
                    for p in rest[:1] + groups[late][-1:] + rest[1:]:
                        out.sendto(p, ("127.0.0.1", port))
                    view.send_signal(signal.SIGCONT)
                    time.sleep(0.5)
            finally:
                view.terminate()
                view.send_signal(signal.SIGCONT)
                view.wait(timeout=10)
            log.seek(0)
            said = log.read()
        if in_time:
            assert f"given={len(groups)} lost=0 " in said, said
            return
    print("SKIPPED: the computer is too busy to hold a program up in time")


def test_closing_packet():
    """A packet without payload in the place of the last strip is the video's, although nothing is in it."""
    _, groups = packets_for(THREE)
    gone = groups.pop((9, 2))
    closing = bytearray(gone[0][:32])
    closing[17] &= 0xF0
    closing[1] |= 0x80
    sent = []
    for (n, k), g in groups.items():
        sent += g + [bytes(closing)] * ((n, k) == (9, 1))
    sent = [p[:2] + struct.pack(">H", (i + 1000) & 0xFFFF) + p[4:] for i, p in enumerate(sent)]
    log = view_gets(sent)
    assert f"packets={len(sent)} other_streams=0 " in log and f"given={len(groups)} lost=1 late=0 " in log, log


def test_hold():
    strips, groups = packets_for(HD, poc_bits=8)  # strip 2 has a keyframe at 11
    sent = flat(g for x, g in groups.items() if x != (8, 2))
    r = decoder_gets(sent, hold=1)
    assert set(groups) - set(where(r, 4)) == {(8, 2), (9, 2), (10, 2)} and r.counts[1:] == (1, 0, 2, 0)
    assert set(groups) - set(where(decoder_gets(sent), 4)) == {(8, 2)}
    for hold, waited in (("1", 2), ("0", 0)):
        log = view_gets(sent, OIPC_VIEW_HOLD=hold)
        assert f"given={95 - waited} lost=1 late=0 waited={waited} unusable=0\n" in log, (hold, log)


def test_level():
    """The rate reaches the joiner, in oipc_view as well. oipc_play tells it the film's, unless somebody has said another."""
    strips, groups = packets_for(HD720)
    for rate in (0, 90, 300):
        r = decoder_gets(flat(groups.values()), rate=rate)
        assert [au for _, au in r.given] == expected(strips, in_order(PICTURES, 4), rate), rate
    dump = write("dump", b"")
    for rate, want in (("300", 300), ("0", 0), ("x", 120), (None, 100)):
        write("dump", b"")
        log = through_view(HD720, write("film", one_film(strips)), dump, 400, 1, **({} if rate is None else {"OIPC_VIEW_RATE": rate}))
        with open(dump, "rb") as f:
            assert f.read() == b"".join(expected(strips, in_order(PICTURES, 4), want)), (rate, log)


def test_refused():
    """What the decoder did not take is never named as a reference."""
    strips, groups = packets_for(HD, apart=False)
    for gone in ((10, 1), (23, 3)):
        order = [x for x in groups if x != gone]
        r = decoder_gets(flat([b"X"] * (x == gone) + g for x, g in groups.items()))
        assert where(r, 4) == order and [au for _, au in r.given] == expected(strips, order) and len(r.refused) == 1


def test_changes():
    """Another form, or whole pictures, needs another decoder. So does nothing else, not even strips that lead to no picture."""
    a = flat(packets_for(SHARED)[1].values())
    b = flat(packets_for(SMALL)[1].values())
    whole = play(write("whole", b"".join(film(HD720)[0])), "-r", "400")
    assert whole[0][0] == 0x80
    for first, then in ((a, b), (b, a), (a, whole), (whole, b)):
        assert decoder_gets(first + [b"R"] + then).state == SIZE_CHANGED
    # the same size, but strip 1 begins at another row: only the packets say so
    moved = [p[:26] + struct.pack(">H", 224) + p[28:] for p in a]
    assert ext(moved[0]).tops == (0, 224, 432, 656)
    r = decoder_gets(a + [b"R"] + moved)
    assert r.state == SIZE_CHANGED and len(r.given) == 4 * PICTURES
    # as much is shown as before, but the decoder writes 16 rows more, which its buffers do not have
    higher = flat(packets_for(CUT)[1].values())
    r = decoder_gets(a + [b"R"] + higher)
    assert r.state == SIZE_CHANGED and r.opened == [(1600, 240)] and len(r.given) == 4 * PICTURES, r
    lone = [p for p in a if ext(p).strip == 1]
    r = decoder_gets(lone + [b"R"] + whole)
    assert r.state == RUNNING and r.opened == [(1280, 192)] and len(r.given) == PICTURES and r.counts.given == 0
    r = decoder_gets(a + [b"R"] + a)
    assert r.state == RUNNING and len(r.given) == 8 * PICTURES and [x for x, _ in r.given] == sorted({x for x, _ in r.given})
    assert ref.nal_type(ref.nals(r.given[4 * PICTURES][1])[3]) == 19, "a new beginning is an IDR picture"


def test_strips_that_do_not_fit():
    """The rows of the packets and the size in the SPS must agree, or nothing is opened."""
    _, groups = packets_for(SHARED)
    wrong = [p[:22] + struct.pack(">H", 900) + p[24:] for p in flat(groups.values())]
    r = decoder_gets(wrong)
    assert r.opened == [] and r.given == [] and r.counts.unusable > 0
    path = write("film", one_film(film(SHARED)))
    for bad in ("0", "", "0,208,432,", "0,208,432,656,880", "0,208,432,656,", "0,250,432,656", "16,208,432,656", "0,209,432,656", "0,208,x,656", "0,208,208,656", "-16,0"):
        p = subprocess.run([PLAY, "-n", "-s", bad, path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
        assert p.returncode == 2 and b"do not make up a picture" in p.stdout, (bad, p.stdout)


def test_too_many_rows():
    """Each strip may be as large as the decoder takes, but the picture they make up is no higher than a whole one may be."""
    most = Form(1280, 560, 0, (0, 528), ())
    strips, groups = packets_for(most)
    sent = flat(groups.values())
    r = decoder_gets(sent)
    assert r.opened == [(1280, 560)] and r.form[3] == 1088 and r.counts.given == 2 * PICTURES, r
    for rows, top in ((1090, 530), (1120, 560)):
        r = decoder_gets([p[:22] + struct.pack(">HHH", rows, 0, top) + p[28:] for p in sent])
        assert r.opened == [] and r.given == [] and r.counts.unusable > 0, r
        assert f"2 strips of 1280x560 make up {rows} rows: 1088 are the most" in r.log, r.log
        p = subprocess.run([PLAY, "-n", "-s", f"0,{top}", write("film", one_film(strips))], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
        assert p.returncode == 2 and f"make up {rows} rows: 1088 are the most".encode() in p.stdout, p.stdout


def test_too_large_before_it_is_cut():
    """What the decoder writes counts, not what is shown of it."""
    for form, rows in ((SMALL._replace(cut=960), 1088), (SMALL._replace(cut=976), 1104)):
        r = decoder_gets(flat(packets_for(form)[1].values()))
        if rows == 1088:
            assert r.opened == [(640, rows)] and r.state == RUNNING and r.counts.given == 4 * PICTURES, r
        else:
            assert r.opened == [] and r.given == [] and r.state == TOO_LARGE, r


def test_less_than_one_picture():
    """A film with fewer strips than one picture has: there is nothing to send."""
    strips = film(HD)
    path = write("film", b"".join(strips[k][0] for k in range(3)))
    p = subprocess.run([PLAY, "-n", "-l", "1", "-s", rows(HD), path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
    assert p.returncode == 2 and b"no whole picture" in p.stdout, (p.returncode, p.stdout)


def test_unequal_heights():
    """One decoder cannot take strips of two heights: nothing is shown wrongly, and the message says what is the matter."""
    low, high = Form(1280, 176, 0, HD720.tops, ()), HD720
    a, b = film(low), film(high)
    mixed = a[:3] + b[3:]
    p = subprocess.run([PLAY, "-n", "-s", rows(high), write("film", one_film(mixed))], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
    assert p.returncode == 2 and b"strip 3 is 1280x192, strip 0 1280x176: all strips need the same size" in p.stdout, p.stdout

    from_low, from_high = packets_for(low)[1], packets_for(high)[1]
    for total in (704, 720):  # as the first three say, and as the picture really is
        sent = []
        for x in from_low:
            for p in (from_high if x[1] == 3 else from_low)[x]:
                sent.append(p[:2] + struct.pack(">H", len(sent)) + p[4:22] + struct.pack(">H", total) + p[24:])
        r = decoder_gets(sent)
        if total == 704:
            assert r.counts.given == 3 * PICTURES and r.counts.unusable == PICTURES and "all strips need the same size" in r.log, r
        else:
            assert r.opened == [] and "strips of 1280x176 from 0,176,352,528 do not make up 720 rows: all strips need the same size" in r.log, r.log


def test_garbage():
    """Packets with bits turned over, cut, doubled, left out and in the wrong order, under sanitizers"""
    rng = random.Random(3)
    clean = [flat(packets_for(f, seed=s)[1].values()) for s, f in enumerate(FORMS)]
    given = 0
    for _ in range(60):
        out = []
        for p in rng.choice(clean):
            what, p = rng.randrange(30), bytearray(p)
            if what == 0:
                p[rng.randrange(len(p))] ^= 1 << rng.randrange(8)
            elif what == 1:
                p[rng.randrange(12, 32)] = rng.randrange(256)
            elif what == 2:
                del p[rng.randrange(len(p)):]
            elif what == 3:
                out.append(bytes(p))
            elif what == 4:
                continue
            out.append(bytes(p))
            if what == 5 and len(out) > 9:
                out.insert(-rng.randrange(1, 9), out.pop())
        out = [p for p in out if p not in (b"X", b"R")]
        given += len(decoder_gets(out, rng.randrange(2)).given)
    assert given > 500, given


def through_view(form, path, dump, rate, rounds, **more):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    env = dict(os.environ, OIPC_PLAY_VIEW=VIEW, OIPC_VIEW_HIDE_GUI="0", OIPC_PLAY_DECODERS=os.path.join(WORK, "none"), OIPC_FAKE_DUMP=dump, OIPC_FAKE_2D="1")
    env.update(more)
    p = subprocess.run([PLAY, "-p", str(port), "-l", str(rounds), "-s", rows(form), "-r", str(rate), path], env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=60, text=True)
    assert p.returncode == 0, p.stdout
    return p.stdout


def test_programs():
    """oipc_play starts the real oipc_view, whose decoder is fake, at the speeds of docs/strips.md. The film goes round, and ends in the middle of a picture."""
    for form, rate in ((HD, 360), (HALVES, 180), (SHARED, 360), (CUT, 360), (HD720, 400), (SMALL, 400), (THREE, 240)):
        strips, count = film(form), len(form.tops)
        path, dump = write("film", one_film(strips) + strips[0][0]), write("dump", b"")
        log = through_view(form, path, dump, rate, 3)
        total = 3 * PICTURES * count
        nothing_unread(log)
        assert f"pictures={total} refused=0 decoded={total} " in log, log
        assert f"oipc_view: strips={count} rows={form.seams[count - 1]} given={total} lost=0 late=0 waited=0 unusable=0\n" in log, log
        m = ref.Merger(count, rate=-(-rate // count))
        want = [m.feed(1 + PICTURES * r + n, k, strips[k][n]) for r in range(3) for n, k in in_order(PICTURES, count)]
        with open(dump, "rb") as f:
            assert f.read() == b"".join(want), form
        copied, replaced = map(int, re.search(rf"strips: {count}, joined, copied=(\d+) a_refresh_late=0 replaced=(\d+) ", log).groups())
        assert total - count <= copied + replaced <= total, log  # the last ones may still wait when it ends
        if copied < total:
            # A strip gives way to the next picture's if nobody took it for a whole picture. A busy computer does that, but hardly for 0.2 s
            print(f"{form}: {total - copied} strips of {total} not shown, again and slower", flush=True)
            log = through_view(form, path, write("dump", b""), rate // 16, 3)
        # Ready for the display are the whole pictures that the strips are put into
        assert f"decoded={total} ready={3 * PICTURES} " in log, log
        assert f"strips: {count}, joined, copied={total} a_refresh_late=0 replaced=0 missing=0 " in log, log


for name, test in list(globals().items()):
    if name.startswith("test_"):
        test()
        print(name + ": ok", flush=True)
