#!/usr/bin/env python3
"""
fft64.py: the 64-point transform of the 10 MHz receiver on the Sparrow2 CEVA-XC DSP,
built from the kernels in third_party/ceva-sdk and run in its simulator. It has not
run on goggles.

The kernel halves three times in the column pass and once in the row pass, 1/16 in
all; ofdm_fft64_q15() scales by 1/64. So a block is brought down until every |I| and
|Q| is at most PEAK, where no bin can leave 16 bits (64 * 1.415 * PEAK / 16 < 32768),
and the result is in units of 16 * X instead of C's X / 64.

SPDX-License-Identifier: AGPL-3.0-or-later
"""
from __future__ import annotations

import dataclasses
import struct
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "third_party" / "ceva-sdk"))
import ceva_asm as ca  # noqa: E402
import ceva_sim  # noqa: E402
import dsp_kernels as kern  # noqa: E402

PEAK = 5792
DIV = 16
CODE, CELLS, IN, OUT, SCRATCH = 0x1000, 0x100, 0x30000, 0x34000, 0x38000


class Fft64:
    def __init__(self) -> None:
        spec = next(s for s in kern.FFT_SPECS if s.n == 64)
        # The first flag of each pass has no effect: that stage has no halving form.
        spec = dataclasses.replace(spec, s1=(False, True), s2=(False, True, True, True))
        self.tables = kern.build_fft_tables(specs=(spec,))
        a = ca.CevaAsm(CODE)
        a.sp_init_dmem()
        a.vec_init(enable_stride=True, include_modg=True)
        a.vlbf(1, "vps0")
        a.vlbf(3, "vmsn0")
        a.nop(8)
        kern.emit_fourstep_fft_body(a, spec, self.tables, CELLS, CELLS + 4, CELLS + 8)
        a.nop(8)
        a.halt()
        a.nop(4)
        kern.emit_sub_transpose_4x4(a)
        kern.emit_sub_bitrev_stage0(a, 1, "sub_stage0_v1")
        kern.emit_sub_fft_stage(a, 1, True, "sub_stage_v1_div2")
        kern.emit_sub_fft_stage(a, 1, False, "sub_stage_v1_nosc")
        kern.emit_sub_twiddle_mul(a)
        kern.emit_sub_pack_rows(a, 4, "sub_pack_4")
        _, self.words = a.finalize(align_bytes=32)

    def run(self, iq: np.ndarray) -> tuple[np.ndarray, int]:
        """`iq`: 64 rows of int16 I, Q with magnitude at most PEAK. Returns the bins in the same layout and the packets."""
        assert iq.shape == (64, 2) and np.abs(iq.astype(int)).max() <= PEAK
        s = ceva_sim.CevaSim(self.words, base_addr=CODE, strict_timing=True)
        s.load_bytes(self.tables.base_dmem, self.tables.blob)
        s.load_bytes(CELLS, struct.pack("<3I", IN, OUT, SCRATCH))
        s.load_bytes(IN, iq.astype("<i2").tobytes())
        packets = s.run(start_addr=CODE, max_packets=20000)
        return np.frombuffer(bytes(s.dump_bytes(OUT, 256)), "<i2").reshape(64, 2).copy(), packets
