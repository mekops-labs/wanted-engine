/* SPDX-License-Identifier: Apache-2.0 */

/* The /dev/crypto seam on a build with no backend: it offers no operation, so
 * the driver refuses every grant with -ENOSYS. */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <platform.h>

unsigned PlatformCryptoOps(void) { return 0; }

int PlatformX25519(const uint8_t scalar[PLATFORM_CRYPTO_KEY_LEN],
                   const uint8_t point[PLATFORM_CRYPTO_KEY_LEN],
                   uint8_t out[PLATFORM_CRYPTO_KEY_LEN]) {
    (void)scalar;
    (void)point;
    (void)out;
    return -ENOSYS;
}

int PlatformEd25519Public(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                          uint8_t pubkey[PLATFORM_ED25519_KEY_LEN]) {
    (void)seed;
    (void)pubkey;
    return -ENOSYS;
}

int PlatformEd25519Sign(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                        const uint8_t *msg, size_t msgLen,
                        uint8_t sig[PLATFORM_ED25519_SIG_LEN]) {
    (void)seed;
    (void)msg;
    (void)msgLen;
    (void)sig;
    return -ENOSYS;
}

int PlatformChaCha20(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     uint32_t counter,
                     const uint8_t nonce[PLATFORM_CHACHA20_NONCE_LEN],
                     uint8_t *data, size_t len) {
    (void)key;
    (void)counter;
    (void)nonce;
    (void)data;
    (void)len;
    return -ENOSYS;
}

int PlatformPoly1305(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     const uint8_t *msg, size_t msgLen,
                     uint8_t tag[PLATFORM_POLY1305_TAG_LEN]) {
    (void)key;
    (void)msg;
    (void)msgLen;
    (void)tag;
    return -ENOSYS;
}
