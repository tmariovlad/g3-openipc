#!/usr/bin/env python3
"""The stream client of oipc_onboard, as built for the goggles, against test/onboard/fake_radio.c."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import os
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HOOK_MAGIC = 0x494A444F
CMD_STREAM = 15

# Frozen: what the 10 MHz receiver asks of the Analog mod's radio program, whole requests as they go over USB.
FIRST_10 = "4f444a490f000000400000000f0000007e0f0000ac040000"
MORE_10 = "4f444a490f000000400000000f0000007e0f0000ae040000"
LAST_10 = "4f444a490f000000010000000f0000007e0f0000aa040000"


def stream_request(frames: int, antennas: int, samples: int, flags: int) -> str:
    return struct.pack("<6I", HOOK_MAGIC, CMD_STREAM, frames, antennas, samples, flags).hex()


class Run:
    """One start of the program in a tree of its own, laid out as on the goggles."""

    def __init__(self, binary: Path, tmp: str, width: int, **env: object) -> None:
        self.root = Path(tempfile.mkdtemp(dir=tmp))
        self.log_path = self.root / "radio.log"
        self.mods = self.root / "mods"
        self.bin = self.mods / "openipc/bin/oipc_onboard"
        self.bin.parent.mkdir(parents=True)
        os.link(binary, self.bin)
        self.analog_hook = self.mods / "analog/assets/radio_hook.bin"
        self.analog_hook.parent.mkdir(parents=True)
        self.analog_hook.write_bytes(bytes(4096))
        self.analog = self.root / "analog"
        self.analog.mkdir()
        run = self.root / "run"
        (run / "openipc").mkdir(parents=True)
        (run / "analog").mkdir()
        (run / "analog/status").write_text(f"pid={os.getpid()}\n")
        self.width = width
        self.env = dict(os.environ, FALCON_ANALOG_DIR=str(self.analog), TG_RUN_ROOT=str(run),
                        TG_RUN_DIR=str(run / "openipc"), OIPC_FAKE_RADIO_LOG=str(self.log_path))
        self.env.update({"OIPC_FAKE_RADIO_" + k.upper(): str(v) for k, v in env.items()})
        self.proc: subprocess.Popen[str] | None = None
        self.err = ""

    def start(self) -> "Run":
        self.proc = subprocess.Popen(
            [str(self.bin), "--channel-id", "00000000", "--wifi-channel", "149", "--width", str(self.width),
             "--udp-port", "19010"], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        return self

    def log(self) -> list[str]:
        return self.log_path.read_text().splitlines() if self.log_path.exists() else []

    def outs(self) -> list[str]:
        return [line.split()[1] for line in self.log() if line.startswith("out ")]

    def wait_outs(self, count: int, seconds: float = 20.0) -> None:
        end = time.monotonic() + seconds
        while len(self.outs()) < count:
            if self.proc.poll() is not None or time.monotonic() > end:
                raise AssertionError(f"wanted {count} requests, got {self.log()}; {self.proc.poll()}")
            time.sleep(0.02)

    def end(self, *, stop: bool = False) -> int:
        """The exit code. The guardian is a process of its own, so wait until it has put the radio back."""
        if stop:
            self.proc.send_signal(signal.SIGTERM)
        self.err = self.proc.communicate(timeout=30)[1]
        end = time.monotonic() + 5
        while (self.analog / "radio").exists() and time.monotonic() < end:
            time.sleep(0.02)
        assert not (self.analog / "radio").exists(), "the marker of a used radio is still there"
        return self.proc.returncode

    def stat(self, name: str) -> int:
        found = re.search(rf"\b{name}=(\d+)", self.err)
        assert found, f"no {name} in {self.err!r}"
        return int(found[1])


def steps(run: Run) -> list[str]:
    """The log without the stream's requests."""
    return [line for line in run.log() if not line.startswith("out ")]


def check_requests(outs: list[str], first: str, more: str, last: str) -> None:
    assert outs[0] == first, f"first request {outs[0]}"
    body = outs[1:-1] if outs[-1] == last else outs[1:]
    assert body and all(o == more for o in body), f"requests {sorted(set(body))}"


def test_10_requests(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 10).start()
    run.wait_outs(12)
    assert run.end(stop=True) == 0, run.err
    check_requests(run.outs(), FIRST_10, MORE_10, LAST_10)
    assert steps(run) == [f"load {run.analog_hook}", "open", "tune 5745 MHz -5 dB", "put back 0"], steps(run)
    assert run.stat("usb_lost") == 0 and run.stat("bw") == 4


def gain_message(db: int) -> str:
    """CMD_WRITE of 19 words: five pairs of gain words, eight DC words, the search state."""
    gain = db & 0xFF
    words: list[int] = []
    for i, addr in enumerate((0x71277468, 0x712775A4, 0x712776E0, 0x7127781C, 0x71277958)):
        words += [addr, 0x1900 | gain << 16 | gain << 24, addr + 4, 0x06121E00 | gain]
    for i in range(8):
        words += [0x7120EBD4 + 28 * i, 0x100]
    words += [0x71248F40, 1]
    return struct.pack("<44I", HOOK_MAGIC, 8, 19, 0, 0, 0, *words).hex()


def check_gain(run: Run, more: str) -> None:
    """A clipping signal: the gain goes down, and each change is followed by the request that continues the stream."""
    run.wait_outs(40)
    assert run.end(stop=True) == 0, run.err
    outs = run.outs()
    at = [i for i, o in enumerate(outs) if len(o) > 48]
    assert at, "the gain never changed"
    assert outs[at[0]] == gain_message(-13), outs[at[0]]
    assert all(outs[i + 1] == more for i in at if i + 1 < len(outs)), outs


def test_10_gain(binary: Path, tmp: str) -> None:
    check_gain(Run(binary, tmp, 10, peak=127).start(), MORE_10)


def expect_stream_failure(run: Run, first: str) -> None:
    """A stream that keeps failing is started four times, then the radio goes back."""
    assert run.start().end() == 1, run.err
    assert "USB stream failed 3 times" in run.err, run.err
    assert run.outs().count(first) == 4, run.outs()
    assert steps(run)[-1] == "put back 0", steps(run)


def test_10_faults(binary: Path, tmp: str) -> None:
    for fault in ("format", "magic", "count", "short", "stall"):
        expect_stream_failure(Run(binary, tmp, 10, fault=fault), FIRST_10)


def test_10_lost(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 10, fault="lost").start()
    run.wait_outs(6)
    assert run.end(stop=True) == 0, run.err
    assert run.stat("usb_lost") >= 1000 and run.stat("usb_lost") % 1000 == 0, run.err


def test_10_missing_hook(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 10)
    run.analog_hook.unlink()
    assert run.start().end() == 1
    assert "analog mod missing" in run.err, run.err
    assert run.log() == [], run.log()


def main() -> int:
    binary = Path(sys.argv[1])
    only = sys.argv[2:]
    tests = {n: f for n, f in globals().items() if n.startswith("test_") and (not only or n in only)}
    bad = 0
    with tempfile.TemporaryDirectory(dir=binary.parent) as tmp, ThreadPoolExecutor(6) as pool:
        jobs = {name: pool.submit(f, binary, tmp) for name, f in tests.items()}
        for name, job in jobs.items():
            try:
                job.result()
                print(f"{name}: ok", flush=True)
            except AssertionError as e:
                bad += 1
                print(f"{name}: FAILED: {e}", flush=True)
    return 1 if bad or not tests else 0


if __name__ == "__main__":
    raise SystemExit(main())
