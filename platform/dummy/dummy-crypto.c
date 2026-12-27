/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dummy-fs.h"
#include <platform.h>

int PlatformEd25519Verify(const uint8_t pubkey[PLATFORM_ED25519_KEY_LEN],
                          const uint8_t sig[PLATFORM_ED25519_SIG_LEN],
                          const uint8_t *msg, size_t msgLen) {
    (void)pubkey;
    (void)sig;
    (void)msg;
    (void)msgLen;
    return -ENOSYS;
}

/* Stand-ins whose result shows the inputs, so a test sees what the driver
 * passed. They are not cryptography. */
#define ALL_OPS                                                                \
    (PLATFORM_CRYPTO_X25519 | PLATFORM_CRYPTO_ED25519 |                        \
     PLATFORM_CRYPTO_CHACHA20 | PLATFORM_CRYPTO_POLY1305)

static unsigned cryptoOps = ALL_OPS;
static int cryptoRc;

void DummyCryptoSet(unsigned ops, int rc) {
    cryptoOps = ops;
    cryptoRc = rc;
}

void DummyCryptoReset(void) { DummyCryptoSet(ALL_OPS, 0); }

unsigned PlatformCryptoOps(void) { return cryptoOps; }

static uint8_t foldXor(const uint8_t *data, size_t len) {
    uint8_t x = 0;
    for (size_t i = 0; i < len; i++)
        x ^= data[i];
    return x;
}

int PlatformX25519(const uint8_t scalar[PLATFORM_CRYPTO_KEY_LEN],
                   const uint8_t point[PLATFORM_CRYPTO_KEY_LEN],
                   uint8_t out[PLATFORM_CRYPTO_KEY_LEN]) {
    for (size_t i = 0; i < PLATFORM_CRYPTO_KEY_LEN; i++)
        out[i] = scalar[i] ^ point[i];
    return cryptoRc;
}

int PlatformEd25519Public(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                          uint8_t pubkey[PLATFORM_ED25519_KEY_LEN]) {
    for (size_t i = 0; i < PLATFORM_ED25519_KEY_LEN; i++)
        pubkey[i] = (uint8_t)~seed[i];
    return cryptoRc;
}

/* The seed, the message length (LE), then the XOR of the message. */
int PlatformEd25519Sign(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                        const uint8_t *msg, size_t msgLen,
                        uint8_t sig[PLATFORM_ED25519_SIG_LEN]) {
    memset(sig, 0, PLATFORM_ED25519_SIG_LEN);
    memcpy(sig, seed, PLATFORM_CRYPTO_KEY_LEN);
    for (size_t i = 0; i < 4; i++)
        sig[PLATFORM_CRYPTO_KEY_LEN + i] = (uint8_t)(msgLen >> (8 * i));
    sig[PLATFORM_CRYPTO_KEY_LEN + 4] = foldXor(msg, msgLen);
    return cryptoRc;
}

int PlatformChaCha20(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     uint32_t counter,
                     const uint8_t nonce[PLATFORM_CHACHA20_NONCE_LEN],
                     uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++)
        data[i] ^= (uint8_t)(key[i % PLATFORM_CRYPTO_KEY_LEN] ^
                             nonce[i % PLATFORM_CHACHA20_NONCE_LEN] ^
                             (counter >> (8 * (i % 4))));
    return cryptoRc;
}

/* The message length (LE), the XOR of the message, then the XOR of the key. */
int PlatformPoly1305(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     const uint8_t *msg, size_t msgLen,
                     uint8_t tag[PLATFORM_POLY1305_TAG_LEN]) {
    memset(tag, 0, PLATFORM_POLY1305_TAG_LEN);
    for (size_t i = 0; i < 4; i++)
        tag[i] = (uint8_t)(msgLen >> (8 * i));
    tag[4] = foldXor(msg, msgLen);
    tag[5] = foldXor(key, PLATFORM_CRYPTO_KEY_LEN);
    return cryptoRc;
}
