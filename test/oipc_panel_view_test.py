#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""The real oipc_view plays a film on a made-up panel (oipc_panel_fake.c), locks the panel to it, and ends in every way there is.

usage: oipc_panel_view_test.py OIPC_PLAY OIPC_VIEW
"""
import concurrent.futures
import mmap
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

PLAY, VIEW = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
WORK = tempfile.mkdtemp(prefix="oipc_panel_")
SETS = [bytes.fromhex(x) for x in ("40010c01ffff0160", "420101016000000300900000030000030078a00280802d165959a4932bc05a020000030002000003007810", "4401c001")]


def film():
    """60 small pictures of H.265, 1280x720."""
    out = b""
    for i in range(60):
        for nal in (SETS if i % 30 == 0 else []) + [bytes([0x02 if i % 30 else 0x26, 0x01, 0xAF]) + b"\x55" * 800]:
            out += b"\0\0\0\1" + nal
    path = os.path.join(WORK, "film.h265")
    with open(path, "wb") as f:
        f.write(out)
    return path


FILM = film()


class Run:
    def __init__(self, name, *flags, **more):
        self.path = os.path.join(WORK, name)
        self.log = open(self.path + ".log", "w+", encoding="utf-8")
        env = dict(os.environ, OIPC_VIEW_HIDE_GUI="0", OIPC_FAKE_PANEL=self.path, **more)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1", 0))
            port = str(s.getsockname()[1])
        self.view = subprocess.Popen([VIEW, "-p", port, "-c", "auto", *flags], env=env, stdout=subprocess.DEVNULL, stderr=self.log)
        time.sleep(0.3)
        self.play = subprocess.Popen([PLAY, "-n", "-p", port, "-r", "90", "-l", "0", FILM], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def panel(self):
        """Pixels in a row and rows that the panel runs with, whether DJI's mode is set, whether the output is on."""
        with open(self.path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
            return struct.unpack_from("<4I", m, 13 * 4)

    def own(self):
        return self.panel() == (2135, 1112, 0, 1)

    def until(self, what, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end and not what():
            time.sleep(0.02)
        return what()

    def text(self):
        self.log.flush()
        with open(self.path + ".log", encoding="utf-8") as f:
            return f.read()

    def end(self):
        self.play.kill()
        self.play.wait()
        if self.view.poll() is None:
            self.view.kill()
        self.view.wait()
        self.log.close()


def ends(name, sig, flags=("-l",), more=None):
    run = Run(name, *flags, **(more or {}))
    try:
        assert run.until(lambda: os.path.exists(run.path) and not run.own(), 40), run.text()
        time.sleep(1.0)
        h, v, mode, on = run.panel()
        assert mode == 1000 and on == 1 and abs(237.6e6 / (h * v) / 90 - 1) < 0.002, (h, v, run.text())
        assert "panel: locked to the camera" in run.text()
        run.view.send_signal(sig)
        code = run.view.wait(timeout=5)
        assert code == (0 if sig == signal.SIGTERM else -sig), (code, run.text())
        assert run.until(run.own, 5), (run.panel(), run.text())
        time.sleep(0.5)
        assert run.own()
    finally:
        run.end()
    return f"{name}: ok"


def without():
    """Not asked for, the panel is not touched, however long it plays."""
    run = Run("without")
    try:
        time.sleep(18)
        assert run.own() and "panel: locked" not in run.text(), run.text()
        run.view.send_signal(signal.SIGTERM)
        assert run.view.wait(timeout=5) == 0
        assert run.own()
    finally:
        run.end()
    return "without: ok"


with concurrent.futures.ThreadPoolExecutor() as pool:
    jobs = [pool.submit(ends, "stopped", signal.SIGTERM), pool.submit(ends, "killed", signal.SIGKILL), pool.submit(ends, "crashed", signal.SIGSEGV),
            pool.submit(ends, "environment", signal.SIGKILL, (), {"OIPC_VIEW_PANEL_LOCK": "1"}), pool.submit(without)]
    for job in jobs:
        print(job.result())
print("oipc_panel_view_test: ok")
