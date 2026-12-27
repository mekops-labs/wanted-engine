/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <platform.h>

#if SECURE_SOCKETS

#include <openssl/err.h>
#include <openssl/evp.h>

/* The y-coordinates of the points whose order divides 8. OpenSSL's check is
 * cofactorless and takes them as keys, and a signature under one can be forged
 * without the private key. */
static const uint8_t smallOrder[][PLATFORM_ED25519_KEY_LEN] = {
    /* 0 (order 4) */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* 1 (order 1) */
    {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* order 8 */
    {0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4,
     0x89, 0xf2, 0xef, 0x98, 0xf0, 0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6,
     0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc, 0x05},
    /* order 8 */
    {0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b,
     0x76, 0x0d, 0x10, 0x67, 0x0f, 0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39,
     0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03, 0x7a},
    /* p-1 (order 2) */
    {0xec, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f},
    /* p (order 4) */
    {0xed, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f},
    /* p+1 (order 1) */
    {0xee, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f},
};

/* The key is public, so the comparison may stop early. */
static bool hasSmallOrder(const uint8_t pubkey[PLATFORM_ED25519_KEY_LEN]) {
    uint8_t y[PLATFORM_ED25519_KEY_LEN];
    memcpy(y, pubkey, sizeof(y));
    y[PLATFORM_ED25519_KEY_LEN - 1] &= 0x7f; /* the sign of x */
    for (size_t i = 0; i < sizeof(smallOrder) / sizeof(smallOrder[0]); i++) {
        if (memcmp(y, smallOrder[i], sizeof(y)) == 0)
            return true;
    }
    return false;
}

int PlatformEd25519Verify(const uint8_t pubkey[PLATFORM_ED25519_KEY_LEN],
                          const uint8_t sig[PLATFORM_ED25519_SIG_LEN],
                          const uint8_t *msg, size_t msgLen) {
    if (pubkey == NULL || sig == NULL || (msg == NULL && msgLen > 0))
        return -EINVAL;
    if (hasSmallOrder(pubkey))
        return -EBADMSG;

    EVP_PKEY *pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, pubkey,
                                                 PLATFORM_ED25519_KEY_LEN);
    if (pkey == NULL)
        return -EINVAL;

    EVP_MD_CTX *md = EVP_MD_CTX_new();
    if (md == NULL) {
        EVP_PKEY_free(pkey);
        return -ENOMEM;
    }

    int ret = -EIO;
    if (EVP_DigestVerifyInit(md, NULL, NULL, NULL, pkey) == 1) {
        int ok =
            EVP_DigestVerify(md, sig, PLATFORM_ED25519_SIG_LEN, msg, msgLen);
        ret = (ok == 1) ? 0 : -EBADMSG;
    }

    EVP_MD_CTX_free(md);
    EVP_PKEY_free(pkey);
    return ret;
}

unsigned PlatformCryptoOps(void) {
    return PLATFORM_CRYPTO_X25519 | PLATFORM_CRYPTO_ED25519 |
           PLATFORM_CRYPTO_CHACHA20 | PLATFORM_CRYPTO_POLY1305;
}

/* A failed call leaves an entry in the thread's OpenSSL error queue, which a
 * later TLS call on the thread would take for its own. */
static int done(int rc) {
    if (rc < 0)
        ERR_clear_error();
    return rc;
}

int PlatformX25519(const uint8_t scalar[PLATFORM_CRYPTO_KEY_LEN],
                   const uint8_t point[PLATFORM_CRYPTO_KEY_LEN],
                   uint8_t out[PLATFORM_CRYPTO_KEY_LEN]) {
    int rc = -ENOMEM;
    size_t len = PLATFORM_CRYPTO_KEY_LEN;
    EVP_PKEY_CTX *ctx = NULL;
    EVP_PKEY *priv = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, scalar,
                                                  PLATFORM_CRYPTO_KEY_LEN);
    EVP_PKEY *peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, point,
                                                 PLATFORM_CRYPTO_KEY_LEN);
    if (priv != NULL && peer != NULL)
        ctx = EVP_PKEY_CTX_new(priv, NULL);
    if (ctx != NULL) {
        rc = -EIO;
        /* Once the peer is set, an all-zero result is what fails a derive. */
        if (EVP_PKEY_derive_init(ctx) == 1 &&
            EVP_PKEY_derive_set_peer(ctx, peer) == 1)
            rc = EVP_PKEY_derive(ctx, out, &len) == 1 ? 0 : -EBADMSG;
    }
    EVP_PKEY_CTX_free(ctx);
    EVP_PKEY_free(peer);
    EVP_PKEY_free(priv);
    return done(rc);
}

int PlatformEd25519Public(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                          uint8_t pubkey[PLATFORM_ED25519_KEY_LEN]) {
    size_t len = PLATFORM_ED25519_KEY_LEN;
    EVP_PKEY *pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed,
                                                  PLATFORM_CRYPTO_KEY_LEN);
    if (pkey == NULL)
        return done(-ENOMEM);
    int rc = EVP_PKEY_get_raw_public_key(pkey, pubkey, &len) == 1 ? 0 : -EIO;
    EVP_PKEY_free(pkey);
    return done(rc);
}

/* Ed25519 and Poly1305 are both one-shot "signatures" to OpenSSL. */
static int signOnce(int type, const uint8_t *key, const uint8_t *msg,
                    size_t msgLen, uint8_t *out, size_t outLen) {
    int rc = -ENOMEM;
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    EVP_PKEY *pkey =
        EVP_PKEY_new_raw_private_key(type, NULL, key, PLATFORM_CRYPTO_KEY_LEN);
    if (md != NULL && pkey != NULL) {
        rc = EVP_DigestSignInit(md, NULL, NULL, NULL, pkey) == 1 &&
                     EVP_DigestSign(md, out, &outLen, msg, msgLen) == 1
                 ? 0
                 : -EIO;
    }
    EVP_MD_CTX_free(md);
    EVP_PKEY_free(pkey);
    return done(rc);
}

int PlatformEd25519Sign(const uint8_t seed[PLATFORM_CRYPTO_KEY_LEN],
                        const uint8_t *msg, size_t msgLen,
                        uint8_t sig[PLATFORM_ED25519_SIG_LEN]) {
    return signOnce(EVP_PKEY_ED25519, seed, msg, msgLen, sig,
                    PLATFORM_ED25519_SIG_LEN);
}

int PlatformPoly1305(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     const uint8_t *msg, size_t msgLen,
                     uint8_t tag[PLATFORM_POLY1305_TAG_LEN]) {
    return signOnce(EVP_PKEY_POLY1305, key, msg, msgLen, tag,
                    PLATFORM_POLY1305_TAG_LEN);
}

int PlatformChaCha20(const uint8_t key[PLATFORM_CRYPTO_KEY_LEN],
                     uint32_t counter,
                     const uint8_t nonce[PLATFORM_CHACHA20_NONCE_LEN],
                     uint8_t *data, size_t len) {
    if (len > INT_MAX)
        return -EINVAL;

    /* OpenSSL takes the block counter as the first 4 bytes of the IV. */
    uint8_t iv[4 + PLATFORM_CHACHA20_NONCE_LEN];
    for (size_t i = 0; i < 4; i++)
        iv[i] = (uint8_t)(counter >> (8 * i));
    memcpy(iv + 4, nonce, PLATFORM_CHACHA20_NONCE_LEN);

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (ctx == NULL)
        return done(-ENOMEM);
    int outLen = 0;
    int rc = EVP_EncryptInit_ex(ctx, EVP_chacha20(), NULL, key, iv) == 1 &&
                     EVP_EncryptUpdate(ctx, data, &outLen, data, (int)len) == 1
                 ? 0
                 : -EIO;
    EVP_CIPHER_CTX_free(ctx);
    return done(rc);
}

#else /* !SECURE_SOCKETS */

int PlatformEd25519Verify(const uint8_t pubkey[PLATFORM_ED25519_KEY_LEN],
                          const uint8_t sig[PLATFORM_ED25519_SIG_LEN],
                          const uint8_t *msg, size_t msgLen) {
    (void)pubkey;
    (void)sig;
    (void)msg;
    (void)msgLen;
    return -ENOSYS;
}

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

#endif /* SECURE_SOCKETS */
