/*
 * ofdm_ldpc.c — IEEE 802.11n (HT) LDPC: data field layout and layered min-sum decoder.
 *
 * One iteration goes through the block rows of the parity check matrix. For every edge of a row it takes back what
 * the row said last time, finds the smallest two magnitudes and the product of the signs over the row, and adds the
 * new message, the smallest magnitude among the other edges less a small offset. All in int8 with saturation. The
 * NEON code and the portable code give the same bits and the same iteration counts.
 *
 * The parity check matrices are transcribed from LdpcC/WiFiLDPC.h of https://github.com/tavildar/LDPC at commit
 * 05ee7f4a, MIT License, Copyright (c) 2026 Saurabh Tavildar; the text is in THIRD-PARTY-NOTICES.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "ofdm_ldpc.h"

#include <pthread.h>
#include <string.h>

#if defined(__aarch64__) && !defined(OFDM_LDPC_PORTABLE)
#include <arm_neon.h>
#define LDPC_NEON 1
#else
#define LDPC_NEON 0
#endif

#define LDPC_COLS     24u
#define LDPC_MAX_ROWS 12u
#define LDPC_MAX_DEG  22u
#define LDPC_MAX_Z    81u
#define LDPC_MAX_LEN  1944u
#define LDPC_MAX_EDGE 88u
#define LDPC_PAD      16u /* bytes the vector code may read and write behind a word */

/* A soft value counts LLR_SCALE, and a message is the smallest magnitude less LDPC_OFFSET: a third of a soft value.
 * Among scales 2 to 4, for bits received with a mean magnitude of 3 to 6, this did well at all four rates; a factor
 * of 3/4 or 7/8 instead of the offset did worse at rate 1/2. */
#define LLR_SCALE     3
#define LDPC_OFFSET   1

/* Block rows of the twelve matrices, [length * 4 + rate]. A value is how far the z by z identity is turned to the
 * right, -1 a block of zeros. Rates above 1/2 use the first 8, 6 or 4 rows. */
static const int8_t k_shift[12][LDPC_MAX_ROWS][LDPC_COLS] = {
    { /* 648, rate 1/2 */
        { 0, -1, -1, -1,  0,  0, -1, -1,  0, -1, -1,  0,  1,  0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
        {22,  0, -1, -1, 17, -1,  0,  0, 12, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1, -1, -1},
        { 6, -1,  0, -1, 10, -1, -1, -1, 24, -1,  0, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1, -1},
        { 2, -1, -1,  0, 20, -1, -1, -1, 25,  0, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1},
        {23, -1, -1, -1,  3, -1, -1, -1,  0, -1,  9, 11, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1},
        {24, -1, 23,  1, 17, -1,  3, -1, 10, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1},
        {25, -1, -1, -1,  8, -1, -1, -1,  7, 18, -1, -1,  0, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1},
        {13, 24, -1, -1,  0, -1,  8, -1,  6, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1},
        { 7, 20, -1, 16, 22, 10, -1, -1, 23, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1},
        {11, -1, -1, -1, 19, -1, -1, -1, 13, -1,  3, 17, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1},
        {25, -1,  8, -1, 23, 18, -1, 14,  9, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0},
        { 3, -1, -1, -1, 16, -1, -1,  2, 25,  5, -1, -1,  1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0},
    },
    { /* 648, rate 2/3 */
        {25, 26, 14, -1, 20, -1,  2, -1,  4, -1, -1,  8, -1, 16, -1, 18,  1,  0, -1, -1, -1, -1, -1, -1},
        {10,  9, 15, 11, -1,  0, -1,  1, -1, -1, 18, -1,  8, -1, 10, -1, -1,  0,  0, -1, -1, -1, -1, -1},
        {16,  2, 20, 26, 21, -1,  6, -1,  1, 26, -1,  7, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1},
        {10, 13,  5,  0, -1,  3, -1,  7, -1, -1, 26, -1, -1, 13, -1, 16, -1, -1, -1,  0,  0, -1, -1, -1},
        {23, 14, 24, -1, 12, -1, 19, -1, 17, -1, -1, -1, 20, -1, 21, -1,  0, -1, -1, -1,  0,  0, -1, -1},
        { 6, 22,  9, 20, -1, 25, -1, 17, -1,  8, -1, 14, -1, 18, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1},
        {14, 23, 21, 11, 20, -1, 24, -1, 18, -1, 19, -1, -1, -1, -1, 22, -1, -1, -1, -1, -1, -1,  0,  0},
        {17, 11, 11, 20, -1, 21, -1, 26, -1,  3, -1, -1, 18, -1, 26, -1,  1, -1, -1, -1, -1, -1, -1,  0},
    },
    { /* 648, rate 3/4 */
        {16, 17, 22, 24,  9,  3, 14, -1,  4,  2,  7, -1, 26, -1,  2, -1, 21, -1,  1,  0, -1, -1, -1, -1},
        {25, 12, 12,  3,  3, 26,  6, 21, -1, 15, 22, -1, 15, -1,  4, -1, -1, 16, -1,  0,  0, -1, -1, -1},
        {25, 18, 26, 16, 22, 23,  9, -1,  0, -1,  4, -1,  4, -1,  8, 23, 11, -1, -1, -1,  0,  0, -1, -1},
        { 9,  7,  0,  1, 17, -1, -1,  7,  3, -1,  3, 23, -1, 16, -1, -1, 21, -1,  0, -1, -1,  0,  0, -1},
        {24,  5, 26,  7,  1, -1, -1, 15, 24, 15, -1,  8, -1, 13, -1, 13, -1, 11, -1, -1, -1, -1,  0,  0},
        { 2,  2, 19, 14, 24,  1, 15, 19, -1, 21, -1,  2, -1, 24, -1,  3, -1,  2,  1, -1, -1, -1, -1,  0},
    },
    { /* 648, rate 5/6 */
        {17, 13,  8, 21,  9,  3, 18, 12, 10,  0,  4, 15, 19,  2,  5, 10, 26, 19, 13, 13,  1,  0, -1, -1},
        { 3, 12, 11, 14, 11, 25,  5, 18,  0,  9,  2, 26, 26, 10, 24,  7, 14, 20,  4,  2, -1,  0,  0, -1},
        {22, 16,  4,  3, 10, 21, 12,  5, 21, 14, 19,  5, -1,  8,  5, 18, 11,  5,  5, 15,  0, -1,  0,  0},
        { 7,  7, 14, 14,  4, 16, 16, 24, 24, 10,  1,  7, 15,  6, 10, 26,  8, 18, 21, 14,  1, -1, -1,  0},
    },
    { /* 1296, rate 1/2 */
        {40, -1, -1, -1, 22, -1, 49, 23, 43, -1, -1, -1,  1,  0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
        {50,  1, -1, -1, 48, 35, -1, -1, 13, -1, 30, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1, -1, -1},
        {39, 50, -1, -1,  4, -1,  2, -1, -1, -1, -1, 49, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1, -1},
        {33, -1, -1, 38, 37, -1, -1,  4,  1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1},
        {45, -1, -1, -1,  0, 22, -1, -1, 20, 42, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1},
        {51, -1, -1, 48, 35, -1, -1, -1, 44, -1, 18, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1},
        {47, 11, -1, -1, -1, 17, -1, -1, 51, -1, -1, -1,  0, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1},
        { 5, -1, 25, -1,  6, -1, 45, -1, 13, 40, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1},
        {33, -1, -1, 34, 24, -1, -1, -1, 23, -1, -1, 46, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1},
        { 1, -1, 27, -1,  1, -1, -1, -1, 38, -1, 44, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1},
        {-1, 18, -1, -1, 23, -1, -1,  8,  0, 35, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0},
        {49, -1, 17, -1, 30, -1, -1, -1, 34, -1, -1, 19,  1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0},
    },
    { /* 1296, rate 2/3 */
        {39, 31, 22, 43, -1, 40,  4, -1, 11, -1, -1, 50, -1, -1, -1,  6,  1,  0, -1, -1, -1, -1, -1, -1},
        {25, 52, 41,  2,  6, -1, 14, -1, 34, -1, -1, -1, 24, -1, 37, -1, -1,  0,  0, -1, -1, -1, -1, -1},
        {43, 31, 29,  0, 21, -1, 28, -1, -1,  2, -1, -1,  7, -1, 17, -1, -1, -1,  0,  0, -1, -1, -1, -1},
        {20, 33, 48, -1,  4, 13, -1, 26, -1, -1, 22, -1, -1, 46, 42, -1, -1, -1, -1,  0,  0, -1, -1, -1},
        {45,  7, 18, 51, 12, 25, -1, -1, -1, 50, -1, -1,  5, -1, -1, -1,  0, -1, -1, -1,  0,  0, -1, -1},
        {35, 40, 32, 16,  5, -1, -1, 18, -1, -1, 43, 51, -1, 32, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1},
        { 9, 24, 13, 22, 28, -1, -1, 37, -1, -1, 25, -1, -1, 52, -1, 13, -1, -1, -1, -1, -1, -1,  0,  0},
        {32, 22,  4, 21, 16, -1, -1, -1, 27, 28, -1, 38, -1, -1, -1,  8,  1, -1, -1, -1, -1, -1, -1,  0},
    },
    { /* 1296, rate 3/4 */
        {39, 40, 51, 41,  3, 29,  8, 36, -1, 14, -1,  6, -1, 33, -1, 11, -1,  4,  1,  0, -1, -1, -1, -1},
        {48, 21, 47,  9, 48, 35, 51, -1, 38, -1, 28, -1, 34, -1, 50, -1, 50, -1, -1,  0,  0, -1, -1, -1},
        {30, 39, 28, 42, 50, 39,  5, 17, -1,  6, -1, 18, -1, 20, -1, 15, -1, 40, -1, -1,  0,  0, -1, -1},
        {29,  0,  1, 43, 36, 30, 47, -1, 49, -1, 47, -1,  3, -1, 35, -1, 34, -1,  0, -1, -1,  0,  0, -1},
        { 1, 32, 11, 23, 10, 44, 12,  7, -1, 48, -1,  4, -1,  9, -1, 17, -1, 16, -1, -1, -1, -1,  0,  0},
        {13,  7, 15, 47, 23, 16, 47, -1, 43, -1, 29, -1, 52, -1,  2, -1, 53, -1,  1, -1, -1, -1, -1,  0},
    },
    { /* 1296, rate 5/6 */
        {48, 29, 37, 52,  2, 16,  6, 14, 53, 31, 34,  5, 18, 42, 53, 31, 45, -1, 46, 52,  1,  0, -1, -1},
        {17,  4, 30,  7, 43, 11, 24,  6, 14, 21,  6, 39, 17, 40, 47,  7, 15, 41, 19, -1, -1,  0,  0, -1},
        { 7,  2, 51, 31, 46, 23, 16, 11, 53, 40, 10,  7, 46, 53, 33, 35, -1, 25, 35, 38,  0, -1,  0,  0},
        {19, 48, 41,  1, 10,  7, 36, 47,  5, 29, 52, 52, 31, 10, 26,  6,  3,  2, -1, 51,  1, -1, -1,  0},
    },
    { /* 1944, rate 1/2 */
        {57, -1, -1, -1, 50, -1, 11, -1, 50, -1, 79, -1,  1,  0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1},
        { 3, -1, 28, -1,  0, -1, -1, -1, 55,  7, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1, -1, -1},
        {30, -1, -1, -1, 24, 37, -1, -1, 56, 14, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1, -1},
        {62, 53, -1, -1, 53, -1, -1,  3, 35, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1, -1},
        {40, -1, -1, 20, 66, -1, -1, 22, 28, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1, -1},
        { 0, -1, -1, -1,  8, -1, 42, -1, 50, -1, -1,  8, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1},
        {69, 79, 79, -1, -1, -1, 56, -1, 52, -1, -1, -1,  0, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1},
        {65, -1, -1, -1, 38, 57, -1, -1, 72, -1, 27, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1},
        {64, -1, -1, -1, 14, 52, -1, -1, 30, -1, -1, 32, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1, -1},
        {-1, 45, -1, 70,  0, -1, -1, -1, 77,  9, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0, -1},
        { 2, 56, -1, 57, 35, -1, -1, -1, -1, -1, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0,  0},
        {24, -1, 61, -1, 60, -1, -1, 27, 51, -1, -1, 16,  1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  0},
    },
    { /* 1944, rate 2/3 */
        {61, 75,  4, 63, 56, -1, -1, -1, -1, -1, -1,  8, -1,  2, 17, 25,  1,  0, -1, -1, -1, -1, -1, -1},
        {56, 74, 77, 20, -1, -1, -1, 64, 24,  4, 67, -1,  7, -1, -1, -1, -1,  0,  0, -1, -1, -1, -1, -1},
        {28, 21, 68, 10,  7, 14, 65, -1, -1, -1, 23, -1, -1, -1, 75, -1, -1, -1,  0,  0, -1, -1, -1, -1},
        {48, 38, 43, 78, 76, -1, -1, -1, -1,  5, 36, -1, 15, 72, -1, -1, -1, -1, -1,  0,  0, -1, -1, -1},
        {40,  2, 53, 25, -1, 52, 62, -1, 20, -1, -1, 44, -1, -1, -1, -1,  0, -1, -1, -1,  0,  0, -1, -1},
        {69, 23, 64, 10, 22, -1, 21, -1, -1, -1, -1, -1, 68, 23, 29, -1, -1, -1, -1, -1, -1,  0,  0, -1},
        {12,  0, 68, 20, 55, 61, -1, 40, -1, -1, -1, 52, -1, -1, -1, 44, -1, -1, -1, -1, -1, -1,  0,  0},
        {58,  8, 34, 64, 78, -1, -1, 11, 78, 24, -1, -1, -1, -1, -1, 58,  1, -1, -1, -1, -1, -1, -1,  0},
    },
    { /* 1944, rate 3/4 */
        {48, 29, 28, 39,  9, 61, -1, -1, -1, 63, 45, 80, -1, -1, -1, 37, 32, 22,  1,  0, -1, -1, -1, -1},
        { 4, 49, 42, 48, 11, 30, -1, -1, -1, 49, 17, 41, 37, 15, -1, 54, -1, -1, -1,  0,  0, -1, -1, -1},
        {35, 76, 78, 51, 37, 35, 21, -1, 17, 64, -1, -1, -1, 59,  7, -1, -1, 32, -1, -1,  0,  0, -1, -1},
        { 9, 65, 44,  9, 54, 56, 73, 34, 42, -1, -1, -1, 35, -1, -1, -1, 46, 39,  0, -1, -1,  0,  0, -1},
        { 3, 62,  7, 80, 68, 26, -1, 80, 55, -1, 36, -1, 26, -1,  9, -1, 72, -1, -1, -1, -1, -1,  0,  0},
        {26, 75, 33, 21, 69, 59,  3, 38, -1, -1, -1, 35, -1, 62, 36, 26, -1, -1,  1, -1, -1, -1, -1,  0},
    },
    { /* 1944, rate 5/6 */
        {13, 48, 80, 66,  4, 74,  7, 30, 76, 52, 37, 60, -1, 49, 73, 31, 74, 73, 23, -1,  1,  0, -1, -1},
        {69, 63, 74, 56, 64, 77, 57, 65,  6, 16, 51, -1, 64, -1, 68,  9, 48, 62, 54, 27, -1,  0,  0, -1},
        {51, 15,  0, 80, 24, 25, 42, 54, 44, 71, 71,  9, 67, 35, -1, 58, -1, 29, -1, 53,  0, -1,  0,  0},
        {16, 29, 36, 41, 44, 56, 59, 37, 50, 24, -1, 65,  4, 65, 52, -1,  4, -1, 73, 52,  1, -1, -1,  0},
    },
};

static const uint16_t k_len[3] = {648u, 1296u, 1944u};
static const uint8_t  k_rows[4] = {12u, 8u, 6u, 4u};
/* 1 - R = 1 / k_den, R / (1 - R) = k_den - 1 */
static const uint8_t  k_den[4] = {2u, 3u, 4u, 6u};

/* The NEON code keeps every column twice as long as it is: z values in the turn the last row left them in, and the
 * same values again, so that the next row reads its turn as one run of bytes. There are two such buffers for a column
 * and each row writes the one it does not read. A column of odd weight ends an iteration in the other buffer, so
 * even and odd iterations have offsets of their own. */
#define LDPC_LANES    96u   /* z rounded up to whole vectors, at most */
#define LDPC_STRIDE   192u  /* bytes of one column buffer */
#define LDPC_BUFFERS  (2u * LDPC_COLS * LDPC_STRIDE)
_Static_assert(LDPC_STRIDE >= 2u * LDPC_MAX_Z + 15u, "the last vector of a repetition ends inside the buffer");

typedef struct {
    uint8_t  col, shift;
    uint16_t from[2];   /* where the row reads the column, in even and odd iterations */
    uint16_t to[2];     /* where it writes it */
    uint16_t check[2];  /* where the parity check before that iteration reads it */
} ldpc_edge_t;

typedef struct {
    uint8_t     z, rows;
    uint8_t     deg[LDPC_MAX_ROWS];
    uint8_t     turn[LDPC_COLS];    /* shift of the last row of the column */
    uint16_t    home[2][LDPC_COLS]; /* the column's buffer before an even and an odd iteration */
    ldpc_edge_t edge[LDPC_MAX_EDGE];
} ldpc_code_t;

static ldpc_code_t    s_code[12];
static pthread_once_t s_code_once = PTHREAD_ONCE_INIT;

static void code_init(void)
{
    for (unsigned c = 0; c < 12u; c++) {
        ldpc_code_t *k = &s_code[c];
        const unsigned z = k_len[c / 4u] / LDPC_COLS;
        unsigned n = 0;
        k->z = (uint8_t)z;
        k->rows = k_rows[c % 4u];
        for (unsigned r = 0; r < k->rows; r++) {
            for (unsigned col = 0; col < LDPC_COLS; col++) {
                if (k_shift[c][r][col] < 0) continue;
                k->edge[n].col = (uint8_t)col;
                k->edge[n].shift = k->turn[col] = (uint8_t)k_shift[c][r][col];
                k->deg[r]++;
                n++;
            }
        }
        unsigned at[LDPC_COLS], turn[LDPC_COLS];
        for (unsigned col = 0; col < LDPC_COLS; col++) at[col] = 2u * col * LDPC_STRIDE;
        for (unsigned odd = 0; odd < 2u; odd++) {
            for (unsigned col = 0; col < LDPC_COLS; col++) {
                turn[col] = k->turn[col];
                k->home[odd][col] = (uint16_t)at[col];
            }
            for (unsigned i = 0; i < n; i++) {
                ldpc_edge_t *e = &k->edge[i];
                e->check[odd] = (uint16_t)(k->home[odd][e->col] + (e->shift + z - k->turn[e->col]) % z);
                e->from[odd] = (uint16_t)(at[e->col] + (e->shift + z - turn[e->col]) % z);
                at[e->col] = (4u * e->col + 1u) * LDPC_STRIDE - at[e->col]; /* the other one of 2 col and 2 col + 1 */
                e->to[odd] = (uint16_t)at[e->col];
                turn[e->col] = e->shift;
            }
        }
    }
}

int ofdm_ldpc_plan(uint32_t psdu_bytes, uint32_t n_cbps, unsigned rate, unsigned m_stbc, ofdm_ldpc_plan_t *plan)
{
    /* the longest HT frame, and the most coded bits of a symbol: 108 tones, 64-QAM, four streams */
    if (!plan || psdu_bytes == 0u || psdu_bytes > 65535u || n_cbps == 0u || n_cbps > 2592u || rate > 3u ||
        m_stbc < 1u || m_stbc > 2u) return -1;

    const uint32_t den = k_den[rate], num = den - 1u;
    const uint32_t pld = 16u + 8u * psdu_bytes, step = n_cbps * m_stbc;
    uint32_t av = step * ((pld * den + step * num - 1u) / (step * num));
    uint32_t cw = 1u, len = 1944u;

    if (av <= 648u) len = av >= pld + 912u / den ? 1296u : 648u;
    else if (av <= 1296u) len = av >= pld + 1464u / den ? 1944u : 1296u;
    else if (av <= 1944u) len = 1944u;
    else if (av <= 2592u) { cw = 2u; len = av >= pld + 2916u / den ? 1944u : 1296u; }
    else { const uint32_t k = 1944u / den * num; cw = (pld + k - 1u) / k; }

    const uint32_t all = cw * len, parity = all / den;
    const uint32_t shrt = all - parity - pld; /* never negative: av holds pld at this rate, and all holds av or pld */
    uint32_t punc = all > av + shrt ? all - av - shrt : 0u;
    const int extra = (10u * punc > parity && 10u * shrt < 12u * punc * num) || 10u * punc > 3u * parity;
    if (extra) {
        av += step;
        punc = all > av + shrt ? all - av - shrt : 0u;
    }
    *plan = (ofdm_ldpc_plan_t){
        .n_pld = pld, .n_avbits = av, .n_sym = av / n_cbps, .n_cw = cw, .n_shrt = shrt, .n_punc = punc,
        .n_rep = av > parity + pld ? av - parity - pld : 0u,
        .cw_len = (uint16_t)len, .rate = (uint8_t)rate, .extra = (uint8_t)extra,
    };
    return 0;
}

static int8_t soft_one(int8_t v) { return (int8_t)(-LLR_SCALE * (v > 7 ? 7 : v < -7 ? -7 : v)); }

#if LDPC_NEON

#define LDPC_INLINE static inline __attribute__((always_inline))
/* The loops over the edges of a row have a constant count wherever they are expanded. Laid out in full, the values of
 * a row stay in registers. */
#if defined(__clang__)
#define LDPC_UNROLL _Pragma("clang loop unroll(full)")
#else
#define LDPC_UNROLL _Pragma("GCC unroll 22")
#endif
/* every row weight of the twelve tables */
#define LDPC_FOR_DEG(X) X(7) X(8) X(11) X(14) X(15) X(19) X(20) X(21) X(22)

/* The lanes beyond z in the last vector of a column carry leftovers that nothing may look at. */
LDPC_INLINE int row_holds_n(const ldpc_edge_t *e, const unsigned odd_it, const unsigned z, const int8_t *col, const unsigned deg)
{
    static const uint8_t lane[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const int8_t *from[LDPC_MAX_DEG];
    LDPC_UNROLL for (unsigned j = 0; j < deg; j++) from[j] = col + e[j].check[odd_it];
    for (unsigned i = 0; i < z; i += 16u) {
        int8x16_t odd = vld1q_s8(from[0] + i);
        LDPC_UNROLL for (unsigned j = 1; j < deg; j++) odd = veorq_s8(odd, vld1q_s8(from[j] + i));
        if (z - i < 16u) odd = vandq_s8(odd, vreinterpretq_s8_u8(vcltq_u8(vld1q_u8(lane), vdupq_n_u8((uint8_t)(z - i)))));
        if (vminvq_s8(odd) < 0) return 0;
    }
    return 1;
}

static int checks_hold(const ldpc_code_t *k, unsigned odd_it, const int8_t *col)
{
    const ldpc_edge_t *e = k->edge;
    for (unsigned r = 0; r < k->rows; e += k->deg[r++]) {
        int ok = 0;
        switch (k->deg[r]) {
#define ROW(d) case d: ok = row_holds_n(e, odd_it, k->z, col, d); break;
        LDPC_FOR_DEG(ROW)
#undef ROW
        default: break;
        }
        if (!ok) return 0;
    }
    return 1;
}

/* One block row. The messages of an edge in two vectors of lanes lie side by side, those of neighbouring edges do
 * not: the compiler would load them in pairs, and the Cortex-A55 takes longer over a pair of 128-bit registers than
 * over two single ones (by the scheduling model of LLVM). */
LDPC_INLINE void row_n(const ldpc_edge_t *e, const unsigned odd_it, const unsigned z, int8_t *col, int8_t *msg,
                       const unsigned deg)
{
    const uint8x16_t offset = vdupq_n_u8(LDPC_OFFSET);
    const int8_t *from[LDPC_MAX_DEG];
    int8_t *to[LDPC_MAX_DEG];
    LDPC_UNROLL for (unsigned j = 0; j < deg; j++) {
        from[j] = col + e[j].from[odd_it];
        to[j] = col + e[j].to[odd_it];
    }
    /* From the end, because the lanes beyond z of the last vector fall on the first ones of the repetition. */
    for (size_t i = ((z - 1u) & ~15u) + 16u; i; ) {
        i -= 16u;
        int8_t *const m0 = msg + (i / 32u) * 32u * deg + i % 32u;
        int8x16_t t[LDPC_MAX_DEG];
        t[0] = vqsubq_s8(vld1q_s8(from[0] + i), vld1q_s8(m0));
        int8x16_t sign = t[0];
        uint8x16_t m1 = vreinterpretq_u8_s8(vqabsq_s8(t[0])), m2 = vdupq_n_u8(127);
        LDPC_UNROLL for (unsigned j = 1; j < deg; j++) {
            t[j] = vqsubq_s8(vld1q_s8(from[j] + i), vld1q_s8(m0 + 32u * j));
            const uint8x16_t a = vreinterpretq_u8_s8(vqabsq_s8(t[j]));
            m2 = vminq_u8(m2, vmaxq_u8(m1, a));
            m1 = vminq_u8(m1, a);
            sign = veorq_s8(sign, t[j]);
        }
        const uint8x16_t o1 = vqsubq_u8(m1, offset), o2 = vqsubq_u8(m2, offset);
        LDPC_UNROLL for (unsigned j = 0; j < deg; j++) {
            const uint8x16_t least = vceqq_u8(vreinterpretq_u8_s8(vqabsq_s8(t[j])), m1);
            const int8x16_t m = vreinterpretq_s8_u8(vbslq_u8(least, o2, o1));
            const int8x16_t neg = vshrq_n_s8(veorq_s8(sign, t[j]), 7);
            const int8x16_t out = vsubq_s8(veorq_s8(m, neg), neg);
            const int8x16_t sum = vqaddq_s8(t[j], out);
            vst1q_s8(m0 + 32u * j, out);
            vst1q_s8(to[j] + i, sum);
            vst1q_s8(to[j] + (i + z), sum);
        }
    }
}

static void iterate(const ldpc_code_t *k, unsigned odd_it, int8_t *col, int8_t *msg)
{
    const ldpc_edge_t *e = k->edge;
    for (unsigned r = 0; r < k->rows; r++) {
        switch (k->deg[r]) {
#define ROW(d) case d: row_n(e, odd_it, k->z, col, msg, d); break;
        LDPC_FOR_DEG(ROW)
#undef ROW
        default: break;
        }
        e += k->deg[r];
        msg += LDPC_LANES * k->deg[r];
    }
}

LDPC_INLINE void copy_over(int8_t *to, const int8_t *from, unsigned n)
{
    for (unsigned i = 0; i < n; i += 16u) vst1q_s8(to + i, vld1q_s8(from + i));
}

/* v: the word's soft values, positive for 0, replaced by the decoded ones. Up to 15 bytes behind the word are read
 * and written. Returns 1 when all checks hold. */
static int decode_word(const ldpc_code_t *k, int8_t *v, unsigned max_iter, uint32_t *iters)
{
    int8_t col[LDPC_BUFFERS] __attribute__((aligned(64)));
    int8_t msg[LDPC_MAX_EDGE * LDPC_LANES] __attribute__((aligned(64)));
    const unsigned z = k->z;
    unsigned it = 0;

    memset(msg, 0, sizeof(msg));
    for (unsigned c = 0; c < LDPC_COLS; c++) {
        const unsigned turn = k->turn[c];
        int8_t *to = col + k->home[0][c];
        copy_over(to, v + c * z + turn, z - turn);
        copy_over(to + z - turn, v + c * z, turn);
        copy_over(to + z, to, z);
    }
    for (; !checks_hold(k, it & 1u, col); it++) {
        if (it == max_iter) return 0;
        iterate(k, it & 1u, col, msg);
        ++*iters;
    }
    /* The data columns, in their own order: the end of a turn starts the column. What a copy writes past the column,
     * the next one overwrites. */
    for (unsigned c = 0; c < LDPC_COLS - k->rows; c++) {
        copy_over(v + c * z, col + k->home[it & 1u][c] + z - k->turn[c], z);
    }
    return 1;
}

static void soft_in(int8_t *to, const int8_t *llr, uint32_t n)
{
    uint32_t i = 0;
    for (; i + 16u <= n; i += 16u) {
        const int8x16_t x = vminq_s8(vmaxq_s8(vld1q_s8(llr + i), vdupq_n_s8(-7)), vdupq_n_s8(7));
        vst1q_s8(to + i, vmulq_s8(x, vdupq_n_s8(-LLR_SCALE)));
    }
    for (; i < n; i++) to[i] = soft_one(llr[i]);
}
#else

static int8_t soften(int8_t m) { return (int8_t)(m > LDPC_OFFSET ? m - LDPC_OFFSET : 0); }
static int8_t sat8(int v) { return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }

static int checks_hold(const ldpc_code_t *k, const int8_t *v)
{
    const ldpc_edge_t *e = k->edge;
    const unsigned z = k->z;
    for (unsigned r = 0; r < k->rows; e += k->deg[r++]) {
        int8_t odd[LDPC_MAX_Z] = {0}, bad = 0;
        for (unsigned j = 0; j < k->deg[r]; j++) {
            const int8_t *q = v + e[j].col * z;
            const unsigned s = e[j].shift;
            for (unsigned i = 0; i < z - s; i++) odd[i] ^= q[s + i];
            for (unsigned i = z - s; i < z; i++) odd[i] ^= q[s + i - z];
        }
        for (unsigned i = 0; i < z; i++) bad |= odd[i];
        if (bad < 0) return 0;
    }
    return 1;
}

static void iterate(const ldpc_code_t *k, int8_t *v, int8_t msg[LDPC_MAX_EDGE][LDPC_MAX_Z])
{
    const ldpc_edge_t *e = k->edge;
    const unsigned z = k->z;
    for (unsigned r = 0; r < k->rows; r++) {
        const unsigned deg = k->deg[r];
        int8_t t[LDPC_MAX_DEG][LDPC_MAX_Z], sign[LDPC_MAX_Z] = {0}, m1[LDPC_MAX_Z], m2[LDPC_MAX_Z];
        memset(m1, 127, z);
        memset(m2, 127, z);
        for (unsigned j = 0; j < deg; j++) {
            const unsigned s = e[j].shift;
            memcpy(t[j], v + e[j].col * z + s, z - s);
            memcpy(t[j] + z - s, v + e[j].col * z, s);
            for (unsigned i = 0; i < z; i++) {
                const int8_t x = sat8(t[j][i] - msg[j][i]);
                const int8_t a = sat8(x < 0 ? -x : x);
                const int8_t hi = m1[i] > a ? m1[i] : a;
                t[j][i] = x;
                m2[i] = m2[i] < hi ? m2[i] : hi;
                m1[i] = m1[i] < a ? m1[i] : a;
                sign[i] ^= x;
            }
        }
        for (unsigned j = 0; j < deg; j++) {
            const unsigned s = e[j].shift;
            for (unsigned i = 0; i < z; i++) {
                const int8_t x = t[j][i];
                const int8_t a = sat8(x < 0 ? -x : x);
                const int8_t m = a == m1[i] ? soften(m2[i]) : soften(m1[i]);
                msg[j][i] = (int8_t)((sign[i] ^ x) < 0 ? -m : m);
                t[j][i] = sat8(x + msg[j][i]);
            }
            memcpy(v + e[j].col * z + s, t[j], z - s);
            memcpy(v + e[j].col * z, t[j] + z - s, s);
        }
        e += deg;
        msg += deg;
    }
}

/* v: the word's soft values, positive for 0, replaced by the decoded ones. Returns 1 when all checks hold. */
static int decode_word(const ldpc_code_t *k, int8_t *v, unsigned max_iter, uint32_t *iters)
{
    int8_t msg[LDPC_MAX_EDGE][LDPC_MAX_Z];
    memset(msg, 0, sizeof(msg));
    for (unsigned it = 0;; it++) {
        if (checks_hold(k, v)) return 1;
        if (it == max_iter) return 0;
        iterate(k, v, msg);
        ++*iters;
    }
}

static void soft_in(int8_t *to, const int8_t *llr, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) to[i] = soft_one(llr[i]);
}
#endif

/* Appends the hard decisions of n values to the bits already in out, first one lowest. */
static void put_bits(uint8_t *out, uint32_t at, const int8_t *v, uint32_t n)
{
    const unsigned part = at % 8u;
    uint32_t i = 0;
    out += at / 8u;
    for (; i + 8u <= n; i += 8u, out++) {
        uint64_t x;
        memcpy(&x, v + i, 8u);
        /* the sign of byte k moves to bit k of the top byte (little-endian) */
        x = (((x >> 7) & 0x0101010101010101ull) * 0x0102040810204080ull) >> 56;
        x <<= part;
        out[0] |= (uint8_t)x;
        if (part) out[1] = (uint8_t)(x >> 8);
    }
    for (at = part; i < n; i++, at++) out[at / 8u] |= (uint8_t)((v[i] < 0) << (at % 8u));
}

static uint32_t share(uint32_t total, uint32_t n_cw, uint32_t i) { return total / n_cw + (i < total % n_cw); }

int ofdm_ldpc_decode(const ofdm_ldpc_plan_t *plan, const int8_t *llr, uint32_t n_llr,
                     uint8_t *out, uint32_t out_size, unsigned max_iter, ofdm_ldpc_stats_t *st)
{
    if (!plan || !llr || !out || plan->rate > 3u || plan->n_cw == 0u || plan->n_cw > 1024u) return -1;
    unsigned size = 0;
    while (size < 3u && k_len[size] != plan->cw_len) size++;
    if (size == 3u) return -1;

    const uint32_t len = plan->cw_len, parity = len / k_den[plan->rate], info = len - parity, cw = plan->n_cw;
    /* what keeps every index below inside: each word has a data bit, and the counts add up without wrapping */
    if (plan->n_shrt > cw * (info - 1u) || plan->n_punc > cw * parity || plan->n_rep > plan->n_avbits ||
        plan->n_pld != cw * info - plan->n_shrt || plan->n_pld % 8u != 0u || plan->n_pld / 8u > out_size ||
        plan->n_avbits != plan->n_pld + cw * parity - plan->n_punc + plan->n_rep || plan->n_avbits > n_llr) return -1;

    (void)pthread_once(&s_code_once, code_init);
    const ldpc_code_t *k = &s_code[size * 4u + plan->rate];
    ofdm_ldpc_stats_t sum = {0, 0};
    uint32_t at = 0; /* bits written */
    memset(out, 0, plan->n_pld / 8u);

    for (uint32_t c = 0; c < cw; c++) {
        const uint32_t data = info - share(plan->n_shrt, cw, c);
        const uint32_t sent = parity - share(plan->n_punc, cw, c), rep = share(plan->n_rep, cw, c);
        int8_t v[LDPC_MAX_LEN + LDPC_PAD];
        soft_in(v, llr, data);
        memset(v + data, 127, info - data);
        soft_in(v + info, llr + data, sent);
        memset(v + info + sent, 0, parity - sent);
        llr += data + sent;
        /* repeated bits start over from the first data bit, as often as it takes */
        for (uint32_t i = 0, b = 0; i < rep; i++, b = b + 1u == data + sent ? 0u : b + 1u) {
            int8_t *p = &v[b < data ? b : info + b - data];
            const int s = *p + soft_one(llr[i]);
            *p = (int8_t)(s > 127 ? 127 : s < -127 ? -127 : s);
        }
        llr += rep;

        if (!decode_word(k, v, max_iter, &sum.iters)) break;
        sum.cw_ok++;
        put_bits(out, at, v, data);
        at += data;
    }
    if (st) *st = sum;
    return sum.cw_ok == cw ? 0 : 1;
}
