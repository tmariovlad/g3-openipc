/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * wfb-ng receive crypto without linking libsodium: NaCl box open (TweetNaCl) and
 * ChaCha20-Poly1305 AEAD compatible with libsodium crypto_aead_chacha20poly1305.
 * ChaCha20 (public domain, D. J. Bernstein) and Poly1305 donna32 (ISC, libsodium)
 * are adapted from libsodium 1.0.20 ref sources.
 */
#include "oipc_crypto.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "tweetnacl.h"

#define OIPC_LOAD32_LE(SRC) load32_le(SRC)
#define OIPC_STORE32_LE(DST, W) store32_le((DST), (W))
#define OIPC_STORE64_LE(DST, W) store64_le((DST), (W))

static uint32_t load32_le(const uint8_t *p)
{
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void store32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void store64_le(uint8_t *p, uint64_t v)
{
    store32_le(p, (uint32_t)v);
    store32_le(p + 4, (uint32_t)(v >> 32));
}

static void secure_zero(void *p, size_t n)
{
    volatile unsigned char *q = (volatile unsigned char *)p;
    while (n--) {
        *q++ = 0;
    }
}

/* --- ChaCha20 (Bernstein ref) --- */

typedef struct {
    uint32_t input[16];
} oipc_chacha_ctx;

#define U32V(v) ((uint32_t)(v)&UINT32_C(0xFFFFFFFF))
#define ROTL32(v, c) (((v) << (c)) | U32V((v) >> (32 - (c))))
#define PLUS(v, w) U32V((v) + (w))
#define PLUSONE(v) PLUS((v), 1)
#define QUARTERROUND(a, b, c, d) \
    a = PLUS(a, b);              \
    d = ROTL32(d ^ a, 16);       \
    c = PLUS(c, d);              \
    b = ROTL32(b ^ c, 12);       \
    a = PLUS(a, b);              \
    d = ROTL32(d ^ a, 8);        \
    c = PLUS(c, d);              \
    b = ROTL32(b ^ c, 7)

static void chacha_keysetup(oipc_chacha_ctx *ctx, const uint8_t *k)
{
    ctx->input[0] = UINT32_C(0x61707865);
    ctx->input[1] = UINT32_C(0x3320646e);
    ctx->input[2] = UINT32_C(0x79622d32);
    ctx->input[3] = UINT32_C(0x6b206574);
    ctx->input[4] = OIPC_LOAD32_LE(k + 0);
    ctx->input[5] = OIPC_LOAD32_LE(k + 4);
    ctx->input[6] = OIPC_LOAD32_LE(k + 8);
    ctx->input[7] = OIPC_LOAD32_LE(k + 12);
    ctx->input[8] = OIPC_LOAD32_LE(k + 16);
    ctx->input[9] = OIPC_LOAD32_LE(k + 20);
    ctx->input[10] = OIPC_LOAD32_LE(k + 24);
    ctx->input[11] = OIPC_LOAD32_LE(k + 28);
}

static void chacha_ivsetup(oipc_chacha_ctx *ctx, const uint8_t *iv,
                           const uint8_t *counter)
{
    ctx->input[12] = counter ? OIPC_LOAD32_LE(counter) : 0;
    ctx->input[13] = counter ? OIPC_LOAD32_LE(counter + 4) : 0;
    ctx->input[14] = OIPC_LOAD32_LE(iv);
    ctx->input[15] = OIPC_LOAD32_LE(iv + 4);
}

static void chacha20_crypt(oipc_chacha_ctx *ctx, const uint8_t *m, uint8_t *c,
                           unsigned long long bytes)
{
    uint8_t tmp[64];
    uint8_t *ctarget = NULL;

    while (bytes > 0) {
        uint32_t x0, x1, x2, x3, x4, x5, x6, x7, x8, x9, x10, x11, x12, x13,
            x14, x15;
        uint32_t j0, j1, j2, j3, j4, j5, j6, j7, j8, j9, j10, j11, j12, j13,
            j14, j15;
        unsigned int i;

        if (bytes < 64) {
            memset(tmp, 0, 64);
            memcpy(tmp, m, (size_t)bytes);
            m = tmp;
            ctarget = c;
            c = tmp;
        }

        j0 = ctx->input[0];
        j1 = ctx->input[1];
        j2 = ctx->input[2];
        j3 = ctx->input[3];
        j4 = ctx->input[4];
        j5 = ctx->input[5];
        j6 = ctx->input[6];
        j7 = ctx->input[7];
        j8 = ctx->input[8];
        j9 = ctx->input[9];
        j10 = ctx->input[10];
        j11 = ctx->input[11];
        j12 = ctx->input[12];
        j13 = ctx->input[13];
        j14 = ctx->input[14];
        j15 = ctx->input[15];

        x0 = j0;
        x1 = j1;
        x2 = j2;
        x3 = j3;
        x4 = j4;
        x5 = j5;
        x6 = j6;
        x7 = j7;
        x8 = j8;
        x9 = j9;
        x10 = j10;
        x11 = j11;
        x12 = j12;
        x13 = j13;
        x14 = j14;
        x15 = j15;
        for (i = 20; i > 0; i -= 2) {
            QUARTERROUND(x0, x4, x8, x12);
            QUARTERROUND(x1, x5, x9, x13);
            QUARTERROUND(x2, x6, x10, x14);
            QUARTERROUND(x3, x7, x11, x15);
            QUARTERROUND(x0, x5, x10, x15);
            QUARTERROUND(x1, x6, x11, x12);
            QUARTERROUND(x2, x7, x8, x13);
            QUARTERROUND(x3, x4, x9, x14);
        }
        x0 = PLUS(x0, j0);
        x1 = PLUS(x1, j1);
        x2 = PLUS(x2, j2);
        x3 = PLUS(x3, j3);
        x4 = PLUS(x4, j4);
        x5 = PLUS(x5, j5);
        x6 = PLUS(x6, j6);
        x7 = PLUS(x7, j7);
        x8 = PLUS(x8, j8);
        x9 = PLUS(x9, j9);
        x10 = PLUS(x10, j10);
        x11 = PLUS(x11, j11);
        x12 = PLUS(x12, j12);
        x13 = PLUS(x13, j13);
        x14 = PLUS(x14, j14);
        x15 = PLUS(x15, j15);

        x0 ^= OIPC_LOAD32_LE(m);
        x1 ^= OIPC_LOAD32_LE(m + 4);
        x2 ^= OIPC_LOAD32_LE(m + 8);
        x3 ^= OIPC_LOAD32_LE(m + 12);
        x4 ^= OIPC_LOAD32_LE(m + 16);
        x5 ^= OIPC_LOAD32_LE(m + 20);
        x6 ^= OIPC_LOAD32_LE(m + 24);
        x7 ^= OIPC_LOAD32_LE(m + 28);
        x8 ^= OIPC_LOAD32_LE(m + 32);
        x9 ^= OIPC_LOAD32_LE(m + 36);
        x10 ^= OIPC_LOAD32_LE(m + 40);
        x11 ^= OIPC_LOAD32_LE(m + 44);
        x12 ^= OIPC_LOAD32_LE(m + 48);
        x13 ^= OIPC_LOAD32_LE(m + 52);
        x14 ^= OIPC_LOAD32_LE(m + 56);
        x15 ^= OIPC_LOAD32_LE(m + 60);

        j12 = PLUSONE(j12);
        if (!j12) {
            j13 = PLUSONE(j13);
        }
        ctx->input[12] = j12;
        ctx->input[13] = j13;

        OIPC_STORE32_LE(c, x0);
        OIPC_STORE32_LE(c + 4, x1);
        OIPC_STORE32_LE(c + 8, x2);
        OIPC_STORE32_LE(c + 12, x3);
        OIPC_STORE32_LE(c + 16, x4);
        OIPC_STORE32_LE(c + 20, x5);
        OIPC_STORE32_LE(c + 24, x6);
        OIPC_STORE32_LE(c + 28, x7);
        OIPC_STORE32_LE(c + 32, x8);
        OIPC_STORE32_LE(c + 36, x9);
        OIPC_STORE32_LE(c + 40, x10);
        OIPC_STORE32_LE(c + 44, x11);
        OIPC_STORE32_LE(c + 48, x12);
        OIPC_STORE32_LE(c + 52, x13);
        OIPC_STORE32_LE(c + 56, x14);
        OIPC_STORE32_LE(c + 60, x15);

        if (bytes <= 64) {
            if (bytes < 64 && ctarget) {
                memcpy(ctarget, c, (size_t)bytes);
            }
            break;
        }
        bytes -= 64;
        c += 64;
        m += 64;
    }
}

static void chacha20_stream(unsigned char *out, unsigned long long outlen,
                            const unsigned char *nonce, const unsigned char *key)
{
    oipc_chacha_ctx ctx;

    memset(out, 0, (size_t)outlen);
    chacha_keysetup(&ctx, key);
    chacha_ivsetup(&ctx, nonce, NULL);
    chacha20_crypt(&ctx, out, out, outlen);
    secure_zero(&ctx, sizeof ctx);
}

static void chacha20_xor_ic(unsigned char *c, const unsigned char *m,
                            unsigned long long mlen, const unsigned char *nonce,
                            uint64_t ic, const unsigned char *key)
{
    oipc_chacha_ctx ctx;
    uint8_t ic_bytes[8];

    OIPC_STORE32_LE(ic_bytes, (uint32_t)ic);
    OIPC_STORE32_LE(ic_bytes + 4, (uint32_t)(ic >> 32));
    chacha_keysetup(&ctx, key);
    chacha_ivsetup(&ctx, nonce, ic_bytes);
    chacha20_crypt(&ctx, m, c, mlen);
    secure_zero(&ctx, sizeof ctx);
}

/* --- Poly1305 donna32 (libsodium) --- */

#define POLY1305_BLOCK_SIZE 16

typedef struct {
    unsigned long r[5];
    unsigned long h[5];
    unsigned long pad[4];
    unsigned long long leftover;
    unsigned char buffer[POLY1305_BLOCK_SIZE];
    unsigned char final;
} oipc_poly1305_state;

static void poly1305_blocks(oipc_poly1305_state *st, const unsigned char *m,
                            unsigned long long bytes);

static void poly1305_init(oipc_poly1305_state *st, const unsigned char key[32])
{
    st->r[0] = (OIPC_LOAD32_LE(&key[0])) & 0x3ffffff;
    st->r[1] = (OIPC_LOAD32_LE(&key[3]) >> 2) & 0x3ffff03;
    st->r[2] = (OIPC_LOAD32_LE(&key[6]) >> 4) & 0x3ffc0ff;
    st->r[3] = (OIPC_LOAD32_LE(&key[9]) >> 6) & 0x3f03fff;
    st->r[4] = (OIPC_LOAD32_LE(&key[12]) >> 8) & 0x00fffff;
    st->h[0] = st->h[1] = st->h[2] = st->h[3] = st->h[4] = 0;
    st->pad[0] = OIPC_LOAD32_LE(&key[16]);
    st->pad[1] = OIPC_LOAD32_LE(&key[20]);
    st->pad[2] = OIPC_LOAD32_LE(&key[24]);
    st->pad[3] = OIPC_LOAD32_LE(&key[28]);
    st->leftover = 0;
    st->final = 0;
}

static void poly1305_update(oipc_poly1305_state *st, const unsigned char *m,
                            unsigned long long bytes)
{
    unsigned long long i;

    if (st->leftover) {
        unsigned long long want = POLY1305_BLOCK_SIZE - st->leftover;
        if (want > bytes) {
            want = bytes;
        }
        for (i = 0; i < want; i++) {
            st->buffer[st->leftover + i] = m[i];
        }
        bytes -= want;
        m += want;
        st->leftover += want;
        if (st->leftover < POLY1305_BLOCK_SIZE) {
            return;
        }
        poly1305_blocks(st, st->buffer, POLY1305_BLOCK_SIZE);
        st->leftover = 0;
    }

    if (bytes >= POLY1305_BLOCK_SIZE) {
        unsigned long long want = bytes & ~(unsigned long long)(POLY1305_BLOCK_SIZE - 1);
        poly1305_blocks(st, m, want);
        m += want;
        bytes -= want;
    }

    if (bytes) {
        for (i = 0; i < bytes; i++) {
            st->buffer[st->leftover + i] = m[i];
        }
        st->leftover += bytes;
    }
}

static void poly1305_blocks(oipc_poly1305_state *st, const unsigned char *m,
                            unsigned long long bytes)
{
    const unsigned long hibit = st->final ? 0UL : (1UL << 24);
    unsigned long r0, r1, r2, r3, r4;
    unsigned long s1, s2, s3, s4;
    unsigned long h0, h1, h2, h3, h4;
    unsigned long long d0, d1, d2, d3, d4;
    unsigned long c;

    r0 = st->r[0];
    r1 = st->r[1];
    r2 = st->r[2];
    r3 = st->r[3];
    r4 = st->r[4];
    s1 = r1 * 5;
    s2 = r2 * 5;
    s3 = r3 * 5;
    s4 = r4 * 5;
    h0 = st->h[0];
    h1 = st->h[1];
    h2 = st->h[2];
    h3 = st->h[3];
    h4 = st->h[4];

    while (bytes >= POLY1305_BLOCK_SIZE) {
        h0 += (OIPC_LOAD32_LE(m)) & 0x3ffffff;
        h1 += (OIPC_LOAD32_LE(m + 3) >> 2) & 0x3ffffff;
        h2 += (OIPC_LOAD32_LE(m + 6) >> 4) & 0x3ffffff;
        h3 += (OIPC_LOAD32_LE(m + 9) >> 6) & 0x3ffffff;
        h4 += (OIPC_LOAD32_LE(m + 12) >> 8) | hibit;

        d0 = ((unsigned long long)h0 * r0) + ((unsigned long long)h1 * s4) +
             ((unsigned long long)h2 * s3) + ((unsigned long long)h3 * s2) +
             ((unsigned long long)h4 * s1);
        d1 = ((unsigned long long)h0 * r1) + ((unsigned long long)h1 * r0) +
             ((unsigned long long)h2 * s4) + ((unsigned long long)h3 * s3) +
             ((unsigned long long)h4 * s2);
        d2 = ((unsigned long long)h0 * r2) + ((unsigned long long)h1 * r1) +
             ((unsigned long long)h2 * r0) + ((unsigned long long)h3 * s4) +
             ((unsigned long long)h4 * s3);
        d3 = ((unsigned long long)h0 * r3) + ((unsigned long long)h1 * r2) +
             ((unsigned long long)h2 * r1) + ((unsigned long long)h3 * r0) +
             ((unsigned long long)h4 * s4);
        d4 = ((unsigned long long)h0 * r4) + ((unsigned long long)h1 * r3) +
             ((unsigned long long)h2 * r2) + ((unsigned long long)h3 * r1) +
             ((unsigned long long)h4 * r0);

        c = (unsigned long)(d0 >> 26);
        h0 = (unsigned long)d0 & 0x3ffffff;
        d1 += c;
        c = (unsigned long)(d1 >> 26);
        h1 = (unsigned long)d1 & 0x3ffffff;
        d2 += c;
        c = (unsigned long)(d2 >> 26);
        h2 = (unsigned long)d2 & 0x3ffffff;
        d3 += c;
        c = (unsigned long)(d3 >> 26);
        h3 = (unsigned long)d3 & 0x3ffffff;
        d4 += c;
        c = (unsigned long)(d4 >> 26);
        h4 = (unsigned long)d4 & 0x3ffffff;
        h0 += c * 5;
        c = h0 >> 26;
        h0 &= 0x3ffffff;
        h1 += c;

        m += POLY1305_BLOCK_SIZE;
        bytes -= POLY1305_BLOCK_SIZE;
    }

    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
    st->h[3] = h3;
    st->h[4] = h4;
}

static void poly1305_finish(oipc_poly1305_state *st, unsigned char mac[16])
{
    unsigned long h0, h1, h2, h3, h4, c;
    unsigned long g0, g1, g2, g3, g4;
    unsigned long long f;
    unsigned long mask;

    if (st->leftover) {
        unsigned long long i = st->leftover;
        st->buffer[i++] = 1;
        for (; i < POLY1305_BLOCK_SIZE; i++) {
            st->buffer[i] = 0;
        }
        st->final = 1;
        poly1305_blocks(st, st->buffer, POLY1305_BLOCK_SIZE);
    }

    h0 = st->h[0];
    h1 = st->h[1];
    h2 = st->h[2];
    h3 = st->h[3];
    h4 = st->h[4];

    c = h1 >> 26;
    h1 &= 0x3ffffff;
    h2 += c;
    c = h2 >> 26;
    h2 &= 0x3ffffff;
    h3 += c;
    c = h3 >> 26;
    h3 &= 0x3ffffff;
    h4 += c;
    c = h4 >> 26;
    h4 &= 0x3ffffff;
    h0 += c * 5;
    c = h0 >> 26;
    h0 &= 0x3ffffff;
    h1 += c;

    g0 = h0 + 5;
    c = g0 >> 26;
    g0 &= 0x3ffffff;
    g1 = h1 + c;
    c = g1 >> 26;
    g1 &= 0x3ffffff;
    g2 = h2 + c;
    c = g2 >> 26;
    g2 &= 0x3ffffff;
    g3 = h3 + c;
    c = g3 >> 26;
    g3 &= 0x3ffffff;
    g4 = h4 + c - (1UL << 26);

    mask = (g4 >> ((sizeof(unsigned long) * 8) - 1)) - 1;
    g0 &= mask;
    g1 &= mask;
    g2 &= mask;
    g3 &= mask;
    g4 &= mask;
    mask = ~mask;

    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    h0 = (h0 | (h1 << 26)) & 0xffffffff;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffff;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffff;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffff;

    f = (unsigned long long)h0 + st->pad[0];
    h0 = (unsigned long)f;
    f = (unsigned long long)h1 + st->pad[1] + (f >> 32);
    h1 = (unsigned long)f;
    f = (unsigned long long)h2 + st->pad[2] + (f >> 32);
    h2 = (unsigned long)f;
    f = (unsigned long long)h3 + st->pad[3] + (f >> 32);
    h3 = (unsigned long)f;

    OIPC_STORE32_LE(mac, (uint32_t)h0);
    OIPC_STORE32_LE(mac + 4, (uint32_t)h1);
    OIPC_STORE32_LE(mac + 8, (uint32_t)h2);
    OIPC_STORE32_LE(mac + 12, (uint32_t)h3);
    secure_zero(st, sizeof *st);
}

/* --- Public API --- */

int oipc_crypto_box_beforenm(unsigned char *k, const unsigned char *sender_pk, const unsigned char *recipient_sk)
{
    return crypto_box_beforenm(k, sender_pk, recipient_sk);
}

int oipc_crypto_box_open_easy(unsigned char *m, unsigned long long *mlen,
                              const unsigned char *c, unsigned long long clen,
                              const unsigned char *n,
                              const unsigned char *sender_pk,
                              const unsigned char *recipient_sk)
{
    unsigned char k[OIPC_CRYPTO_BOX_BEFORENMBYTES];
    int ret;

    if (oipc_crypto_box_beforenm(k, sender_pk, recipient_sk) != 0) {
        return -1;
    }
    ret = oipc_crypto_box_open_easy_afternm(m, mlen, c, clen, n, k);
    secure_zero(k, sizeof k);
    return ret;
}

int oipc_crypto_box_open_easy_afternm(unsigned char *m, unsigned long long *mlen,
                                      const unsigned char *c, unsigned long long clen,
                                      const unsigned char *n,
                                      const unsigned char *k)
{
    unsigned char *mbuf;
    unsigned char *cbuf;
    unsigned long long mlen0;
    int ret;

    if (clen < OIPC_CRYPTO_BOX_MACBYTES) {
        return -1;
    }
    mlen0 = clen - OIPC_CRYPTO_BOX_MACBYTES;

    cbuf = (unsigned char *)malloc((size_t)clen + crypto_box_BOXZEROBYTES);
    mbuf = (unsigned char *)malloc((size_t)mlen0 + crypto_box_ZEROBYTES);
    if (!cbuf || !mbuf) {
        free(cbuf);
        free(mbuf);
        return -1;
    }

    memset(cbuf, 0, crypto_box_BOXZEROBYTES);
    memcpy(cbuf + crypto_box_BOXZEROBYTES, c, (size_t)clen);

    ret = crypto_box_open_afternm(mbuf, cbuf, clen + crypto_box_BOXZEROBYTES, n, k);
    if (ret == 0) {
        memcpy(m, mbuf + crypto_box_ZEROBYTES, (size_t)mlen0);
        if (mlen) {
            *mlen = mlen0;
        }
    }

    free(cbuf);
    free(mbuf);
    return ret;
}

int oipc_crypto_aead_chacha20poly1305_decrypt(unsigned char *m,
                                              unsigned long long *mlen,
                                              const unsigned char *c,
                                              unsigned long long clen,
                                              const unsigned char *ad,
                                              unsigned long long adlen,
                                              const unsigned char *npub,
                                              const unsigned char *k)
{
    oipc_poly1305_state state;
    unsigned char block0[64];
    unsigned char slen[8];
    unsigned char computed_mac[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES];
    unsigned long long mlen0;
    int ret;

    if (clen < OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES) {
        return -1;
    }
    mlen0 = clen - OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES;

    chacha20_stream(block0, sizeof block0, npub, k);
    poly1305_init(&state, block0);
    secure_zero(block0, sizeof block0);

    poly1305_update(&state, ad, adlen);
    OIPC_STORE64_LE(slen, adlen);
    poly1305_update(&state, slen, sizeof slen);

    poly1305_update(&state, c, mlen0);
    OIPC_STORE64_LE(slen, mlen0);
    poly1305_update(&state, slen, sizeof slen);

    poly1305_finish(&state, computed_mac);

    ret = crypto_verify_16(computed_mac, c + mlen0);
    secure_zero(computed_mac, sizeof computed_mac);
    if (ret != 0) {
        if (m) {
            memset(m, 0, (size_t)mlen0);
        }
        return -1;
    }

    if (m == NULL) {
        if (mlen) {
            *mlen = mlen0;
        }
        return 0;
    }

    chacha20_xor_ic(m, c, mlen0, npub, 1U, k);
    if (mlen) {
        *mlen = mlen0;
    }
    return 0;
}