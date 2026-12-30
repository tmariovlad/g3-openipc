/* SPDX-License-Identifier: MIT */
/*
 * What our radio hook (fw/hook/) and the program that talks to it (service/onboard/) agree on. The requests, the frame
 * header and the flags are those of OpenOFDM's iq_pack.h, with the same numbers; only the answer to a ping is our own, so
 * that no other hook is taken for this one.
 */
#ifndef OIPC_RADIO_HOOK_H
#define OIPC_RADIO_HOOK_H

/* The status of the answer to a ping. A program asks for a 20 MHz stream only after it has seen this. The words after it are
 * for people to read: */
#define OIPC_HOOK_PROTO          0x4f490001u
#define OIPC_HOOK_PING_ENGINE    6u          /* the capture engine's address as DJI's firmware has it. The hook uses 0x50020000 */
#define OIPC_HOOK_PING_USB_WIDE  7u          /* 1: USB sends in large blocks */
#define OIPC_HOOK_PING_FAST      8u          /* where frames are made: an address 0x200xxxxx is the core's fast RAM. 0: the firmware
                                              * had no room there, they are made in shared RAM, which costs time */

/* The stream it sends: [int8 I, int8 Q] a sample, a 16-byte header before each frame's samples */
#define OIPC_HOOK_FMT            12u
#define OIPC_HOOK_RATE           30720000u
/* A frame header's `shift`, the same in every frame: a value is the ring's sample without its low 4 bits. The ring holds the
 * converter's 12 bits (full scale 2047), so full scale is 127 and one step is 16 */
#define OIPC_HOOK_SHIFT          4u
#define OIPC_HOOK_FRAME_BYTES    31744u      /* the largest frame, and the one a request for 0 samples gets */
#define OIPC_HOOK_FRAME_SAMPLES  15864u
#define OIPC_HOOK_STATS_BYTES    96u         /* the trailer after the last frame */

/* The flags of its request. These have to be there as they are: 20 MHz, 30.72 MS/s as they are, 8 + 8 bits */
#define OIPC_HOOK_F_STREAM       0x00200501u
/* ... and these may: cache on (without it the hook is too slow), the search held, the local oscillator's half megahertz
 * taken away, the wide filters, the ring left armed at the end, the last one carried on. Any other bit is refused. */
#define OIPC_HOOK_F_CACHED       0x00000008u
#define OIPC_HOOK_F_HOLD         0x00000020u
#define OIPC_HOOK_F_NCO_500K     0x20000000u
#define OIPC_HOOK_F_WIDE_RF      0x10000000u
#define OIPC_HOOK_F_KEEP         0x00000004u
#define OIPC_HOOK_F_CONTINUE     0x00000002u

/* All four antennas combined into one, in the same frames: this antenna mask, this flag and OIPC_HOOK_F_CACHED together,
 * else refused. Also refused, before anything on the radio is changed, if the program for its second core does not answer.
 * The status then has OIPC_HOOK_STATUS_FOUR. A sample is weighted and scaled by the hook, burst by burst: its size says nothing
 * of the receiver's level. Take that from `peak`, the highest of the four antennas on the one-antenna scale. */
#define OIPC_HOOK_F_FOUR         0x00000080u
#define OIPC_HOOK_ANT_ALL        0x0fu
#define OIPC_HOOK_STATUS_FOUR    0x04000000u

#endif /* OIPC_RADIO_HOOK_H */
