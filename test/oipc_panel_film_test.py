#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Films of strips from oipc_play through the real oipc_view to a made-up panel (oipc_panel_fake.c): is every row where it belongs?

The made-up decoder writes into each row which strip it is from and which row of it, and the made-up panel writes down what it reads.
oipc_view runs in slowed time (oipc_slow_clock.c), and the film is played as much slower.

usage: oipc_panel_film_test.py OIPC_PLAY OIPC_VIEW (FILM:ROWS:HEIGHT:PICTURES:TOP,TOP...)...
       rows of the picture and of a strip; pictures in the film
"""
import concurrent.futures
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import time

PLAY, VIEW = (os.path.abspath(x) for x in sys.argv[1:3])
NOTHING = 0xFFFFFFFF
WORK = os.environ["TMPDIR"]
SLOW = int(os.environ.get("OIPC_SLOW", "4"))
SECONDS = 24  # of the film: it takes some 13 until the panel is locked
LOCK, DIRECT = "OIPC_VIEW_PANEL_LOCK", "OIPC_VIEW_STRIPS_DIRECT"


class Film:
    def __init__(self, arg):
        path, rows, height, pictures, tops = arg.rsplit(":", 4)
        self.path, self.rows, self.height, self.pictures = os.path.abspath(path), int(rows), int(height), int(pictures)
        self.tops = [int(x) for x in tops.split(",")]
        self.seams = [0] + [(a + self.height + b) // 4 * 2 for a, b in zip(self.tops, self.tops[1:])]
        self.place = (1080 - self.rows) // 2 & ~1


def play(film, settings, name, slow=SLOW):
    """Plays it, says what the panel showed of it, and whether that is good enough. What is wrong is an AssertionError."""
    path, n = os.path.join(WORK, name), len(film.tops)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        port = str(s.getsockname()[1])
    rounds = -(-SECONDS * 90 // film.pictures)
    with open(path + ".log", "w+", encoding="utf-8") as log:
        view = subprocess.Popen([VIEW, "-p", port, "-c", "auto"], stdout=subprocess.DEVNULL, stderr=log,
                                env=dict(os.environ, OIPC_VIEW_HIDE_GUI="0", OIPC_FAKE_PANEL=path + ".panel", OIPC_FAKE_ROWS=path + ".rows",
                                         OIPC_SLOW=str(slow),
                                         **{key: "1" for key in settings}))
        try:
            time.sleep(0.5)
            sent = subprocess.run([PLAY, "-n", "-p", port, "-r", str(90 * n // slow), "-l", str(rounds), "-s", ",".join(map(str, film.tops)), film.path],
                           check=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=60 * slow, text=True).stdout
            time.sleep(0.5)
            view.send_signal(signal.SIGTERM)
            assert view.wait(timeout=20) == 0
        finally:
            if view.poll() is None:
                view.kill()
        log.seek(0)
        text = log.read()
    packets = re.search(r" packets=(\d+) ", sent).group(1)
    assert f"oipc_view: packets={packets} " in text and "\noipc_view: unread=0\n" in text, f"sent {packets}:\n{text}"
    total = rounds * film.pictures * n
    assert f"strips={n} rows={film.rows} given={total} lost=0 late=0 waited=0 unusable=0" in text, text
    assert f"refused=0 decoded={total} " in text and "errors=0" in text, text

    refreshes = {}
    with open(path + ".rows", "rb") as f:
        for refresh, row, number, from_row, _ in struct.iter_unpack("<4Id", f.read()):
            y = row - film.place
            k = max(i for i in range(n) if y >= film.seams[i])
            # From the first picture on every row is the right one of the right strip, and nothing that was never written
            assert number != NOTHING and number % n == k and from_row == y - film.tops[k], (name, refresh, y, number, from_row)
            refreshes.setdefault(refresh, [set() for _ in range(n)])[k].add(number // n)
    last = [refreshes[r] for r in sorted(refreshes)][-500:-5]
    assert len(last) == 495, len(refreshes)
    torn = sum(any(len(s) != 1 for s in strips) for strips in last) / 4.95
    mixed = sum(len(set().union(*strips)) != 1 for strips in last) / 4.95
    forward = sum(min(b[0]) == min(a[0]) + 1 for a, b in zip(last, last[1:])) / 4.95
    strips = re.findall(r"oipc_view: (strips: .*)", text)[-1]
    panel = re.findall(r"oipc_view: (panel: .*)", text)
    print(f"{name}: of {len(last)} refreshes {forward:.1f} % with the next picture, {mixed:.1f} % with two, {torn:.1f} % torn", f"  {strips}",
          *(f"  {x}" for x in panel[-1:]), sep="\n", flush=True)
    assert ("written into the shown picture" in strips) == (DIRECT in settings), strips
    assert bool(panel) == (LOCK in settings), panel
    # How good it is in time is for oipc_panel_strips_test.c to say. Here much room is left: many threads run, and a busy computer holds them up
    if LOCK not in settings:
        return forward > 70 and mixed < 5 and torn < 5
    return "panel: locked at 90.0" in panel[-1] and forward > 75 and mixed < 20 and torn < 5


CASES = [(Film(arg), settings) for arg in sys.argv[3:] for settings in ((), (LOCK,), (LOCK, DIRECT))]


def name_of(film, settings):
    return os.path.basename(film.path).split(".")[0] + (" direct" if DIRECT in settings else " joined") + (" locked" if LOCK in settings else "")


with concurrent.futures.ThreadPoolExecutor(len(CASES)) as pool:
    good = list(pool.map(lambda c: play(*c, name_of(*c)), CASES))
for case, ok in zip(CASES, good):
    # What came too late because the computer was busy does not when it is alone and has twice the time; what is wrong does
    assert ok or play(*case, name_of(*case) + ", again alone", 2 * SLOW)
print("oipc_panel_film_test: ok")
