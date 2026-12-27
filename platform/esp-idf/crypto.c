/* SPDX-License-Identifier: Apache-2.0 */

/* Ed25519 and X25519 over vendor/ed25519: the Xtensa SoCs have no ECC
 * peripheral and ESP-IDF's mbedTLS has no Ed25519. ChaCha20 and Poly1305 come
 * from mbedTLS. */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <ed25519.h>

#include <platform.h>
#include <wanted-autoconf.h>

int PlatformEd25519Verify(const uint8_t pubkey[PLATFORM_ED25519_KEY_LEN],
                          const uint8_t sig[PLATFORM_ED25519_SIG_LEN],
                          const uint8_t *msg, size_t msgLen) {
    if (pubkey == NULL || sig == NULL || (msg == NULL && msgLen > 0))
        return -EINVAL;

    return ed25519_verify(sig, msg, msgLen, pubkey) ? 0 : -EBADMSG;
}

#ifdef CONFIG_WANTED_VFS_CRYPTO

#include <curve25519.h>

#include "mbedtls/chacha20.h"
#include "mbedtls/poly1305.h"

unsigned PlatformCryptoOps(void) {
    return PLATFORM_CRYPTO_X25519 | PLATFORM_CRYPTO_ED25519 |
           PLATFORM_CRYPTO_CHACHA20 | PLATFORM_CRYPTO_POLY1305;
}

int PlatformX25519(const uint8_t scalar[PLATFORM_CRYPTO_KEY_LEN],
                   const uint8_t point[PLATFORM_CRYPTO_KEY_LEN],
                   uint8_t out[PLATFORM_CRYPTO_KEY_LEN]) {
    return Curve25519Mul(scalar, point, out);
}

int PlatformEd25519Public(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                          uint8_t pubkey[PLATFORM_ED25519_KEY_LEN]) {
    Curve25519SeedPublic(seed, pubkey);
    return 0;
}

int PlatformEd25519Sign(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                        const uint8_t *msg, size_t msgLen,
                        uint8_t sig[PLATFORM_ED25519_SIG_LEN]) {
    Curve25519SeedSign(seed, msg, msgLen, sig);
    return 0;
}

int PlatformChaCha20(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     uint32_t counter,
                     const uint8_t nonce[PLATFORM_CHACHA20_NONCE_LEN],
                     uint8_t *data, size_t len) {
    return mbedtls_chacha20_crypt(key, nonce, counter, len, data, data) == 0
               ? 0
               : -EIO;
}

int PlatformPoly1305(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     const uint8_t *msg, size_t msgLen,
                     uint8_t tag[PLATFORM_POLY1305_TAG_LEN]) {
    return mbedtls_poly1305_mac(key, msg, msgLen, tag) == 0 ? 0 : -EIO;
}

#endif /* CONFIG_WANTED_VFS_CRYPTO */
