/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* A random generator over ChaCha20 with fast key erasure: each request replaces
 * the key, so a leaked state says nothing about earlier output. Allocates
 * nothing. The caller seeds the key and keeps requests from overlapping. */

#define CHACHA_RNG_KEY_LEN 32
#define CHACHA_RNG_NONCE_LEN 12

/* ChaCha20 (RFC 8439) over `data` in place, from block `counter`. 0 or a
 * negative errno; PlatformChaCha20 has this shape. */
typedef int (*chacha_rng_cipher_t)(const uint8_t key[CHACHA_RNG_KEY_LEN],
                                   uint32_t counter,
                                   const uint8_t nonce[CHACHA_RNG_NONCE_LEN],
                                   uint8_t *data, size_t len);

typedef struct chacha_rng_t {
    uint8_t key[CHACHA_RNG_KEY_LEN];
    chacha_rng_cipher_t cipher;
} chacha_rng_t;

/* Mix `fresh` into the key, then fill `out`. On an error `out` is cleared and
 * holds no random bytes. */
int ChachaRngFill(chacha_rng_t *rng, const uint8_t fresh[CHACHA_RNG_KEY_LEN],
                  uint8_t *out, size_t len);
