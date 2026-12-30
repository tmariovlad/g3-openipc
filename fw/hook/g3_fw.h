// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (c) 2026 LAP87 and contributors (https://github.com/LAP87/OpenDJI, sdr/): the L1C words below, MIT License
/*
 * Addresses, instruction words and table values of DJI's radio firmware, Goggles 3 (e3t_zv902) 01.00.1600 only. On any
 * other firmware they are wrong. Kept by hand; nothing here was measured by this project.
 *
 * Origin: https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4). The TG_* values are the zv902
 * column of its contract.json, under the names its generator gives them (gen/tg_open_ofdm_contract.h); the others stood in
 * fw/hook/hook.c.
 */
#ifndef OIPC_G3_FW_H
#define OIPC_G3_FW_H

/* ---- The application core's firmware (ap.img): functions, Thumb (bit 0 set) ---- */
#define TG_SYMBOLS_OMC_INIT          0x0000a625u   /* the start function the hook takes the place of, and calls */
#define TG_SYMBOLS_KAL_TASK_CREATE   0x0001e3d1u
#define TG_SYMBOLS_VTASK_DELAY       0x00031809u
#define TG_SYMBOLS_XTASK_GET_TICK    0x000350edu
#define TG_SYMBOLS_DEV_FIND_NAME     0x0000e311u
#define TG_SYMBOLS_DEV_OPEN_ID       0x0000e36du
#define TG_SYMBOLS_DEV_READ          0x0000e399u
#define TG_SYMBOLS_DEV_WRITE         0x0000e425u

/* ---- The capture engine: where the physical layer core (L1C) keeps the address of its registers, L1C's control words for it,
 * and the address ---- */
#define TG_RADIO_L1C_DUMP_BASE_PTR   0x71202780u
#define TG_RADIO_L1C_RXDFE_DUMP_CTL  0x71203634u
#define TG_RADIO_IQ_DUMP_FALLBACK    0x50020000u

/* ---- The channels of the video link's search and what is tuned: five words, bandwidth code << 16 | channel, twice for each
 * of two slots; the channel now in use stands in the low 16 bits of CUR_NF ---- */
#define TG_TUNE_CUR_NF               0x71248f7cu
#define TG_TUNE_CUR_NF_SHIFT         0
#define TG_TUNE_SCAN_BW              0x71286ab0u
#define TG_TUNE_SLOT_A               0x71286ab8u
#define TG_TUNE_SLOT_BW              0x71286abcu
#define TG_TUNE_SLOT_B               0x71286ac4u
#define TG_TUNE_SLOT_B_BW            0x71286ac8u
#define TG_TUNE_STOCK                { 0x00040a00u, 0x08560001u, 0x00000005u, 0x00040a00u, 0x00050856u }

/* ---- L1C code: two branches of the search that end its listening, and the call that halves the receivers at 20 MHz ---- */
#define TG_SEARCH_BR                 0x7302a690u
#define TG_SEARCH_STOCK              0xe027e146u
#define TG_SEARCH_HOLD_WORD          0xe11ae11bu   /* both to the search's own "keep listening" exit */
#define TG_SEARCH_RX_COUNT           0x7302f8a8u
#define TG_SEARCH_RX_COUNT_STOCK     0xfe1ff7fbu   /* bl limit */
#define TG_SEARCH_RX_COUNT_ALL       0xbf004608u   /* mov r0, r1; nop */

/* ---- The delay calibration L1C keeps for each of the four receivers: the table in use, 0x1c apart, and the result it is
 * copied from, 0x24 apart ---- */
#define TG_CAL_MODE_G2               0x7120ec30u
#define TG_CAL_RESULT_G2             0x73194b30u

/* ---- The four receivers: a millisecond counter that runs while one is on, and its power meter; 0x1000 apart ---- */
#define TG_RXDFE_TICKS_BASE          0x520410b8u
#define TG_RXDFE_POWER_BASE          0x52041038u

/* The search's state: 2 while it is held; writing 1 opens a fresh receive window */
#define L1C_SEARCH_STATE_REG  0x71248f40u

/* ---- L1C code and literals of the receive path that a stream changes; the hook checks the anchor words before it writes ----
 * 1. Wideband RX passband (Door 1 RFIC analog LPF + Door 2 RXDFE ChFIR bypass):
 *    - Door 1: stock L1C @ 0x710129c0 holds the bw=5 RX-only analog baseband LPF multiplier
 *      (stock 0x0002127f -> fc ~ +/-10.1 MHz; 0x00014000 -> fc ~ +/-16.5 MHz, ~33 MHz RF BW).
 *      Only read inside L1C's [r1,#2]==1 RX SPI branch; never touches TX LPF registers.
 *      0x710129e0 low16 (0x2000 -> 0x2001) disables the freq_same && bw_same SPI cache-skip so L1C
 *      re-commits 0x7700|r7 when toggling narrowband <-> wideband on the same channel.
 *    - Door 2: stock L1C @ 0x71015d44 (`bic #8` 0x0008f020 -> `orr #8` 0x0008f040) sets RXDFE
 *      descriptor +0x18 bit 3 to bypass the +/-9.5 MHz LTE Channel FIR (+38.8 dB at +/-11.72 MHz)
 *      while preserving the /8 Half-Band Decimators.
 * 2. Hardware RXDFE +500 kHz NCO:
 *    - stock L1C @ 0x71016862..0x71016869 computes desc[+0x74] (NCO step). Replacing the 8-byte
 *      bl; bl with `movw r0, #lo; movt r0, #hi` shifts Sparrow2's X.5 MHz Band 4 LO grid onto
 *      exact integer-MHz channels (f_NCO = f_ADC = 247.000 MHz -> +500 kHz = 0x0084a9fa). */
#define L1C_RFIC_RC_CAL       0x7120109eu  /* uint16_t rc_cal[2] */
#define L1C_LPF_MULT_ADDR     0x710129c0u
#define L1C_LPF_MULT_STOCK    0x0002127fu  /* stock bw=5: fc ~ +/-10.1 MHz */
#define L1C_LPF_MULT_WB33M    0x00014000u  /* wideband 33 MHz: fc ~ +/-16.5 MHz (-0.87 dB @ +/-11.72 MHz) */
#define L1C_LPF_SKIP_ADDR     0x710129e0u
#define L1C_CHFIR_ADDR        0x71015d44u
#define L1C_CHFIR_ON          0x0008f020u  /* bic.w r0, r0, #8 */
#define L1C_CHFIR_BYPASS      0x0008f040u  /* orr.w r0, r0, #8 */
#define L1C_NCO_PATCH_ADDR    0x71016862u
#define AFE_PLL_FBDIV_REG     0x48058120u  /* stock 0x25 -> N=38 -> f_ADC = 52*38/8 = 247.000 MHz */
#define L1C_LPF_ANCHOR0_ADDR     0x710129bcu
#define L1C_LPF_ANCHOR0          0x2000109eu
#define L1C_LPF_ANCHOR1_ADDR     0x710129c4u
#define L1C_LPF_ANCHOR1          0x0001c2f0u
#define L1C_LPF_SKIP_HI          0xf8b1u
#define L1C_LPF_SKIP_ON          0x2000u
#define L1C_LPF_SKIP_OFF         0x2001u
#define L1C_NCO_ANCHOR0_ADDR     0x7101685cu
#define L1C_NCO_ANCHOR0          0x4628221fu
#define L1C_NCO_ANCHOR1_ADDR     0x7101686au
#define L1C_NCO_ANCHOR1          0x6760u
#define L1C_NCO_ANCHOR2_ADDR     0x7101686cu
#define L1C_NCO_ANCHOR2          0x67a06c70u
#define L1C_NCO_STOCK            { 0xf02fu, 0xff2bu, 0xf02fu, 0xfbd1u }   /* the two calls */

/* ---- Never written for a request (write_rule.h): everything the transmitter and its power amplifiers hang on ----
 * Origin: fw/ant4w/hook/l1c/rfic.c of the project above, and dsp/m7/l1c/ and docs/tx_power_and_cal.md of
 * https://github.com/bkleiner/tinkerglass-mod-fpvos at commit 544bb5f. */
/* The registers that release the other cores from reset */
#define G3_CORE_REL_FIRST     0x50013150u
#define G3_CORE_REL_END       0x50013160u
/* The pads: whether the amplifiers' pins (0x400050d0..0x400051dc) are the radio's at all */
#define G3_PADS_FIRST         0x40005000u
#define G3_PADS_END           0x40006000u
/* The converters: the transmit ones at 0x480580a0 and 0x48059400..0x480597ff, among the receive ones */
#define G3_AFE_FIRST          0x48058000u
#define G3_AFE_END            0x4805a000u
/* The whole modem block. In it: the amplifiers' enable bits, 0x5200c814, with the antenna switches (..c810, ..c818) and
 * the pins' output drivers (..c82c, ..c834, ..c868 to ..c870); the timed sequencer (0x52000800, 0x52000c10) and its
 * memory (0x5200d000, 0x5200d800), which can set those bits by itself; the buses to the radio chip and its power supply
 * (0x52008800 and on, 0x52100000); the receive front end (0x52040000 and on), the transmit one (0x52080000..0x5209ffff) */
#define G3_MODEM_FIRST        0x52000000u
#define G3_MODEM_END          0x53000000u

/* ---- Two registers the ping answer shows: the first of the receive front end, and one beside the amplifiers' ---- */
#define G3_PING_REG0          0x52040000u
#define G3_PING_REG1          0x5200c000u

/* ---- Shared RAM ---- */
/* Where the ring may live. Measured on the G3 with the capture stopped: stock keeps writing 16-bit I/Q to
 * 0x73200000..0x73277fff at 10 MHz (2026-12-07) and to twice that, 0x73200000..0x732effff, at 20 MHz (2026-12-09), and
 * from 0x733c0000 up, inside the "dump area" 0x731d8000..0x733bffff. A ring across stock's part carries its samples in
 * every lap: as 8-bit I/Q of four antennas they were 16 times too loud, torn lines every 4 ms and the gain pulled down.
 * 0x732f0000..0x733bffff is quiet at both: 6 subframes of ring and the frame buffer. */
#define PK_RING_BASE  0x732f8000u
#define PK_OUT_CACHED 0x733ac000u                /* frame buffer right after the ring, inside R13 (64 KiB, to 0x733bc000) */

/* The hook's windows on it (memory protection unit: base, and size with attributes) */
#define G3_SHARERAM_BASE      0x73000000u
#define G3_SHARERAM_RASR      0x1308002bu   /* 4 MiB, read and write, not cached, no code */
#define G3_L1C_BASE           0x71000000u
#define G3_L1C_RASR           0x13080027u   /* 1 MiB, the same */
#define G3_RING_WIN_BASE      0x73200000u
#define TG_RING_MPU_RASR      0x130b8729u   /* 2 MiB, write-back, without its parts 0, 1, 2 and 7: 0x732c0000..0x733bffff */
#define G3_OUT_WIN_BASE       0x61180000u
#define G3_OUT_WIN_RASR       0x13029f25u   /* 512 KiB, write-through, only its parts 5 and 6: 0x611d0000..0x611effff */

/* ---- The second Cortex-M7 (cp.img), for the combining of four antennas ----
 * Origin: fw/hook/cp_offload.h, cp_hook.c and cp_hook.ld of the project above; it names tinkerglass-mod-analog as its own. */
/* Free instruction RAM after its firmware, as it sees it and as the boot loader does */
#define G3_CP_HOOK_AT         0x0006e500u
#define G3_CP_HOOK_LOAD       0x7006e500u
#define G3_CP_HOOK_ROOM       0x1b00u
/* Its idle loop, one word: wfi; b.n .-2. The loader makes it a jump to the hook, b.w 0x6e500 */
#define G3_CP_IDLE_AT         0x70004118u
#define G3_CP_IDLE_STOCK      0xe7fdbf30u
#define G3_CP_IDLE_OURS       0xb9f2f06au
/* Boot loader RAM both cores see: the frame, the second core's data, the page they talk through */
#define G3_CP_OUT             0x611d0000u
#define G3_CP_DATA            0x611fe000u
#define G3_CP_CTRL            0x611ff000u
/* The second core's windows (memory protection unit) */
#define G3_CP_RING_RASR       0x13028329u   /* on G3_RING_WIN_BASE: 2 MiB, write-through, 0x73280000..0x733bffff */
#define G3_CP_LK_BASE         0x61180000u
#define G3_CP_LK_RASR         0x03030025u   /* 512 KiB, write-back */
#define G3_CP_CTRL_RASR       0x13080017u   /* 4 KiB, not cached */

/* ---- The USB driver's pool of transfer buffers, and unused boot loader RAM for bigger ones ---- */
#define USB_POOL        0x61021bb8u
#define USB_POOL_NODES  5u
#define USB_NODE_SIZE   0x83cu
#define USB_NODE_CAP    0x800u
#define USB_NODE_MAGIC  0x0002f0b3u
#define USB_BIG_BASE    0x61100000u     /* 0x61100000..0x6117ffff: zero and untouched under load */
#define USB_BIG_CAP     0x8000u
#define USB_NODE_FIRST  0x61000000u     /* the driver's nodes lie from here up to USB_BIG_BASE */

#endif /* OIPC_G3_FW_H */
