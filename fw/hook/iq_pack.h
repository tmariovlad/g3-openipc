// SPDX-License-Identifier: MIT
// Copyright (c) 2026 LAP87 and contributors (https://github.com/LAP87/OpenDJI, sdr/)
// Copied from view/iq_pack.h of https://github.com/OpenOFDM/openofdm at commit d744b93 (v0.2.4). Changed: only what one
// antenna at 30.72 MS/s and 8 + 8 bits (IQP_FMT_IQ88_30M) needs is left, and the shift is the same in every frame; numbers and
// layouts are the same.
/*
 * iq_pack.h: the stream of samples the hook sends over USB. The capture ring has 8 bytes a sample (int16 I, int16 Q, and a
 * word of zeros where a second antenna's would be), 245.8 MB/s; here a sample becomes 2 bytes, 61.4 MB/s.
 *
 * The byte is bits [11:4] of the 16-bit sample (OIPC_HOOK_SHIFT), in every frame. The original picks them from the level of the
 * frame before, which suits a signal that is always there. Wi-Fi comes in packets: after a frame of noise the bits would be
 * the lowest ones, and the packet that starts in the next frame would be cut off.
 *
 * Integer only, no libc: it is compiled into the hook and into the tests.
 */

#ifndef ODJI_IQ_PACK_H
#define ODJI_IQ_PACK_H

#include <stdint.h>
#include "../../include/oipc_radio_hook.h"

#define IQP_MAGIC        0x31505149u   /* "IQP1" little-endian: start of every frame */
#define IQP_FMT_IQ88_30M 12u           /* 30.72 MS/s, the ring as it is, 8+8-bit I/Q, one antenna */
#define IQP_FMT_PAUSE    0x80u         /* in a frame header's fmt: `lost` holds a receiver pause */

/* Every frame: this header, then `n` samples, [int8 I, int8 Q] each, oldest first */
struct iqp_frame_hdr {
    uint32_t magic;     /* IQP_MAGIC */
    uint16_t seq;       /* frame counter, wraps */
    uint8_t  fmt;       /* IQP_FMT_*, with IQP_FMT_PAUSE if `lost` holds a receiver pause */
    uint8_t  shift;     /* OIPC_HOOK_SHIFT: bit position of the payload's least significant bit in the int16 samples */
    uint16_t n;         /* payload samples: the stream's frame size, or fewer in the frame that
                           ends at a receiver pause (the transfer keeps its size) */
    uint16_t peak;      /* max(|I|, |Q|) seen in this frame (sparse scan): the receiver's signal level */
    uint32_t lost;      /* samples missing between the previous frame and this one: skipped by
                           the reader after a ring overrun, or never received because the
                           receiver paused (the stock radio stops it for whole milliseconds) */
};

/* CMD_IQ_STREAM_PACKED  a0 = frames (0 = 256), a1 = antenna mask, one bit (0 = 0x04) or, with IQP_F_FOUR, 0x0f,
 *                       a2 = samples per frame (0 = the most; header + payload is rounded down
 *                            to a multiple of 1024 bytes so every frame is whole USB packets),
 *                       a3 = IQP_F_* flags
 *   -> odji_rsp { status = IQP_STATUS(...), len = bytes that follow }, then `frames` frames,
 *      then one struct iqp_stats. A request the hook cannot serve: status 0, len 0.
 */
#define CMD_IQ_STREAM_PACKED 15u

#define IQP_F_IQ88      0x0001u   /* with IQP_F_OFDM30: IQP_FMT_IQ88_30M */
#define IQP_F_CONTINUE  0x0002u   /* the ring of the previous packed stream is still armed: carry on
                                     from where that stream stopped reading (gapless chunks) */
#define IQP_F_KEEP      0x0004u   /* leave the ring armed when this stream ends */
#define IQP_F_CACHED    0x0008u   /* D-cache on for the ring and the frame buffer (stock runs with it off) */
#define IQP_F_HOLD      0x0020u   /* hold the stock O4 search while the ring is armed: no receiver pauses.
                                     Any tune or restore command releases it. */
#define IQP_F_FOUR      0x0080u   /* with the antenna mask 0x0f: all four, combined (ap_mrc4.h) */
#define IQP_F_BW(code)  (((uint32_t)(code) & 15u) << 8)    /* the bandwidth code: 5, 20 MHz */
#define IQP_F_OFDM30    0x00200000u   /* the ring's 30.72 MS/s as they are */
#define IQP_F_WIDE_RF   0x10000000u   /* RX-only wide filters (RFIC low-pass 33 MHz, channel FIR bypassed) */
#define IQP_F_NCO_500K  0x20000000u   /* the receiver's own oscillator turns by +500 kHz: the radio tunes to X.5 MHz only,
                                         and a channel on a whole MHz comes out at 0 Hz */

#define IQP_STATUS(n, fmt, resumed) ((uint32_t)(n) | ((uint32_t)(fmt) << 16) | ((uint32_t)(resumed) << 24))

#define IQP_STATS_MAGIC 0x53505149u   /* "IQPS" */
struct iqp_stats {
    uint32_t magic;
    uint32_t frames;
    uint32_t samples;
    uint32_t lost;              /* samples skipped because the ring overran the reader */
    uint32_t ticks;             /* RTOS ticks from start to end */
    uint32_t pack_cycles_lo;    /* core cycles spent in the packer (0 if the cycle counter is stuck) */
    uint32_t pack_cycles_hi;
    uint32_t cycles_per_tick;   /* core cycles in one RTOS tick */
    uint32_t ccr;               /* SCB CCR: bit 16 = D-cache enabled */
    uint32_t max_backlog;       /* most unread ring bytes seen */
    uint32_t usb_cycles_lo;     /* core cycles spent inside the USB writes of the frames */
    uint32_t usb_cycles_hi;
    uint32_t paused;            /* samples not received because the receiver paused */
    uint32_t pauses;            /* how many pauses */
    uint32_t ant_pwr[4];        /* last read RXDFE_POWER(0..3) & 0xffffff */
    uint32_t cp_cycles_lo;      /* cycles of the second core (four antennas only) */
    uint32_t cp_cycles_hi;
    uint32_t unused[4];         /* 0: of streams this hook does not send. Here to keep the trailer's size */
};

/* The packer reads one 32-bit word per sample (I in the low half, Q in the high half)
 * a record of the capture ring, and tells the level by max(|I|, |Q|) of every 16th. */
#define IQP_PEAK_UPDATE(pk, w)                                          \
    do {                                                                \
        int32_t i_ = (int16_t)((w) & 0xffffu), q_ = (int16_t)((w) >> 16); \
        if (i_ < 0) i_ = -i_;                                           \
        if (q_ < 0) q_ = -q_;                                           \
        if ((uint32_t)i_ > (pk)) (pk) = (uint32_t)i_;                   \
        if ((uint32_t)q_ > (pk)) (pk) = (uint32_t)q_;                   \
    } while (0)

static inline __attribute__((always_inline)) uint32_t iqp_sat8(int32_t v)
{
#if defined(__ARM_FEATURE_DSP) && __ARM_FEATURE_DSP
    int32_t r;
    __asm__("ssat %0, #8, %1" : "=r"(r) : "r"(v));
    return (uint32_t)r & 0xffu;
#else
    if (v < -128) v = -128; else if (v > 127) v = 127;
    return (uint32_t)v & 0xffu;
#endif
}

/* A ring word as [int8 I, int8 Q]. 12 bits fit as they are; should the ring ever hold more, a peak stays one instead of
 * wrapping around */
static inline __attribute__((always_inline)) uint32_t iqp_b88_sat(uint32_t w)
{
    const int32_t iv = (int32_t)(int16_t)(w & 0xffffu) >> OIPC_HOOK_SHIFT;
    const int32_t qv = (int32_t)w >> (16u + OIPC_HOOK_SHIFT);
    return iqp_sat8(iv) | (iqp_sat8(qv) << 8);
}

/* n samples of IQP_FMT_IQ88_30M from ring records of two words (the antenna's word first) into dst
 * (2-byte aligned). Returns the level: max(|I|, |Q|) of every 16th sample, on the 16-bit scale.
 * Four samples (one 32-byte cache line of the ring) a step, the line eight steps ahead fetched first and two samples
 * a word stored (pk_pack empties the cache before each span, so a line fetched past the writer is never read stale).
 * Without the fetch the radio core spent 29.6 cycles a sample here, more than the 20 it has at 30.72 MS/s, and 37 % of
 * the samples were lost to the ring (2026-12-23).
 * The inner loop starts on a multiple of 8 (IQP_LOOP_HERE), as the original's does: the core fetches 8 bytes at a time, and
 * another loop of the original took 0.7 cycles a sample more when it was 4 bytes off. */
#ifdef __thumb__
#define IQP_LOOP_HERE() __asm__ volatile(".p2align 3\niqp_pack_loop:")
#else
#define IQP_LOOP_HERE() ((void)0)
#endif
__attribute__((noinline, aligned(8))) static uint32_t iqp_pack_iq88(const uint32_t *src, uint32_t n, uint8_t *dst)
{
    uint32_t pk = 0u, k = 0u;
    if (n && ((uintptr_t)dst & 2u)) {           /* a span after the ring's end may start between two words */
        IQP_PEAK_UPDATE(pk, src[0]);
        *(uint16_t *)(void *)dst = (uint16_t)iqp_b88_sat(src[0]);
        src += 2; dst += 2; n--;
    }
    uint32_t *d = (uint32_t *)(void *)dst;
    for (const uint32_t *const end = src + 2u * (n & ~15u); src != end;) {
        IQP_PEAK_UPDATE(pk, src[0]);
        IQP_LOOP_HERE();
        for (const uint32_t *const e4 = src + 32u; src != e4;) {
            __builtin_prefetch((const uint8_t *)src + 256, 0, 0);
            d[0] = iqp_b88_sat(src[0]) | (iqp_b88_sat(src[2]) << 16);
            d[1] = iqp_b88_sat(src[4]) | (iqp_b88_sat(src[6]) << 16);
            src += 8;
            d += 2;
        }
    }
    k = n & ~15u;
    src -= 2u * k;
    uint16_t *const h = (uint16_t *)(void *)dst;
    for (; k < n; k++) {
        const uint32_t w = src[2u * k];
        if ((k & 15u) == 0u) IQP_PEAK_UPDATE(pk, w);
        h[k] = (uint16_t)iqp_b88_sat(w);
    }
    return pk;
}

#endif /* ODJI_IQ_PACK_H */
