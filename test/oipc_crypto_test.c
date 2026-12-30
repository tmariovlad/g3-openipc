/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "oipc_crypto.h"

#include <sodium.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void expect(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static void test_box_roundtrip_sizes(void)
{
    unsigned char pk_tx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_tx[crypto_box_SECRETKEYBYTES];
    unsigned char pk_rx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_rx[crypto_box_SECRETKEYBYTES];
    unsigned char nonce[crypto_box_NONCEBYTES];
    static const size_t sizes[] = {0, 1, 15, 16, 17, 43, 255};

    crypto_box_keypair(pk_tx, sk_tx);
    crypto_box_keypair(pk_rx, sk_rx);
    randombytes_buf(nonce, sizeof nonce);

    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        size_t mlen = sizes[i];
        unsigned char *msg = calloc(1, mlen + 1);
        unsigned char *c = calloc(1, mlen + crypto_box_MACBYTES);
        unsigned char *opened = calloc(1, mlen + 1);
        unsigned long long clen;
        unsigned long long outlen;

        randombytes_buf(msg, mlen);
        expect(crypto_box_easy(c, msg, mlen, nonce, pk_rx, sk_tx) == 0,
               "sodium box encrypt");
        clen = mlen + crypto_box_MACBYTES;
        expect(oipc_crypto_box_open_easy(opened, &outlen, c, clen, nonce, pk_tx,
                                         sk_rx) == 0,
               "oipc box open");
        expect(outlen == mlen, "box mlen");
        expect(memcmp(msg, opened, mlen) == 0, "box plaintext");
        unsigned char k[OIPC_CRYPTO_BOX_BEFORENMBYTES], k_sodium[crypto_box_BEFORENMBYTES];
        expect(oipc_crypto_box_beforenm(k, pk_tx, sk_rx) == 0 && crypto_box_beforenm(k_sodium, pk_tx, sk_rx) == 0 &&
                   memcmp(k, k_sodium, sizeof k) == 0,
               "box key as libsodium's");
        memset(opened, 0, mlen + 1);
        expect(oipc_crypto_box_open_easy_afternm(opened, &outlen, c, clen, nonce, k) == 0 && outlen == mlen &&
                   memcmp(msg, opened, mlen) == 0,
               "box open with a key made before");
        c[0] ^= 1;
        expect(oipc_crypto_box_open_easy_afternm(opened, &outlen, c, clen, nonce, k) != 0,
               "a flipped bit is refused with a key made before");
        free(msg);
        free(c);
        free(opened);
    }
}

static void test_box_corrupt(void)
{
    unsigned char pk_tx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_tx[crypto_box_SECRETKEYBYTES];
    unsigned char pk_rx[crypto_box_PUBLICKEYBYTES];
    unsigned char sk_rx[crypto_box_SECRETKEYBYTES];
    unsigned char nonce[crypto_box_NONCEBYTES];
    unsigned char msg[32];
    unsigned char c[32 + crypto_box_MACBYTES];
    unsigned char opened[32];
    unsigned long long outlen;

    crypto_box_keypair(pk_tx, sk_tx);
    crypto_box_keypair(pk_rx, sk_rx);
    randombytes_buf(nonce, sizeof nonce);
    randombytes_buf(msg, sizeof msg);
    expect(crypto_box_easy(c, msg, sizeof msg, nonce, pk_rx, sk_tx) == 0,
           "box encrypt for corrupt test");

    c[0] ^= 1;
    expect(oipc_crypto_box_open_easy(opened, &outlen, c, sizeof c, nonce, pk_tx,
                                     sk_rx) != 0,
           "box rejects flipped ciphertext");

    expect(crypto_box_easy(c, msg, sizeof msg, nonce, pk_rx, sk_tx) == 0,
           "box re-encrypt for nonce test");
    nonce[0] ^= 1;
    expect(oipc_crypto_box_open_easy(opened, &outlen, c, sizeof c, nonce, pk_tx,
                                     sk_rx) != 0,
           "box rejects wrong nonce");
}

static void test_aead_roundtrip_sizes(void)
{
    unsigned char key[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES];
    unsigned char npub[OIPC_CRYPTO_AEAD_CHACHA20POLY1305_NPUBBYTES];
    unsigned char ad[9];
    static const size_t sizes[] = {0, 1, 15, 16, 17, 3994};

    randombytes_buf(key, sizeof key);
    randombytes_buf(ad, sizeof ad);

    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        size_t mlen = sizes[i];
        unsigned char *msg = calloc(1, mlen + 1);
        unsigned char *c = calloc(1, mlen + crypto_aead_chacha20poly1305_ABYTES);
        unsigned char *opened = calloc(1, mlen + 1);
        unsigned long long clen;
        unsigned long long outlen;

        memset(npub, 0, sizeof npub);
        npub[7] = (unsigned char)(i & 0xff);
        randombytes_buf(msg, mlen);
        expect(crypto_aead_chacha20poly1305_encrypt(
                   c, &clen, msg, mlen, ad, sizeof ad, NULL, npub, key) == 0,
               "sodium aead encrypt");
        expect(oipc_crypto_aead_chacha20poly1305_decrypt(
                   opened, &outlen, c, clen, ad, sizeof ad, npub, key) == 0,
               "oipc aead decrypt");
        expect(outlen == mlen, "aead mlen");
        expect(memcmp(msg, opened, mlen) == 0, "aead plaintext");
        free(msg);
        free(c);
        free(opened);
    }
}

static void test_aead_wblock_ad(void)
{
    unsigned char key[32];
    unsigned char pkt[4096];
    unsigned char plain[4096];
    unsigned char opened[4096];
    unsigned long long ct_len, outlen;
    size_t payload = 120;
    struct __attribute__((packed)) {
        uint8_t packet_type;
        uint64_t data_nonce;
    } hdr;

    randombytes_buf(key, sizeof key);
    hdr.packet_type = 1;
    hdr.data_nonce = 0x0102030405060708ULL;
    memcpy(pkt, &hdr, sizeof hdr);
    randombytes_buf(plain, payload);
    memcpy(pkt + sizeof hdr, plain, payload);

    expect(crypto_aead_chacha20poly1305_encrypt(
               pkt + sizeof hdr, &ct_len, plain, payload, pkt, sizeof hdr, NULL,
               (unsigned char *)&hdr.data_nonce, key) == 0,
           "wblock-style encrypt");
    expect(oipc_crypto_aead_chacha20poly1305_decrypt(
               opened, &outlen, pkt + sizeof hdr, ct_len, pkt, sizeof hdr,
               (unsigned char *)&hdr.data_nonce, key) == 0,
           "wblock-style decrypt");
    expect(outlen == payload, "wblock payload len");
    expect(memcmp(opened, plain, payload) == 0, "wblock payload");
}

static void test_aead_corrupt(void)
{
    unsigned char key[32];
    unsigned char npub[8];
    unsigned char ad[3];
    unsigned char msg[8];
    unsigned char c[8 + 16];
    unsigned char opened[8];
    unsigned long long clen, outlen;

    randombytes_buf(key, sizeof key);
    randombytes_buf(npub, sizeof npub);
    randombytes_buf(ad, sizeof ad);
    randombytes_buf(msg, sizeof msg);
    expect(crypto_aead_chacha20poly1305_encrypt(
               c, &clen, msg, sizeof msg, ad, sizeof ad, NULL, npub, key) == 0,
           "aead encrypt for corrupt test");
    c[2] ^= 4;
    expect(oipc_crypto_aead_chacha20poly1305_decrypt(
               opened, &outlen, c, clen, ad, sizeof ad, npub, key) != 0,
           "aead rejects ciphertext bitflip");

    expect(crypto_aead_chacha20poly1305_encrypt(
               c, &clen, msg, sizeof msg, ad, sizeof ad, NULL, npub, key) == 0,
           "aead re-encrypt for tag test");
    c[clen - 1] ^= 2;
    expect(oipc_crypto_aead_chacha20poly1305_decrypt(
               opened, &outlen, c, clen, ad, sizeof ad, npub, key) != 0,
           "aead rejects tag bitflip");
}

static int read_u32(FILE *f, uint32_t *v)
{
    unsigned char b[4];
    if (fread(b, 1, 4, f) != 4) {
        return -1;
    }
    *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
    return 0;
}

static int run_vector_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char magic[8];
    uint32_t count;
    uint32_t i;

    if (!f) {
        return -1;
    }
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "OIPCCRV1", 8) != 0) {
        fclose(f);
        return -1;
    }
    if (read_u32(f, &count) != 0) {
        fclose(f);
        return -1;
    }

    for (i = 0; i < count; i++) {
        unsigned char kind;
        uint32_t mlen, adlen, corrupt_at;
        unsigned char pk_tx[32], sk_tx[32], pk_rx[32], sk_rx[32];
        unsigned char nonce[24];
        unsigned char key[32], npub[8];
        unsigned char *msg = NULL;
        unsigned char *ad = NULL;
        unsigned char *c = NULL;
        unsigned char *opened = NULL;
        unsigned long long clen, outlen;

        if (fread(&kind, 1, 1, f) != 1 || read_u32(f, &mlen) != 0 ||
            read_u32(f, &adlen) != 0 || read_u32(f, &corrupt_at) != 0) {
            break;
        }
        msg = malloc(mlen);
        ad = malloc(adlen);
        if (!msg || (!ad && adlen)) {
            free(msg);
            free(ad);
            break;
        }
        if (mlen && fread(msg, 1, mlen, f) != mlen) {
            break;
        }
        if (adlen && fread(ad, 1, adlen, f) != adlen) {
            break;
        }

        if (kind == 0) {
            if (fread(pk_tx, 1, 32, f) != 32 || fread(sk_tx, 1, 32, f) != 32 ||
                fread(pk_rx, 1, 32, f) != 32 || fread(sk_rx, 1, 32, f) != 32 ||
                fread(nonce, 1, 24, f) != 24) {
                break;
            }
            c = malloc(mlen + crypto_box_MACBYTES);
            opened = malloc(mlen);
            expect(crypto_box_easy(c, msg, mlen, nonce, pk_rx, sk_tx) == 0,
                   "vector box encrypt");
            clen = mlen + crypto_box_MACBYTES;
            if (corrupt_at < clen) {
                c[corrupt_at] ^= 1;
            }
            if (corrupt_at == 0xffffffffu) {
                expect(oipc_crypto_box_open_easy(opened, &outlen, c, clen,
                                                 nonce, pk_tx, sk_rx) == 0,
                       "vector box ok");
                expect(outlen == mlen && memcmp(opened, msg, mlen) == 0,
                       "vector box data");
            } else {
                expect(oipc_crypto_box_open_easy(opened, &outlen, c, clen,
                                                 nonce, pk_tx, sk_rx) != 0,
                       "vector box corrupt");
            }
        } else if (kind == 1) {
            if (fread(key, 1, 32, f) != 32 || fread(npub, 1, 8, f) != 8) {
                break;
            }
            c = malloc(mlen + crypto_aead_chacha20poly1305_ABYTES);
            opened = malloc(mlen);
            expect(crypto_aead_chacha20poly1305_encrypt(
                       c, &clen, msg, mlen, ad, adlen, NULL, npub, key) == 0,
                   "vector aead encrypt");
            if (corrupt_at < clen) {
                c[corrupt_at] ^= 1;
            }
            if (corrupt_at == 0xffffffffu) {
                expect(oipc_crypto_aead_chacha20poly1305_decrypt(
                           opened, &outlen, c, clen, ad, adlen, npub, key) == 0,
                       "vector aead ok");
                expect(outlen == mlen && memcmp(opened, msg, mlen) == 0,
                       "vector aead data");
            } else {
                expect(oipc_crypto_aead_chacha20poly1305_decrypt(
                           opened, &outlen, c, clen, ad, adlen, npub, key) != 0,
                       "vector aead corrupt");
            }
        }

        free(msg);
        free(ad);
        free(c);
        free(opened);
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (sodium_init() < 0) {
        fprintf(stderr, "sodium_init failed\n");
        return 1;
    }

    test_box_roundtrip_sizes();
    test_box_corrupt();
    test_aead_roundtrip_sizes();
    test_aead_wblock_ad();
    test_aead_corrupt();

    if (argc == 3 && strcmp(argv[1], "--vectors") == 0) {
        if (run_vector_file(argv[2]) != 0) {
            fprintf(stderr, "vector file error\n");
            failures++;
        }
    }

    if (failures) {
        fprintf(stderr, "%d test failures\n", failures);
        return 1;
    }
    puts("oipc_crypto_test ok");
    return 0;
}