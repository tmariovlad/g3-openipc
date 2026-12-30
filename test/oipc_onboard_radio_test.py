#!/usr/bin/env python3
"""The stream client of oipc_onboard, as built for the goggles, against test/onboard/fake_radio.c."""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HOOK_MAGIC = 0x494A444F
CMD_WRITE = 8
CMD_STREAM = 15

# Frozen: what the 10 MHz receiver asks of the Analog mod's radio program, whole requests as they go over USB.
FIRST_10 = "4f444a490f000000400000000f0000007e0f0000ac040000"
MORE_10 = "4f444a490f000000400000000f0000007e0f0000ae040000"
LAST_10 = "4f444a490f000000010000000f0000007e0f0000aa040000"

HOOK_PROTO = 0x4F490001
PING = struct.pack("<6I", HOOK_MAGIC, 1, 0, 0, 0, 0).hex()
F_CONTINUE = 0x2
F_KEEP = 0x4
F_NCO_500K = 0x20000000
# One antenna, 30.72 MS/s, 8 + 8 bits, wide filters, the O4 search held.
FLAGS_20 = 0x10200529
F_FOUR = 0x80
SAMPLES_20 = 15864
GAIN_20 = 20
OWN_HOOK_BYTES = 6107
# The radio's second core, from fw/hook/g3_fw.h: its program, the page it shares, the word of its idle loop, and that word
# as DJI has it and as a jump to the program.
SECOND_AT, SECOND_ROOM, SECOND_PAGE, IDLE_AT = 0x7006E500, 0x1B00, 0x611FF000, 0x70004118
IDLE_STOCK, IDLE_OURS = 0xE7FDBF30, 0xB9F2F06A
SECOND_BYTES = 2227
WRXFWD_BYTES = 17
REFUSED_EXIT = 3  # the radio was not touched


class Skipped(Exception):
    """What the test needs is not in this tree."""


def stream_request(frames: int, antennas: int, samples: int, flags: int) -> str:
    return struct.pack("<6I", HOOK_MAGIC, CMD_STREAM, frames, antennas, samples, flags).hex()


class Run:
    """One start of the program in a tree of its own, laid out as on the goggles."""

    def __init__(self, binary: Path, tmp: str, width: int, *, antennas: int | None = 1, **env: object) -> None:
        self.root = Path(tempfile.mkdtemp(dir=tmp))
        self.log_path = self.root / "radio.log"
        self.mods = self.root / "mods"
        self.bin = self.mods / "openipc/bin/oipc_onboard"
        self.bin.parent.mkdir(parents=True)
        os.link(binary, self.bin)
        self.analog_hook = self.mods / "analog/assets/radio_hook.bin"
        self.analog_hook.parent.mkdir(parents=True)
        self.analog_hook.write_bytes(bytes(4096))
        self.own_hook = self.mods / "openipc/assets/openipc_radio_hook.bin"
        self.own_hook.parent.mkdir(parents=True)
        self.own_hook.write_bytes(bytes(i * 7 % 251 for i in range(OWN_HOOK_BYTES)))
        self.second = self.mods / "openipc/assets/openipc_radio_cp.bin"
        self.second.write_bytes(bytes(i * 11 % 253 for i in range(SECOND_BYTES)))
        self.analog = self.root / "analog"
        self.analog.mkdir()
        run = self.root / "run"
        (run / "openipc").mkdir(parents=True)
        (run / "analog").mkdir()
        (run / "analog/status").write_text(f"pid={os.getpid()}\n")
        self.width = width
        self.antennas = antennas
        if width == 20:
            env.setdefault("ping", HOOK_PROTO)
        self.env = dict(os.environ, FALCON_ANALOG_DIR=str(self.analog), TG_RUN_ROOT=str(run),
                        TG_RUN_DIR=str(run / "openipc"), OIPC_FAKE_RADIO_LOG=str(self.log_path))
        self.env.update({"OIPC_FAKE_RADIO_" + k.upper(): str(v) for k, v in env.items()})
        self.port = 19010
        self.proc: subprocess.Popen[str] | None = None
        self.err = ""

    def start(self) -> "Run":
        more = [] if self.antennas is None else ["--antennas", str(self.antennas)]
        self.proc = subprocess.Popen(
            [str(self.bin), "--channel-id", "00000000", "--wifi-channel", "149", "--width", str(self.width),
             "--udp-port", str(self.port), *more], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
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
        try:
            self.err = self.proc.communicate(timeout=30)[1]
        except subprocess.TimeoutExpired:
            self.proc.kill()
            raise AssertionError(f"still running after 30 s: {self.log()[:5]}") from None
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


def write_message(*words: int) -> str:
    return struct.pack(f"<{6 + len(words)}I", HOOK_MAGIC, CMD_WRITE, len(words) // 2, 0, 0, 0, *words).hex()


def gain_message(db: int, *last: int) -> str:
    """19 words: five pairs of gain words, eight DC words, the search state while a stream runs."""
    gain = db & 0xFF
    words: list[int] = []
    for addr in (0x71277468, 0x712775A4, 0x712776E0, 0x7127781C, 0x71277958):
        words += [addr, 0x1900 | gain << 16 | gain << 24, addr + 4, 0x06121E00 | gain]
    for i in range(8):
        words += [0x7120EBD4 + 28 * i, 0x100]
    return write_message(*words, *(last or (0x71248F40, 1)))


def tuned(db: int) -> list[str]:
    """What moves the radio's search to 5633 MHz, sets the gain and tunes to 5745 MHz."""
    park = 2284 + 5633 - 5470
    return ["bulk " + write_message(0x71286AB0, 0x40000 | park, 0x71286AB8, park << 16 | 1,
                                    0x71286AC4, 0x40000 | park, 0x71286AC8, 0x50000 | park),
            "bulk " + gain_message(db, 0x7302A690, 0xE027E146),
            "bulk " + struct.pack("<6I", HOOK_MAGIC, 9, 2284 + 5745 - 5470, 0, 0, 0).hex()]


def test_10_requests(binary: Path, tmp: str) -> None:
    # The Analog mod's program sends 72 bytes of statistics since version 0.7.0, 56 before.
    for env in ({}, {"old_analog": 1}):
        run = Run(binary, tmp, 10, **env).start()
        run.wait_outs(12)
        assert run.end(stop=True) == 0, run.err
        check_requests(run.outs(), FIRST_10, MORE_10, LAST_10)
        assert steps(run) == [f"load {run.analog_hook}", "open", *tuned(-5), "put back 0"], steps(run)
        assert run.stat("usb_lost") == 0 and run.stat("bw") == 4 and run.stat("usb_restarts") == 0


def test_statistics_while_running(binary: Path, tmp: str) -> None:
    """A line every 10 s: after a kill or a crash the log still says how far the reception got."""
    run = Run(binary, tmp, 20).start()
    time.sleep(12)
    assert run.end(stop=True) == 0, run.err
    lines = [line for line in run.err.splitlines() if " sdr: " in line]
    assert len(lines) == 2 and all(" cfo=" in line for line in lines), run.err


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
    assert run.start().end() == REFUSED_EXIT
    assert "analog mod missing" in run.err, run.err
    assert run.log() == [], run.log()


def requests_20(antenna: int = 2, nco: bool = False) -> tuple[str, str, str]:
    """The first request, the one that continues and the one that ends the stream."""
    flags = FLAGS_20 | (F_NCO_500K if nco else 0)
    mask = 1 << antenna
    return (stream_request(48, mask, SAMPLES_20, flags | F_KEEP),
            stream_request(48, mask, SAMPLES_20, flags | F_KEEP | F_CONTINUE),
            stream_request(1, mask, SAMPLES_20, flags | F_CONTINUE))


def loaded_20(run: Run) -> list[str]:
    return [f"load {run.own_hook}", "open", f"bulk {PING}"]


def requests_four() -> tuple[str, str, str]:
    flags = FLAGS_20 | F_FOUR
    return (stream_request(48, 15, SAMPLES_20, flags | F_KEEP),
            stream_request(48, 15, SAMPLES_20, flags | F_KEEP | F_CONTINUE),
            stream_request(1, 15, SAMPLES_20, flags | F_CONTINUE))


PUT_IMAGE = f"second put 0x{SECOND_AT:08x} {(SECOND_BYTES + 3) & ~3}"
CLEAR_READY = f"second set 0x{SECOND_PAGE:08x} 0x00000000"
SET_OURS = f"second set 0x{IDLE_AT:08x} 0x{IDLE_OURS:08x}"
SET_STOCK = f"second set 0x{IDLE_AT:08x} 0x{IDLE_STOCK:08x}"
SECOND_LOADED = [PUT_IMAGE, CLEAR_READY, SET_OURS, "second core runs"]
ONE_INSTEAD = "one antenna (2) instead"


def loaded_four(run: Run) -> list[str]:
    load, *rest = loaded_20(run)
    return [load, *SECOND_LOADED, *rest]


def test_four_requests(binary: Path, tmp: str) -> None:
    """All four antennas, asked for or by default: the second core's program first, its idle loop's word last."""
    for antennas in (4, None):
        run = Run(binary, tmp, 20, antennas=antennas).start()
        run.wait_outs(8)
        assert run.end(stop=True) == 0, run.err
        check_requests(run.outs(), *requests_four())
        assert steps(run) == loaded_four(run) + tuned(GAIN_20) + ["put back 0"], steps(run)
        assert "ant=all " in run.err and "instead" not in run.err and run.stat("agc") == 0, run.err


def test_four_not_at_10(binary: Path, tmp: str) -> None:
    """At 10 MHz the Analog mod's program sends four antennas by itself: nothing there changes."""
    for antennas in (1, 4, None):
        run = Run(binary, tmp, 10, antennas=antennas).start()
        run.wait_outs(4)
        assert run.end(stop=True) == 0, run.err
        check_requests(run.outs(), FIRST_10, MORE_10, LAST_10)
        assert steps(run) == [f"load {run.analog_hook}", "open", *tuned(-5), "put back 0"], steps(run)


def check_one_instead(run: Run, loading: list[str], why: str) -> None:
    """The start goes on with one antenna, says why once, and asks for four only if the second core is ready."""
    run.start().wait_outs(6)
    assert run.end(stop=True) == 0, run.err
    check_requests(run.outs(), *requests_20())
    assert steps(run) == loading + ["open", f"bulk {PING}", *tuned(GAIN_20), "put back 0"], steps(run)
    said = [line for line in run.err.splitlines() if ONE_INSTEAD in line]
    assert len(said) == 1 and why in said[0], run.err
    assert run.stat("ant") == 2, run.err


def test_four_image_refused(binary: Path, tmp: str) -> None:
    """An image that is missing or does not fit is not sent at all; one that arrived wrong anywhere is never started."""
    for size, why in ((None, "cannot be read"), (SECOND_ROOM + 1, "6913 bytes"), (0x9000, "36864 bytes"), (511, "511 bytes")):
        run = Run(binary, tmp, 20, antennas=4)
        if size is None:
            run.second.unlink()
        else:
            run.second.write_bytes(bytes(size))
        check_one_instead(run, [f"load {run.own_hook}"], why)
    for at in (0, 1111, SECOND_BYTES - 1):
        run = Run(binary, tmp, 20, antennas=4, second_flip=at)
        check_one_instead(run, [f"load {run.own_hook}", PUT_IMAGE], f"0x{SECOND_AT + (at & ~3):08x}")


def test_four_largest_image(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20, antennas=4)
    run.second.write_bytes(bytes(i * 11 % 253 for i in range(SECOND_ROOM)))
    run.start().wait_outs(4)
    assert run.end(stop=True) == 0, run.err
    assert steps(run)[1:3] == [f"second put 0x{SECOND_AT:08x} {SECOND_ROOM}", CLEAR_READY], steps(run)
    check_requests(run.outs(), *requests_four())


def test_four_idle_word(binary: Path, tmp: str) -> None:
    """Another word in the second core's idle loop: unknown firmware, or a program of ours that may be running there."""
    for word in (0x12345678, IDLE_OURS):
        run = Run(binary, tmp, 20, antennas=4, idle_then=word)
        if word == IDLE_OURS:
            run.start().wait_outs(4)
            assert run.end(stop=True) == 0, run.err
            assert not [line for line in run.log() if line.startswith(("second put", "second set"))], run.log()
            check_requests(run.outs(), *requests_20())
        else:
            check_one_instead(run, [f"load {run.own_hook}"], f"0x{word:08x}")
        # Where the check of all the firmware's words sees it, nothing at all is written, for one antenna neither.
        for antennas in (1, 4):
            run = Run(binary, tmp, 20, antennas=antennas, idle=word)
            assert run.start().end() == 1
            assert f"CP IDLE_PATCH (0x{IDLE_AT:08x}): got 0x{word:08x}" in run.err, run.err
            assert run.log() == [f"load {run.own_hook}", "put back 0"], run.log()


def test_four_half_loaded(binary: Path, tmp: str) -> None:
    """What cannot leave the second core in doubt goes on with one antenna; what can, loads the radio again without it."""
    load = lambda run: f"load {run.own_hook}"
    run = Run(binary, tmp, 20, antennas=4, second="page kept")
    check_one_instead(run, [load(run), PUT_IMAGE, CLEAR_READY], "ready")
    run = Run(binary, tmp, 20, antennas=4, second="idle kept")
    check_one_instead(run, [load(run), PUT_IMAGE, CLEAR_READY, SET_OURS, SET_STOCK], "idle")
    for fault, before in (("no transfer", [PUT_IMAGE]), ("no page", [PUT_IMAGE, CLEAR_READY]),
                          ("idle lost", [PUT_IMAGE, CLEAR_READY, SET_OURS, SET_STOCK])):
        run = Run(binary, tmp, 20, antennas=4, second=fault)
        check_one_instead(run, [load(run), *before, load(run)], "")


def test_four_hiccups(binary: Path, tmp: str) -> None:
    """Every word is read wrong or not at all, and right the second time: that alone does not cost three antennas."""
    run = Run(binary, tmp, 20, antennas=4, second="hiccups").start()
    run.wait_outs(4)
    assert run.end(stop=True) == 0, run.err
    assert steps(run) == loaded_four(run) + tuned(GAIN_20) + ["put back 0"], steps(run)
    check_requests(run.outs(), *requests_four())


def test_four_killed_half_way(binary: Path, tmp: str) -> None:
    """Killed with the image in the radio and the idle word not written: the second core is as DJI left it, and the
    guardian puts the radio back."""
    run = Run(binary, tmp, 20, antennas=4, second="killed").start()
    assert run.end() == -signal.SIGKILL, run.err
    assert run.log() == [f"load {run.own_hook}", PUT_IMAGE, CLEAR_READY, f"killed with the idle word 0x{IDLE_STOCK:08x}",
                         "put back 0"], run.log()


def test_four_second_start(binary: Path, tmp: str) -> None:
    """The next start in the same tree resets the radio and loads all of it anew, over what the one before left."""
    run = Run(binary, tmp, 20, antennas=4)
    for _ in range(2):
        run.start().wait_outs(len(run.outs()) + 4)
        assert run.end(stop=True) == 0, run.err
    assert steps(run) == 2 * (loaded_four(run) + tuned(GAIN_20) + ["put back 0"]), steps(run)


def starts(run: Run) -> list[str]:
    """The requests that begin a stream."""
    return [o for o in run.outs() if len(o) == 48 and not int.from_bytes(bytes.fromhex(o[40:]), "little") & F_CONTINUE]


def test_four_stream_lost(binary: Path, tmp: str) -> None:
    """The radio's program refuses four antennas, its second core falls silent, or their stream keeps failing: one line in
    the log, and one antenna from then on."""
    four, one = requests_four()[0], requests_20()[0]
    for env, asked, why in (({"four": "refused"}, 1, "refuses them"), ({"four": "silent"}, 2, "second core fell silent"),
                            ({"four": "unflagged"}, 3, "keeps failing"), ({"fault": "magic", "faulty": 3}, 3, "keeps failing"),
                            ({"fault": "stall", "faulty": 3}, 3, "keeps failing")):
        run = Run(binary, tmp, 20, antennas=4, **env).start()
        end = time.monotonic() + 20
        while one not in run.outs() and time.monotonic() < end:
            time.sleep(0.05)
        run.wait_outs(len(run.outs()) + 6)
        assert run.end(stop=True) == 0, run.err
        assert starts(run) == [four] * asked + [one], (env, starts(run), run.err)
        said = [line for line in run.err.splitlines() if ONE_INSTEAD in line]
        assert len(said) == 1 and why in said[0], (env, run.err)
        assert run.outs()[-2:] == list(requests_20()[1:]) and run.stat("ant") == 2, (env, run.err)
        assert steps(run) == loaded_four(run) + tuned(GAIN_20) + ["put back 0"], (env, steps(run))


def test_four_recovers(binary: Path, tmp: str) -> None:
    """A failure or two that pass leave all four antennas."""
    run = Run(binary, tmp, 20, antennas=4, fault="magic", faulty=2).start()
    run.wait_outs(12)
    assert run.end(stop=True) == 0, run.err
    assert starts(run) == [requests_four()[0]] * 3 and "instead" not in run.err, (starts(run), run.err)


def test_four_rare_failures(binary: Path, tmp: str) -> None:
    """Failures far apart do not add up over a flight; streams that all end early do."""
    four, one = requests_four()[0], requests_20()[0]
    run = Run(binary, tmp, 20, antennas=4, fault="magic", faulty=4, fault_from=10080, us=0).start()
    run.wait_outs(4 * 211 + 6, seconds=90)
    assert run.end(stop=True) == 0, run.err
    assert starts(run) == [four] * 5 and ONE_INSTEAD not in run.err, (starts(run), run.err)
    run = Run(binary, tmp, 20, antennas=4, fault="magic", faulty=3, fault_from=960, us=0).start()
    run.wait_outs(3 * 21 + 6)
    assert run.end(stop=True) == 0, run.err
    assert starts(run) == [four] * 3 + [one] and run.err.count(ONE_INSTEAD) == 1, (starts(run), run.err)


def test_four_then_nothing(binary: Path, tmp: str) -> None:
    """One antenna gets its own tries after four failed; then the radio goes back."""
    run = Run(binary, tmp, 20, antennas=4, fault="magic")
    assert run.start().end() == 1, run.err
    assert starts(run) == [requests_four()[0]] * 3 + [requests_20()[0]] * 4, starts(run)
    assert "USB stream failed 3 times" in run.err and steps(run)[-1] == "put back 0", run.err


def test_four_level(binary: Path, tmp: str) -> None:
    """The size of a sample says nothing with four antennas: the header's peak alone tells that a receiver clips, and the
    gain control, which goes by the samples, stays off."""
    for peak, level in ((127, 1280), (80, 2047)):
        run = Run(binary, tmp, 20, antennas=4, peak=peak, level=level, us=100)
        run.env["FALCON_SDR_AGC"] = "1"
        run.start().wait_outs(40)
        time.sleep(1.0)
        assert run.end(stop=True) == 0, run.err
        check_requests(run.outs(), *requests_four())
        said = run.err.count("the signal clips at a gain of 20 dB, set FALCON_GAIN_DB lower")
        assert said == (1 if level == 2047 else 0) and run.stat("clip") == said, (level, run.err)


def test_four_gain_afterwards(binary: Path, tmp: str) -> None:
    """The gain control that was asked for works once one antenna took over, at the start or in the middle."""
    for env in ({"four": "refused"}, {"second": "page kept"}):
        run = Run(binary, tmp, 20, antennas=4, peak=127, shifts="2", level=2047, us=100, **env)
        run.env.update(FALCON_SDR_AGC="1", FALCON_GAIN_DB="-5")
        check_gain(run.start(), requests_20()[1])
        assert run.stat("agc") == 1, (env, run.err)


def test_four_decodes(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20, antennas=4, iq=capture("mcs2.one"), us=1500)
    assert decoded(run) == PACKETS and "ant=all " in run.err, run.err


def test_20_requests(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20)
    run.env["FALCON_RADIO_HOOK_PATH"] = str(run.analog_hook)  # names the Analog mod's program: not for this stream
    run.start().wait_outs(8)
    assert run.end(stop=True) == 0, run.err
    check_requests(run.outs(), *requests_20())
    assert steps(run) == loaded_20(run) + tuned(GAIN_20) + ["put back 0"], steps(run)
    assert run.stat("usb_lost") == 0 and run.stat("ant") == 2 and run.stat("agc") == 0, run.err


def test_warm_start(binary: Path, tmp: str) -> None:
    """The watchdog stops at 82 C. A start needs less than 75, or it would run into that again and again."""
    run = Run(binary, tmp, 20, soc=75000).start()
    assert run.end() == REFUSED_EXIT and run.log() == [] and "too warm to start (75 C" in run.err, (run.log(), run.err)
    run = Run(binary, tmp, 20, soc=74900).start()
    run.wait_outs(4)
    assert run.end(stop=True) == 0, run.err


def test_hot_while_loading(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20, soc_then=82000).start()
    assert run.end() == 1 and "got too hot (82 C)" in run.err, run.err
    assert run.log() == [f"load {run.own_hook}", "put back 0"], run.log()


def test_armed_while_the_service_stops(binary: Path, tmp: str) -> None:
    """The radio is still DJI's and the aircraft uses it: no reset, neither for the load nor at the end."""
    run = Run(binary, tmp, 20, armed=1).start()
    assert run.end() == 1 and "O4 aircraft is armed" in run.err, run.err
    assert run.log() == [f"load {run.own_hook}", "service on"], run.log()


def test_guardian_killed(binary: Path, tmp: str) -> None:
    """The receiver stops, in the middle of a load too, and puts the radio back itself."""
    for when in ("load", "stream"):
        run = Run(binary, tmp, 20, guardian=when).start()
        assert run.end() == 1 and "guardian is gone" in run.err, run.err
        assert steps(run)[-2:] == ["guardian killed", "put back 0 by the receiver"], (when, steps(run))
        assert when == "stream" or len(run.log()) == 3, run.log()


def test_20_choices(binary: Path, tmp: str) -> None:
    """The antenna, the radio's 500 kHz shift and the gain can be set for a test on the bench."""
    run = Run(binary, tmp, 20)
    run.env.update(FALCON_SDR_ANT="1", OIPC_ONBOARD_NCO="1", FALCON_GAIN_DB="12")
    run.start().wait_outs(4)
    assert run.end(stop=True) == 0, run.err
    check_requests(run.outs(), *requests_20(antenna=1, nco=True))
    assert steps(run) == loaded_20(run) + tuned(12) + ["put back 0"], steps(run)
    assert "antenna 1, 500 kHz shift on, gain 12 dB fixed" in run.err, run.err


def test_20_wrong_program(binary: Path, tmp: str) -> None:
    for answer in (0x4F490002, 0x4F440001, 0):
        run = Run(binary, tmp, 20, ping=answer)
        assert run.start().end() == 1, run.err
        assert f"answers 0x{answer:08x}" in run.err, run.err
        assert run.log() == loaded_20(run) + ["put back 0"], run.log()


def test_20_wrong_byte(binary: Path, tmp: str) -> None:
    """The loader checks a few words. A byte that arrived wrong anywhere else is found before the radio is tuned."""
    for at in (1, 3333, OWN_HOOK_BYTES - 1):
        run = Run(binary, tmp, 20, flip=at)
        assert run.start().end() == 1, run.err
        assert f"differs from openipc_radio_hook.bin at byte {at} " in run.err, run.err
        assert run.log() == loaded_20(run) + ["put back 0"], run.log()


def test_20_missing_hook(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20)
    run.own_hook.unlink()
    assert run.start().end() == REFUSED_EXIT
    assert "openipc_radio_hook.bin" in run.err and "analog mod missing" not in run.err, run.err
    assert run.log() == [], run.log()


def test_20_guards(binary: Path, tmp: str) -> None:
    """What keeps the 10 MHz receiver away from the radio does so at 20 MHz too."""
    for why, message in (("flying", "O4 aircraft armed"), ("no analog", "Analog FPV mod must be installed"),
                         ("size", "hook size out of bounds")):
        for width in (10, 20):
            run = Run(binary, tmp, width)
            if why == "flying":
                (run.analog / "flying").touch()
            elif why == "no analog":
                (run.root / "run/analog/status").unlink()
            else:
                (run.own_hook if width == 20 else run.analog_hook).write_bytes(bytes(0x6001))
            assert run.start().end() == REFUSED_EXIT
            assert message in run.err, run.err
            assert run.log() == [], run.log()


def test_20_wrong_format(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20, fault="format").start()
    assert run.end() == 1
    assert "does not send 8-bit samples at 30.72 MS/s (format 6)" in run.err, run.err
    assert run.outs().count(requests_20()[0]) == 1, "asked again for what this program does not have"
    assert steps(run)[-1] == "put back 0", steps(run)


def test_20_refused(binary: Path, tmp: str) -> None:
    """The program sends no stream of another kind, and none if it cannot shift by 500 kHz: asking again is no use."""
    for nco in ("0", "1"):
        run = Run(binary, tmp, 20, fault="refused")
        run.env["OIPC_ONBOARD_NCO"] = nco
        assert run.start().end() == 1, run.err
        said = "refuses the stream" + (", perhaps because of the 500 kHz shift (OIPC_ONBOARD_NCO)" if nco == "1" else "")
        assert said + " --" in run.err, run.err
        assert run.outs() == [requests_20(nco=nco == "1")[0]], run.outs()
        assert steps(run)[-1] == "put back 0", steps(run)


# What this mod's radio program refuses to write: the pads and converters, the other cores' reset, the modem.
REFUSED = {"PADS": (0x40005000, 0x40006000), "AFE": (0x48058000, 0x4805A000),
           "CORE_REL": (0x50013150, 0x50013160), "MODEM": (0x52000000, 0x53000000)}


def written(run: Run) -> list[int]:
    """The addresses of all writes that went to the radio's program."""
    found = []
    for line in run.log():
        if line.startswith(("out ", "bulk ")):
            words = [w[0] for w in struct.iter_unpack("<I", bytes.fromhex(line.split()[1]))]
            if words[1] == CMD_WRITE:
                found += words[6::2]
    return found


def test_20_writes(binary: Path, tmp: str) -> None:
    """Parking, tuning, the gain before and during the stream: nothing the radio's program would refuse."""
    rule = Path(__file__).parent.parent / "fw/hook/g3_fw.h"
    if rule.exists():
        text = rule.read_text()
        for name, ends in REFUSED.items():
            for end, value in zip(("FIRST", "END"), ends):
                assert int(re.search(rf"#define G3_{name}_{end}\s+(0x\w+?)u", text)[1], 0) == value, name
    run = Run(binary, tmp, 20, peak=127, us=100)
    run.env["FALCON_SDR_AGC"] = "1"
    run.start().wait_outs(40)
    assert run.end(stop=True) == 0, run.err
    addresses = written(run)
    assert len(addresses) >= 4 + 19 + 19, addresses
    bad = [hex(a) for a in addresses if any(first <= a < end for first, end in REFUSED.values())]
    assert not bad, f"refused by the radio's program: {bad}"


def test_20_faults(binary: Path, tmp: str) -> None:
    for fault in ("length", "magic", "count", "short", "stall"):
        expect_stream_failure(Run(binary, tmp, 20, fault=fault), requests_20()[0])
    expect_stream_failure(Run(binary, tmp, 20, shifts="9"), requests_20()[0])


def test_20_late(binary: Path, tmp: str) -> None:
    """The first answer of a stream may take over a second, the ones that follow may not. A stop does not wait for it."""
    run = Run(binary, tmp, 20, late=1500).start()
    run.wait_outs(6)
    assert run.end(stop=True) == 0, run.err
    assert starts(run) == [requests_20()[0]], starts(run)
    run = Run(binary, tmp, 20, late=30000).start()
    run.wait_outs(1)
    begin = time.monotonic()
    assert run.end(stop=True) == 0, run.err
    assert time.monotonic() - begin < 1.5, "the stop waited for the radio"
    run = Run(binary, tmp, 20, deaf=1500).start()
    end = time.monotonic() + 10
    while len(starts(run)) < 2 and time.monotonic() < end:
        time.sleep(0.05)
    assert run.end(stop=True) == 0, run.err
    assert len(starts(run)) == 2, starts(run)


def test_20_lost(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 20, fault="lost").start()
    run.wait_outs(6)
    assert run.end(stop=True) == 0, run.err
    assert run.stat("usb_lost") >= 1000 and run.stat("usb_lost") % 1000 == 0, run.err


def test_20_gain(binary: Path, tmp: str) -> None:
    """With the gain control on, the level is the one before packing: a frame that names full scale and whose small
    shift hides it still turns the gain down. Off, the gain stays."""
    run = Run(binary, tmp, 20, peak=127, shifts="2", level=2047, us=100)
    run.env.update(FALCON_SDR_AGC="1", FALCON_GAIN_DB="-5")
    check_gain(run.start(), requests_20()[1])
    run = Run(binary, tmp, 20, peak=127, us=100).start()
    run.wait_outs(40)
    assert run.end(stop=True) == 0, run.err
    check_requests(run.outs(), *requests_20())


def test_20_clips(binary: Path, tmp: str) -> None:
    """The gain does not move by itself: the log says when it is too high, and how to set another. Few of a frame's
    samples are looked at; its header has the peak of all."""
    for peak, level in ((127, 2047), (80, 2047), (80, 1280)):
        run = Run(binary, tmp, 20, peak=peak, level=level).start()
        time.sleep(1.5)
        assert run.end(stop=True) == 0, run.err
        said = run.err.count("the signal clips at a gain of 20 dB, set FALCON_GAIN_DB lower")
        assert said == (1 if level == 2047 else 0), run.err


def capture(name: str) -> Path:
    return Path(sys.argv[2]) / name


def decoded(run: Run) -> int:
    """Good packets, once the whole capture went through. A busy machine may decode late: the program is told not to
    give up on a late burst, and has over a second to empty its queue, which it throws away when it is stopped."""
    run.env["FALCON_SP2_REORDER_HOLD_MS"] = "0"
    samples = Path(run.env["OIPC_FAKE_RADIO_IQ"]).stat().st_size // (2 if run.width == 20 else 8)
    chunk = 48 * SAMPLES_20 if run.width == 20 else 64 * 3966
    run.start().wait_outs(samples // chunk + 24)
    assert run.end(stop=True) == 0, run.err
    return run.stat("fcs_ok")


PACKETS = 40
HALF_THE_CORES = (len(os.sched_getaffinity(0)) + 1) // 2


def test_10_decodes(binary: Path, tmp: str) -> None:
    run = Run(binary, tmp, 10, iq=capture("mcs2.four"), us=700)
    assert decoded(run) == PACKETS, run.err


def test_20_decodes(binary: Path, tmp: str) -> None:
    """HT20 at 30.72 MS/s has the samples of half-clocked HT10 at 15.36 MS/s, with every frequency twice as high."""
    names = ("mcs1", "mcs2", "mcs3", "mcs4", "centred", "up", "down", "up_far", "down_far")
    runs = [Run(binary, tmp, 20, iq=capture(name + ".one"), us=1500) for name in names]
    with ThreadPoolExecutor(min(3, HALF_THE_CORES)) as pool:
        for name, run, good in zip(names, runs, pool.map(decoded, runs)):
            assert good == PACKETS, f"{name}: {run.err}"
            assert run.stat("ant") == 2, "packets are told to come from another antenna"


def test_20_shift_changes(binary: Path, tmp: str) -> None:
    """A program may pick a packing shift per frame; within a packet the level must not jump."""
    for name, shifts in (("low", "4 2"), ("mcs2", "4 5")):
        run = Run(binary, tmp, 20, iq=capture(name + ".one"), us=1500, shifts=shifts)
        assert decoded(run) == PACKETS, f"{shifts}: {run.err}"


def forwarded(run: Run) -> list[bytes]:
    """The payloads that reach the next program over UDP, in the order they arrive."""
    got: list[bytes] = []
    done = threading.Event()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(0.2)
        run.port = sock.getsockname()[1]

        def listen() -> None:
            while True:
                try:
                    got.append(sock.recv(65536)[WRXFWD_BYTES:])
                except socket.timeout:
                    if done.is_set():
                        return

        listener = threading.Thread(target=listen)
        listener.start()
        try:
            decoded(run)
        finally:
            done.set()
            listener.join()
    return got


def decoder_limit(name: str) -> int:
    text = (Path(__file__).parent.parent / "service/onboard/ofdm_types.h").read_text()
    return int(re.search(rf"#define {name}\s+(\d+)u", text)[1])


def burst_of(binary: Path, tmp: str, lengths: list[int], every: int) -> tuple[Run, list[tuple[int, int, int]]]:
    """A capture where each packet is found as a burst of such frames. What came out: packet, place in the burst, length."""
    run = Run(binary, tmp, 20, iq=capture("mcs2.one"), us=1500, frames=" ".join(map(str, lengths)), every=every)
    return run, [(*struct.unpack_from("<HH", p), len(p) + 28) for p in forwarded(run)]


def test_20_burst_of_frames(binary: Path, tmp: str) -> None:
    """All frames of a burst are handed on, in the order they were sent, up to the longest the decoder takes."""
    longest = decoder_limit("OFDM_MAX_PSDU_BYTES")
    for lengths in ([300, 60], [60, longest, 1500]):
        run, got = burst_of(binary, tmp, lengths, 1)
        assert got == [(p, k, n) for p in range(PACKETS) for k, n in enumerate(lengths)], (got, run.err)
        assert run.stat("frame_drop") == 0 and "more frames" not in run.err, run.err


def test_20_burst_too_full(binary: Path, tmp: str) -> None:
    """No burst that the decoder takes has more frames than this, or more bytes. If one does, the rest is counted."""
    raw = decoder_limit("OFDM_MAX_BURST_RAW")
    longest = decoder_limit("OFDM_MAX_PSDU_BYTES")
    most, most_bytes = raw // 1228 + 1, raw * 1625 // 6144
    many, rest = divmod(most_bytes, longest)
    for lengths, kept in (([40] * (most + 5), list(range(most))),
                          ([longest] * many + [rest + 1, rest], [*range(many), many + 1]),
                          ([100, longest + 1, 100], [0, 2])):
        run, got = burst_of(binary, tmp, lengths, 8)
        assert got == [(p, k, lengths[k]) for p in range(0, PACKETS, 8) for k in kept], (got, run.err)
        assert run.stat("frame_drop") == (len(lengths) - len(kept)) * len(range(0, PACKETS, 8)), run.err
        assert run.err.count("a burst had more frames than fit") == 1, run.err


def test_20_joined_frames(binary: Path, tmp: str) -> None:
    """The same with the real decoder: frames 4 us apart, which reach it as one burst. Needs the transmitter and the
    decoder that know such bursts."""
    if not (Path(__file__).parent / "onboard_ht_modes.py").exists():
        raise Skipped("no test/onboard_ht_modes.py")
    import numpy as np
    import onboard_ht_modes as ht

    def frame(seq: int, size: int = 600, mcs: int = 2, broken: bool = False) -> np.ndarray:
        psdu = bytearray(ht.make_psdu(size, seq))
        if broken:
            psdu[40] ^= 1
        return ht.frame(bytes(psdu), mcs, seed=1 + seq)

    waves = [ht.joined(f, 80) for f in (
        [frame(0), frame(1)], [frame(2), frame(3), frame(4)], [frame(5, broken=True), frame(6)],
        [frame(7), frame(8, broken=True), frame(9)], [ht.block_ack(), frame(10)], [frame(11)],
        [frame(12, 4053, 4), frame(13, 4053, 3), frame(14, 60)])]
    path = Path(tmp) / "joined.one"
    ht.receive(np.random.default_rng(5), waves, 1, 30.0).tofile(path)
    run = Run(binary, tmp, 20, iq=path, us=1500)
    sizes = {12: 4053, 13: 4053, 14: 60}
    want = [ht.make_psdu(sizes.get(i, 600), i)[24:-4] for i in range(15) if i not in (5, 8)]
    got = forwarded(run)
    assert got == want, ([(want.index(p) if p in want else "?") for p in got], run.err)
    assert run.stat("bursts") == len(waves), run.err


def test_20_switched_off(binary: Path, tmp: str) -> None:
    """The build for a decoder without 20 MHz says so before it touches the radio; 10 MHz is as ever."""
    binary = Path(sys.argv[3])
    run = Run(binary, tmp, 20)
    assert run.start().end() == 2
    assert "this build cannot decode 20 MHz yet" in run.err, run.err
    assert run.log() == [], run.log()
    run = Run(binary, tmp, 10).start()
    run.wait_outs(4)
    assert run.end(stop=True) == 0, run.err
    check_requests(run.outs(), FIRST_10, MORE_10, LAST_10)


def test_20_recovers(binary: Path, tmp: str) -> None:
    """One failed stream costs its samples only."""
    run = Run(binary, tmp, 20, iq=capture("mcs2.one"), us=1500, fault="magic", faulty=1)
    assert decoded(run) > PACKETS // 3, run.err
    assert run.outs().count(requests_20()[0]) == 2, run.outs()


def main() -> int:
    binary = Path(sys.argv[1])
    only = sys.argv[4:]
    tests = {n: f for n, f in globals().items() if n.startswith("test_") and (not only or n in only)}
    bad = 0
    with tempfile.TemporaryDirectory(dir=binary.parent) as tmp, ThreadPoolExecutor(min(6, HALF_THE_CORES)) as pool:
        jobs = {name: pool.submit(f, binary, tmp) for name, f in tests.items()}
        for name, job in jobs.items():
            try:
                job.result()
                print(f"{name}: ok", flush=True)
            except Skipped as e:
                print(f"{name}: skipped: {e}", flush=True)
            except AssertionError as e:
                bad += 1
                print(f"{name}: FAILED: {e}", flush=True)
    return 1 if bad or not tests else 0


if __name__ == "__main__":
    raise SystemExit(main())
