#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Strips from the real wfb_tx through oipc_rx to oipc_view, with a loss in every repair block: the viewer learns from oipc_rx how many
packets a block has, when that changes, and when it is started later.

usage: oipc_rx_view_test.py VECTORS_DIR OIPC_RX WFB_TX OIPC_PLAY OIPC_VIEW
"""
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import oipc_rx_parity as parity
from oipc_strip_streams import four, in_order

vectors, oipc_rx, wfb_tx, play, view = (Path(a).resolve() for a in sys.argv[1:6])
case = vectors / "k4_n8_s3993"  # for its keys
PICTURES, STRIPS = 130, 3
WORK = Path(tempfile.mkdtemp())


def free_port():
    sock, port = parity.bind_ephemeral()
    sock.close()
    return port


def film():
    """-> the packets of a film of three strips, fewer than four a picture"""
    strips = four(3, PICTURES, strips=STRIPS, w=640, h=160, crop=0, apart=False)
    path = WORK / "film.h265"
    path.write_bytes(b"".join(strips[k][n] for n, k in in_order(PICTURES, STRIPS)))
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 21)
        s.settimeout(1.0)
        subprocess.run([play, "-n", "-l", "1", "-p", str(s.getsockname()[1]), "-s", "0,160,320", "-r", "400", path], check=True, stdout=subprocess.DEVNULL)
        out = []
        try:
            while True:
                out.append(s.recv(65535))
        except socket.timeout:
            return out


def on_air(packets, k, n, whole=0):
    """The session packet, then one list for each block, without one of its data packets: each time the next place. `whole`: so many blocks lose nothing"""
    assert len(packets) % k == 0
    session, data = parity.capture_wfb_tx_feed(wfb_tx, case / "drone.key", packets, k, n, drain_every=100)
    return [[session]] + [[p for i, p in enumerate(b) if j < whole or i != j % k] for j, b in enumerate(parity.split_blocks(data, n))]


class Programs:
    def __init__(self):
        self.to_rx, self.to_view = free_port(), free_port()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.rx = subprocess.Popen([oipc_rx, "-a", str(self.to_rx), "-K", case / "gs.key", "-u", str(self.to_view)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.view = None
        self.log = open(WORK / "log", "w+")
        time.sleep(0.1)

    def start_view(self):
        self.view = subprocess.Popen([view, "-p", str(self.to_view), "-c", "h265"], stdout=self.log, stderr=subprocess.STDOUT,
                                     env=dict(os.environ, OIPC_VIEW_HIDE_GUI="0", OIPC_FAKE_2D="1"))
        deadline = time.monotonic() + 10
        while f":{self.to_view:04X} " not in Path("/proc/net/udp").read_text():
            assert time.monotonic() < deadline, "oipc_view does not listen"
            time.sleep(0.02)

    def send(self, blocks, pause=0.0):
        """The viewer stands still until a block is through, as a busy computer could otherwise make a gap in it that no air unit makes."""
        for b in blocks:
            if self.view:
                self.view.send_signal(signal.SIGSTOP)
            for p in b:
                self.sock.sendto(p, ("127.0.0.1", self.to_rx))
            time.sleep(0.01)
            if self.view:
                self.view.send_signal(signal.SIGCONT)
            time.sleep(pause)

    def said(self):
        self.log.seek(0)
        return self.log.read()

    def end(self):
        time.sleep(0.5)
        for p in (self.view, self.rx):
            p.terminate()
            p.wait(timeout=10)
        return self.said()


packets = film()
assert 384 <= len(packets) < 4 * PICTURES, len(packets)
strips_in = lambda some: len({(p[17] >> 4, p[20:22]) for p in some})

# 12 of 20, 4 of 8 and 12 of 20 again, as an air unit does that changes its mode
at, air = 0, []
for blocks, k, n in ((14, 12, 20), (10, 4, 8), (14, 12, 20)):
    air += on_air(packets[at:at + blocks * k], k, n, whole=int(at == 0))
    at += blocks * k
programs = Programs()
programs.start_view()
programs.send(air)
log = programs.end()
assert re.findall(r"oipc_view: a repair block has (\d+) packets", log) == ["4", "12"], log  # 12 is what it begins with
assert f"oipc_view: packets={at} other_streams=0 " in log and f"given={strips_in(packets[:at])} lost=0 late=0 waited=0 unusable=0\n" in log, log
print("ok the block changes", flush=True)

# A block that is larger than what the viewer begins with, and a viewer that was not there at the beginning
blocks = on_air(packets[:320], 16, 24, whole=8)
programs = Programs()
programs.send(blocks[:3])
programs.start_view()
for i in range(3, 9):
    programs.send(blocks[i:i + 1], pause=0.1)
deadline = time.monotonic() + 1
while "a repair block has 16 packets" not in programs.said() and time.monotonic() < deadline:
    time.sleep(0.02)
assert "a repair block has 16 packets" in programs.said(), programs.said()
programs.send(blocks[9:])
log = programs.end()
assert re.search(r"given=\d+ lost=0 late=0 ", log) and f"oipc_view: packets={18 * 16} other_streams=0 " in log, log
print("ok the viewer comes later", flush=True)
