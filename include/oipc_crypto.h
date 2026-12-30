/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef OIPC_CRYPTO_H
#define OIPC_CRYPTO_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OIPC_CRYPTO_BOX_PUBLICKEYBYTES 32
#define OIPC_CRYPTO_BOX_SECRETKEYBYTES 32
#ifndef OIPC_CRYPTO_BOX_NONCEBYTES
#define OIPC_CRYPTO_BOX_NONCEBYTES 24
#endif
#define OIPC_CRYPTO_BOX_MACBYTES 16
#define OIPC_CRYPTO_BOX_BEFORENMBYTES 32

#ifndef OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES
#define OIPC_CRYPTO_AEAD_CHACHA20POLY1305_KEYBYTES 32
#endif
#define OIPC_CRYPTO_AEAD_CHACHA20POLY1305_NPUBBYTES 8
#ifndef OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES
#define OIPC_CRYPTO_AEAD_CHACHA20POLY1305_ABYTES 16
#endif

/* As crypto_box_beforenm and crypto_box_open_easy_afternm of libsodium: the costly part, the same for every message between
 * the two keys, and the opening of one message with its result k. */
int oipc_crypto_box_beforenm(unsigned char *k, const unsigned char *sender_pk, const unsigned char *recipient_sk);
int oipc_crypto_box_open_easy_afternm(unsigned char *m,
                                      unsigned long long *mlen,
                                      const unsigned char *c,
                                      unsigned long long clen,
                                      const unsigned char *n,
                                      const unsigned char *k);

/* libsodium-compatible crypto_box_open_easy (receiver pk is own secret side). */
int oipc_crypto_box_open_easy(unsigned char *m,
                              unsigned long long *mlen,
                              const unsigned char *c,
                              unsigned long long clen,
                              const unsigned char *n,
                              const unsigned char *sender_pk,
                              const unsigned char *recipient_sk);

/*
 * libsodium crypto_aead_chacha20poly1305_decrypt (original 8-byte npub, not
 * IETF). Ciphertext includes the 16-byte Poly1305 tag. Additional data is
 * authenticated but not encrypted.
 */
int oipc_crypto_aead_chacha20poly1305_decrypt(unsigned char *m,
                                              unsigned long long *mlen,
                                              const unsigned char *c,
                                              unsigned long long clen,
                                              const unsigned char *ad,
                                              unsigned long long adlen,
                                              const unsigned char *npub,
                                              const unsigned char *k);

#ifdef __cplusplus
}
#endif

#endif