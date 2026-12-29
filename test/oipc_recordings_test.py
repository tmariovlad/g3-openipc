#!/usr/bin/env python3
"""tools/iq_recording.py on simulated recordings: HackRF files and the frames of OpenOFDM's IQ recorder.

The simulated receivers are written here from the file formats, not with the tool's own functions. With the path of
the decoder benchmark as argument the converted files are also decoded; without it that part is left out.
"""
# SPDX-License-Identifier: AGPL-3.0-or-later
from __future__ import annotations

import ast
import contextlib
import io
import json
import re
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "iq_recording.py"
sys.path.insert(0, str(ROOT / "tools"))
import iq_recording  # noqa: E402
import make_ofdm_vectors as m  # noqa: E402

FREQ_MHZ = 5805
GAP_US = 150


def psdu(seq: int, size: int) -> bytes:
    """A wfb-ng frame of `size` bytes with the body onboard_synth_payload.h checks."""
    air = bytes((seq * 17 + j) & 0xFF for j in range(size - 28))
    return m.build_psdu(air, m.channel_id(7669206, 0), seq << 4)


def ht_packets(count: int, mcs: int, size: int, **header) -> list[np.ndarray]:
    return [m.modulate_ht10_psdu(psdu(k, size), mcs, scrambler_seed=1 + k, **header) for k in range(count)]


def legacy_packet(rate: int, length: int, symbols: int, rng: np.random.Generator) -> np.ndarray:
    parts = [*m.build_lstf_lltf(), m.lsig_symbol(rate, length)]
    parts += [m.bpsk_sig_symbol(rng.integers(0, 2, 48).tolist(), 1 + k, 1.0) for k in range(symbols)]
    return np.concatenate(parts)


def fft_resample(x: np.ndarray, up: int, down: int) -> np.ndarray:
    """The whole signal at once, band limited."""
    n = -(-len(x) // down) * down
    spec = np.fft.fftshift(np.fft.fft(x, n))
    out = np.zeros(n // down * up, dtype=np.complex128)
    k = min(n, len(out))
    out[len(out) // 2 - k // 2 : len(out) // 2 - k // 2 + k] = spec[n // 2 - k // 2 : n // 2 - k // 2 + k]
    return np.fft.ifft(np.fft.ifftshift(out)) * (up / down)


def on_air(bursts: list[np.ndarray], width_mhz: int, rate: int, *, offset_hz: float = 0.0, snr_db: float = 25.0,
           seed: int = 1, edge_filter_mhz: float = 0.0) -> np.ndarray:
    """Bursts of a `width_mhz` channel with pauses, as samples at `rate` with mean burst power 1, plus noise."""
    gap = np.zeros(GAP_US * width_mhz, dtype=np.complex128)
    parts = [gap]
    for b in bursts:
        parts += [b / np.sqrt(np.mean(np.abs(b) ** 2)), gap]
    x = np.concatenate(parts)
    g = int(np.gcd(rate, width_mhz * 1_000_000))
    x = fft_resample(x, rate // g, width_mhz * 1_000_000 // g)
    x = x * np.exp(2j * np.pi * offset_hz / rate * np.arange(len(x)))
    if edge_filter_mhz:
        spec = np.fft.fft(x)
        f = np.abs(np.fft.fftfreq(len(x), 1e6 / rate))
        x = np.fft.ifft(spec / np.sqrt(1 + (f / edge_filter_mhz) ** 20))
    rng = np.random.default_rng(seed)
    sd = np.sqrt(0.5 / 10 ** (snr_db / 10))
    return x + rng.normal(0, sd, len(x)) + 1j * rng.normal(0, sd, len(x))


def hackrf_file(path: Path, x: np.ndarray, rms: float = 24.0, dc: complex = 6 - 4j) -> Path:
    """What hackrf_transfer -r writes: int8 I, int8 Q, with the receiver's constant offset."""
    y = x * rms + dc
    iq = np.stack([y.real, y.imag], axis=1)
    path.write_bytes(np.clip(np.rint(iq), -128, 127).astype(np.int8).tobytes())
    return path


def iqp_frames(x: np.ndarray, fmt: int, n: int, shifts: list[int], rms: float, lost: dict[int, int]) -> bytes:
    """Frames of the radio program: header (magic, seq, fmt, shift, n, peak, lost), then 8+8 or 6+6 bits a sample."""
    full = np.rint(np.stack([x.real, x.imag], axis=1) * rms).astype(np.int64)
    out, pos, seq = [], 0, 0
    while pos + n <= len(full):
        gone = lost.get(seq, 0)
        pos += gone
        part, shift = full[pos : pos + n], shifts[seq % len(shifts)]
        if len(part) < n:
            break
        peak = int(np.abs(part).max())
        v = part >> shift
        if fmt == 9:
            v = np.clip(v, -32, 31) & 63
            words = v[0::2, 0] | v[0::2, 1] << 6 | v[1::2, 0] << 12 | v[1::2, 1] << 18
            body = np.stack([words & 255, words >> 8 & 255, words >> 16 & 255], axis=1).astype(np.uint8).tobytes()
        else:
            body = np.clip(v, -128, 127).astype(np.int8).tobytes()
        out.append(struct.pack("<IHBBHHI", 0x31505149, seq & 0xFFFF, fmt, shift, n, peak, gone) + body)
        pos += n
        seq += 1
    return b"".join(out)


def sidecar(path: Path, fmt_name: str, rate: int, parts: list[str]) -> None:
    path.write_text(json.dumps({
        "format": "openofdm-iqp-1", "sample_format": fmt_name, "rate_hz": rate, "freq_mhz": FREQ_MHZ, "nco_500k": True,
        "antenna": 2, "gain_mode": "fixed", "gain_db_start": 11, "start_unix_us": 1798000000123456, "parts": parts,
        "gain_changes": [{"sample": 0, "frame": 0, "gain_db": 11}], "complete": True}))


def run(*args, code: int = 0, program: bool = False) -> str:
    """The tool's command line, in this process to save time or, for some, as the user starts it"""
    if program:
        p = subprocess.run([sys.executable, str(TOOL), *map(str, args)], capture_output=True, text=True, timeout=60)
        got, stdout, stderr = p.returncode, p.stdout, p.stderr
    else:
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            got = iq_recording.main([str(a) for a in args])
        stdout, stderr = out.getvalue(), err.getvalue()
    text = stdout + stderr
    assert "Traceback" not in text, text
    assert got == code, f"exit {got}, not {code}, of {args}:\n{text}"
    assert text.isascii(), "a Windows console cannot print all of this:\n" + text
    if code == 2:
        assert stderr.startswith("iq_recording: ") and stderr.count("\n") == 1, stderr
    return text


def number(pattern: str, text: str) -> float:
    hit = re.search(pattern, text)
    assert hit, f"no /{pattern}/ in:\n{text}"
    return float(hit.group(1))


def near(got: float, want: float, tol: float, what: str) -> None:
    assert abs(got - want) <= tol, f"{what}: {got}, not {want} +- {tol}"


def header(path: Path) -> tuple:
    return struct.unpack(m.FIQ1_HDR_FMT, path.read_bytes()[:64])


def decode(bench: str | None, fiq1: Path, packets: int, size: int, label: str) -> None:
    if bench is None:
        return
    out = subprocess.check_output([bench, str(fiq1), "--phy", "auto"], text=True, timeout=60)
    got = {k: int(number(rf"\b{k}=(\d+)", out)) for k in ("fcs_ok", "fcs_bad", "payload_bad", "bytes")}
    want = {"fcs_ok": packets, "fcs_bad": 0, "payload_bad": 0, "bytes": packets * size}
    assert got == want, f"{label}: {got}, not {want}\n{out}"
    print(f"decoded {label}: {packets} of {packets}")


def test_hackrf(tmp: Path, bench: str | None) -> None:
    count, size = 6, 700
    cases = [(10, 2, 60e3), (10, 4, -60e3), (10, 1, 215e3), (20, 2, 60e3), (20, 3, -60e3), (20, 2, -215e3)]
    for width, mcs, offset in cases:
        label = f"HackRF {width} MHz MCS {mcs} {offset / 1e3:+.0f} kHz"
        x = on_air(ht_packets(count, mcs, size), width, 20_000_000, offset_hz=offset)
        rec = hackrf_file(tmp / "h.iq", x)
        out = tmp / "h.fiq1"
        # the width is found by the tool in one half of the cases, given in the other
        given = ["--width", width] if mcs in (3, 4) else []
        text = run("convert", rec, out, "--freq-mhz", FREQ_MHZ, *given, program=offset == 60e3)
        rate = 15_360_000 if width == 10 else 30_720_000
        h = header(out)
        assert h[:7] == (m.FIQ1_MAGIC, 1, 64, rate, FREQ_MHZ, 4 if width == 10 else 5, 1), h
        assert h[10] == (out.stat().st_size - 64) // 2, "sample count in the header"
        near(h[10] / rate, len(x) / 20e6, 2e-6, "duration")
        near(number(r"([+-]\d+) kHz from the centre", text), offset / 1e3, 3, label + " offset")
        near(number(r"bursts at (-[\d.]+) dBFS", text), 20 * np.log10(24 / 127), 0.7, label + " level")
        near(number(r"([\d.]+) % clipped", text), 0.0, 0.005, label + " clipping")
        air_us = m.ht_burst_samples_10m(size, mcs) / width
        near(number(r"longest (\d+) us", text), air_us, 4, label + " burst length")
        assert int(number(r"(\d+) bursts", text)) == count, text
        decode(bench, out, count, size, label)


def test_resampler() -> None:
    """Every sample where it belongs, at the seams of the blocks too"""
    for rate_in, rate_out, width in ((20, 30.72, 20), (20, 15.36, 10), (30.72, 15.36, 10), (27, 30.72, 20), (27, 15.36, 10)):
        fi, fo = round(rate_in * 1e6), round(rate_out * 1e6)
        r = iq_recording.Resampler(fi, fo, 0.48e6 * width, 0.6e6 * width)
        n = 3 * r.block + 1234
        tones = [-0.45e6 * width, 0.1e6 * width + 77, 0.44e6 * width]

        def signal(rate: int, a: int, b: int) -> np.ndarray:
            return sum(np.exp(2j * np.pi * f / rate * np.arange(a, b)) for f in tones)

        y = np.concatenate(list(r.stream(lambda a, k: signal(fi, a, a + k), 0, n)))
        assert len(y) == -(-n * fo // fi), f"{rate_in} to {rate_out}: {len(y)} samples"
        inner = slice(r.pad * 2, len(y) - r.pad * 2)
        error = np.abs(y - signal(fo, 0, len(y)))[inner].max()
        assert error < 0.003, f"{rate_in} to {rate_out} MS/s: error {error}"


def test_offset_option(tmp: Path, bench: str | None) -> None:
    """500 kHz off, as a wrong frequency correction in the radio would leave it, brought back by the option."""
    x = on_air(ht_packets(6, 2, 700), 20, 20_000_000, offset_hz=500e3)
    rec = hackrf_file(tmp / "o.iq", x)
    text = run("convert", rec, tmp / "o.fiq1")
    near(number(r"([+-]\d+) kHz from the centre", text), 500, 3, "offset")
    assert "--offset-khz 500" in text, text
    text = run("convert", rec, tmp / "o2.fiq1", "--offset-khz", 500)
    decode(bench, tmp / "o2.fiq1", 6, 700, "500 kHz corrected")
    for khz in (-500, 1000):                            # a recorder on 5806 or 5804 MHz, a sender on 5805
        y = on_air(ht_packets(4, 2, 700), 10, 20_000_000, offset_hz=khz * 1e3)
        near(number(r"([+-]\d+) kHz from the centre", run("analyse", hackrf_file(tmp / "o3.iq", y))), khz, 3, "10 MHz, offset")
    text = run("analyse", tmp / "o2.fiq1")
    near(number(r"([+-]\d+) kHz from the centre", text), 0, 3, "offset after the correction")


def test_level_report(tmp: Path) -> None:
    x = on_air(ht_packets(4, 2, 700), 10, 20_000_000)
    text = run("analyse", hackrf_file(tmp / "loud.iq", x, rms=130.0))
    y = np.rint(np.stack([x.real, x.imag], axis=1) * 130 + [6, -4])
    bursts = np.repeat(np.convolve(np.abs(x[: len(x) // 20 * 20]).reshape(-1, 20).mean(1), np.ones(3) / 3, "same") > 0.5, 20)
    want = 100 * np.mean(((y > 126) | (y < -127)).any(axis=1)[: len(bursts)][bursts])
    near(number(r"([\d.]+) % clipped", text), want, want / 20, "clipped share")
    assert "TOO STRONG" in text and "farther" in text, text
    text = run("analyse", hackrf_file(tmp / "weak.iq", on_air(ht_packets(4, 2, 700), 10, 20_000_000), rms=2.0))
    assert "WEAK" in text, text


def test_iqp(tmp: Path, bench: str | None) -> None:
    count, size = 6, 700
    # the first is the goggles on 5806 MHz with a sender on 5805
    for width, fmt, name, rate, n, khz in ((20, 12, "IQ88_30M", 30_720_000, 15864, -1000), (10, 12, "IQ88_30M", 30_720_000, 15864, 17),
                                           (20, 9, "IQ66_27M", 27_000_000, 10580, 17)):
        label = f"IQ recorder {name}, {width} MHz"
        x = on_air(ht_packets(count, 2, size), width, rate, offset_hz=khz * 1e3)
        # samples lost in the first pause, before any packet; frames with different shifts
        pause = x[: rate // 10_000]
        x = np.concatenate([np.resize(pause, 2 * n + 20), x, np.resize(pause, n)])
        stream = iqp_frames(x, fmt, n, [3, 4, 2] if fmt == 12 else [4, 5], 160.0 if fmt == 12 else 330.0, {1: 500})
        d = tmp / f"card{fmt}_{width}"
        d.mkdir()
        cut = len(stream) // 2 - 1001               # a part ends anywhere in a frame
        (d / "IQ_0007.iqp").write_bytes(stream[:cut])
        (d / "IQ_0007_2.iqp").write_bytes(stream[cut:])
        sidecar(d / "IQ_0007.json", name, rate, ["IQ_0007.iqp", "IQ_0007_2.iqp"])
        text = run("convert", d / "IQ_0007.iqp", d / "o.fiq1", *(["--offset-khz", khz] if abs(khz) > 250 else []))
        near(number(r"([+-]\d+) kHz from the centre", text), khz, 3, label + " offset")
        h = header(d / "o.fiq1")
        out_rate = 15_360_000 if width == 10 else 30_720_000
        assert h[3:7] == (out_rate, FREQ_MHZ, 4 if width == 10 else 5, 1) and h[9] == 11, h
        assert h[11] == round(500 * out_rate / rate) and h[13] == 1798000000, h
        # one scale for all frames, whatever their shift: within the rounding of the largest one, except where it was cut
        got, cut_off = iq_recording.open_recording(d / "IQ_0007.iqp", 0).read(2 * n + 520, 3 * n)
        want = x[2 * n + 520 : 5 * n + 520] * (160.0 if fmt == 12 else 330.0)
        worst = np.maximum(np.abs((got - want).real), np.abs((got - want).imag))[~cut_off].max()
        assert worst <= (9 if fmt == 12 else 17), f"{label}: {worst} off"
        frames = stream.count(b"IQP1")
        near(h[10] / out_rate, (frames * n + 500) / rate, 2e-6, label + " duration")
        assert "500 samples lost" in text, text
        decode(bench, d / "o.fiq1", count, size, label)
        text = run("analyse", d / "IQ_0007.iqp")
        assert f"{width} MHz, HT, MCS 2 (QPSK 3/4)" in text and "The goggles can receive this" in text, text


GOOD = "The goggles can receive this"
# what the decoder would have to take for each case to be receivable
LEARN = {"STBC": {"stbc": 1}, "LDPC": {"ldpc": True}, "both, 10 MHz": {"ldpc": True, "stbc": 1}, "short GI": {"short_gi": True},
         "MCS 0": {"mcs": 0}, "MCS 5": {"mcs": 5}, "MCS 9": {"mcs": 9}, "40 MHz": {"width": 40}, "5 MHz": {"width": 5}}


def test_analyser_names_settings(tmp: Path) -> None:
    rng = np.random.default_rng(5)
    dec = dict(count=5, mcs=2, size=700)
    support = iq_recording.DECODER
    # packets, width, exit code, words that must be there, words that must not
    cases = [
        ("right, 10 MHz", ht_packets(**dec), 10, 0, ["10 MHz, HT, MCS 2 (QPSK 3/4), BCC, no STBC, long guard interval, 700 bytes", GOOD, "width 10"], ["stbc 0", "ldpc 0"]),
        ("right, 20 MHz", ht_packets(**dec), 20, 0, ["20 MHz, HT, MCS 2 (QPSK 3/4), BCC, no STBC, long guard interval, 700 bytes", GOOD, "width 20"], ["stbc 0", "ldpc 0"]),
        ("STBC", ht_packets(**dec, stbc=1), 20, 1, [", STBC,", "broadcast.stbc 0"], ["ldpc 0", GOOD]),
        ("LDPC", ht_packets(**dec, ldpc=True), 20, 1, [", LDPC,", "broadcast.ldpc 0"], ["stbc 0", GOOD]),
        ("both, 10 MHz", ht_packets(**dec, ldpc=True, stbc=1), 10, 1, ["LDPC, STBC,", "broadcast.ldpc 0", "broadcast.stbc 0"], ["guard interval is short"]),
        ("short GI", ht_packets(**dec, short_gi=True), 20, 1, ["short guard interval", "guard interval is short"], ["ldpc 0", "stbc 0", GOOD]),
        ("MCS 0", ht_packets(5, 2, 300, announce_mcs=0), 20, 1, ["MCS 0 (BPSK 1/2)", "broadcast.mcs_index 2"], [GOOD]),
        ("MCS 5", ht_packets(**dec, announce_mcs=5), 10, 1, ["MCS 5 (64-QAM 2/3)", "broadcast.mcs_index 2"], [GOOD]),
        ("MCS 9", ht_packets(**dec, announce_mcs=9), 20, 1, ["MCS 9 (QPSK 1/2, two streams)", "broadcast.mcs_index 2"], [GOOD]),
        ("40 MHz", ht_packets(**dec, bw40=True), 20, 1, ["40 MHz, HT", "wireless.width 20"], [GOOD]),
        ("5 MHz", ht_packets(**dec), 5, 1, ["5 MHz, HT, MCS 2", "narrower"], [GOOD]),
        ("long packets", ht_packets(3, 4, 4500), 20, 1, ["4500 bytes", "wireless.mlink 1500"], [GOOD]),
        ("too long for MCS 1", ht_packets(3, 1, 1500), 20, 1, ["1500 bytes", "broadcast.mcs_index 2"], [GOOD, "mlink"]),
        ("legacy", [legacy_packet(0xB, 200, 40, rng) for _ in range(4)], 20, 1, ["20 MHz, legacy 802.11a, 6 Mb/s, 200 bytes", "no HT"], [GOOD]),
        ("legacy, 10 MHz", [legacy_packet(0xE, 300, 40, rng) for _ in range(4)], 10, 1, ["10 MHz, legacy 802.11a, 9 Mb/s, 300 bytes", "no HT"], [GOOD]),
    ]
    if iq_recording.fits(1500, 1):                          # the buffers of the decoder have grown
        cases = [c for c in cases if c[0] != "too long for MCS 1"]
    for number_of_case, (label, bursts, width, code, there, absent) in enumerate(cases):
        # a mode the decoder has learnt since is still named, but no longer a reason
        learnt = [key for key in LEARN.get(label, {}) if LEARN[label][key] in support[key]]
        if learnt:
            text = run("analyse", hackrf_file(tmp / "a.iq", on_air(bursts, width, 20_000_000)), code=0 if len(learnt) == len(LEARN[label]) else 1)
            assert there[0] in text, f"{label}: no '{there[0]}' in:\n{text}"
            continue
        offset = 60e3 if number_of_case % 2 else -60e3
        text = run("analyse", hackrf_file(tmp / "a.iq", on_air(bursts, width, 20_000_000, offset_hz=offset)), code=code)
        for words in there:
            assert words in text, f"{label}: no '{words}' in:\n{text}"
        for words in absent:
            assert words not in text, f"{label}: '{words}' is wrong in:\n{text}"
        reasons = [w for w in there if "cast." in w or "less." in w or w in ("narrower", "no HT", "guard interval is short")]
        assert text.count("  - ") == len(reasons), f"{label}:\n{text}"
    print(f"named {len(cases)} kinds of signal")


def test_modes_of_the_decoder(tmp: Path, bench: str | None) -> None:
    """The table DECODER says what the decoder does with such headers. When it learns a mode, change that line."""
    size = 700
    cases = [("stbc", 1), ("stbc", 2), ("ldpc", True), ("short_gi", True), *(("mcs", k) for k in (*range(8), 9, 15))]
    for key, value in cases:
        burst = ht_packets(3, 2, size, **{"announce_mcs" if key == "mcs" else key: value})
        rec = hackrf_file(tmp / "m.iq", on_air(burst, 20, 20_000_000))
        r = iq_recording.open_recording(rec, 20_000_000)
        groups, unknown = iq_recording.group_bursts(r, iq_recording.survey(r, 0, r.n), 60)
        assert len(groups) == 1 and not unknown and getattr(groups[0].header, key) == value, (key, value, groups)
        if bench:
            run("convert", rec, tmp / "m.fiq1")
            out = subprocess.check_output([bench, str(tmp / "m.fiq1"), "--phy", "auto"], text=True, timeout=60)
            taken = int(number(r"htsig_ok=(\d+)", out)) == 3
            assert taken == (value in iq_recording.DECODER[key]), f"{key} {value}: DECODER is wrong, the decoder says {out}"


def test_analyser_two_senders(tmp: Path) -> None:
    """A router's short frames on the channel do not hide what the air unit sends."""
    rng = np.random.default_rng(6)
    ours = ht_packets(5, 2, 700, ldpc=True, bw40=True)      # 40 MHz: a mode the goggles will not learn
    mixed = [b for k in range(5) for b in (legacy_packet(0xB, 360, 121, rng), ours[k], legacy_packet(0xB, 360, 121, rng))]
    text = run("analyse", hackrf_file(tmp / "two.iq", on_air(mixed, 20, 20_000_000)), code=1)
    assert "legacy 802.11a, 6 Mb/s" in text and "LDPC, no STBC" in text, text
    assert text.index("LDPC, no STBC") < text.index("legacy 802.11a"), text


def test_analyser_without_a_header(tmp: Path) -> None:
    rng = np.random.default_rng(7)
    noise = rng.normal(0, 3, 400_000) + 1j * rng.normal(0, 3, 400_000)
    text = run("analyse", hackrf_file(tmp / "n.iq", noise, rms=1.0), code=1)
    assert "No bursts" in text and "channel" in text, text
    # packets of something else: bursts of noise 6 MHz wide
    wide = [fft_resample(rng.normal(size=3000) + 1j * rng.normal(size=3000), 10, 3) for _ in range(5)]
    text = run("analyse", hackrf_file(tmp / "x.iq", on_air(wide, 20, 20_000_000)), code=1)
    assert "no Wi-Fi header" in text, text
    near(number(r"about ([\d.]+) MHz wide", text), 6, 0.6, "measured width")


def test_analyser_sees_the_narrow_filter(tmp: Path) -> None:
    bursts = ht_packets(5, 2, 700)
    text = run("analyse", hackrf_file(tmp / "f.iq", on_air(bursts, 20, 20_000_000, edge_filter_mhz=7.0)))
    assert "-b 20000000" in text, text
    text = run("analyse", hackrf_file(tmp / "f.iq", on_air(bursts, 20, 20_000_000)))
    assert "-b 20000000" not in text, text


def test_bad_files(tmp: Path) -> None:
    good = hackrf_file(tmp / "good.iq", on_air(ht_packets(3, 2, 300), 20, 20_000_000)).read_bytes()
    x = on_air(ht_packets(4, 2, 700), 20, 30_720_000)
    stream = iqp_frames(x, 12, 4000, [2], 210.0, {})
    bad = {
        "missing": (None, "no such file"), "empty": (b"", "empty"), "one": (b"\x01", "too short"),
        "short": (good[:2000], "too short"), "zeros": (bytes(400_000), "nothing"),
        "wav": (b"RIFF\x00\x00\x00\x00WAVEfmt " + good, "WAV"),
        "header_only.iqp": (stream[:16], "too short"), "cut.iqp": (stream[:9], "too short"),
        "wrong_start.iqp": (stream[5:], "frame header"), "text.iqp": (b"not a recording\n" * 100, "frame header"),
        "fm.iqp": (struct.pack("<IHBBHHI", 0x31505149, 0, 1, 2, 4000, 9, 0) + bytes(8000), "format 1"),
        "odd.fiq1": (struct.pack("<IHH", m.FIQ1_MAGIC, 9, 64) + bytes(400), "FIQ1"),
        "fiq1_cut.fiq1": (struct.pack("<IHH", m.FIQ1_MAGIC, 1, 64), "too short"),
    }
    for name, (data, words) in bad.items():
        path = tmp / name
        if data is not None:
            path.write_bytes(data)
        for args in (["analyse", path], ["convert", path, tmp / "bad.out", "--width", "20"]):
            text = run(*args, code=2, program=name in ("missing", "empty", "text.iqp"))
            assert words in text and name in text, f"{name}: {text}"
            assert not (tmp / "bad.out").exists() and not list(tmp.glob("*.part")), "a useless output was left"

    # damage after the start: what is before it is used, and said
    frame = 16 + 8000
    (tmp / "hit.iqp").write_bytes(stream[: 9 * frame] + b"\xff" * 50 + stream[9 * frame :])
    text = run("analyse", tmp / "hit.iqp")
    assert "damaged" in text and "MCS 2" in text, text
    (tmp / "end.iqp").write_bytes(stream[: 9 * frame + 777])
    assert "cut off" in run("analyse", tmp / "end.iqp")
    (tmp / "IQ_0001.iqp").write_bytes(stream)
    (tmp / "IQ_0001.json").write_text("{ \"freq_mhz\": 58")
    assert "IQ_0001.json" in run("analyse", tmp / "IQ_0001.iqp")
    (tmp / "IQ_0001.json").write_text("[1]")
    assert "IQ_0001.json" in run("analyse", tmp / "IQ_0001.iqp")

    rec = tmp / "good.iq"
    rec.write_bytes(good)
    replace, iq_recording.os.replace = iq_recording.os.replace, lambda a, b: (_ for _ in ()).throw(OSError(28, "No space left on device", "x"))
    try:
        assert "No space left" in run("convert", rec, tmp / "full.fiq1", code=2) and not list(tmp.glob("full*"))
    finally:
        iq_recording.os.replace = replace
    assert "same file" in run("convert", rec, rec, code=2) and rec.read_bytes() == good
    assert "rate" in run("analyse", rec, "--rate", 20_000_003, code=2)
    assert "rate" in run("convert", rec, tmp / "x", "--rate", 8_000_000, "--width", 20, code=2)
    assert "folder" in run("convert", rec, tmp / "no" / "x", code=2)
    assert "--start" in run("analyse", rec, "--start", 99, code=2)
    assert "folder" in run("analyse", tmp, code=2)
    noise = np.random.default_rng(8).normal(0, 3, (200_000, 2)).astype(np.int8).tobytes()
    (tmp / "noise.iq").write_bytes(noise)
    assert "--width" in run("convert", tmp / "noise.iq", tmp / "x", code=2)


def test_window_and_long_file(tmp: Path, bench: str | None) -> None:
    """Many blocks of the converter: no packet may be hurt where two of them meet, and a window cuts by time."""
    count, size = 48, 500
    x = on_air(ht_packets(count, 2, size), 10, 20_000_000, offset_hz=-40e3)
    rec = hackrf_file(tmp / "long.iq", x)
    run("convert", rec, tmp / "long.fiq1", "--offset-khz", -40)
    decode(bench, tmp / "long.fiq1", count, size, "long file")
    one = (m.ht_burst_samples_10m(size, 2) + GAP_US * 10) / 10e6
    text = run("convert", rec, tmp / "win.fiq1", "--start", 8 * one, "--seconds", 5 * one)
    assert int(number(r"(\d+) bursts", text)) == 5, text
    decode(bench, tmp / "win.fiq1", 5, size, "5 packets out of the middle")


def test_portable() -> None:
    """The user's PC runs Windows: nothing outside numpy and modules it has."""
    allowed = {"__future__", "argparse", "dataclasses", "json", "math", "os", "re", "struct", "sys", "pathlib", "typing",
               "numpy", "make_ofdm_vectors"}
    names = set()
    for node in ast.walk(ast.parse(TOOL.read_text(encoding="utf-8"))):
        if isinstance(node, ast.Import):
            names |= {a.name.split(".")[0] for a in node.names}
        elif isinstance(node, ast.ImportFrom):
            names.add(node.module.split(".")[0])
    assert names <= allowed, names - allowed


def main() -> int:
    bench = sys.argv[1] if len(sys.argv) > 1 else None
    if bench is None:
        print("no decoder given: conversions are checked, but not decoded")
    with tempfile.TemporaryDirectory() as td:
        for test in (test_portable, test_resampler, test_hackrf, test_offset_option, test_iqp, test_window_and_long_file, test_level_report,
                     test_analyser_names_settings, test_modes_of_the_decoder, test_analyser_two_senders, test_analyser_without_a_header,
                     test_analyser_sees_the_narrow_filter, test_bad_files):
            tmp = Path(td) / test.__name__
            tmp.mkdir()
            began = time.monotonic()
            code = test.__code__
            args = {"tmp": tmp, "bench": bench}
            test(**{k: args[k] for k in code.co_varnames[: code.co_argcount]})
            print(f"ok {test.__name__} ({time.monotonic() - began:.1f} s)", flush=True)
    print("oipc_recordings_test passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
