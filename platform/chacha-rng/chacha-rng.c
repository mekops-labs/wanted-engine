/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <wanted-wipe.h>

#include "chacha-rng.h"

#define BLOCK_LEN 64

int ChachaRngFill(chacha_rng_t *rng, const uint8_t fresh[CHACHA_RNG_KEY_LEN],
                  uint8_t *out, size_t len) {
    /* No key is used twice, so the nonce can stay the same. */
    static const uint8_t nonce[CHACHA_RNG_NONCE_LEN] = {0};
    uint8_t key[CHACHA_RNG_KEY_LEN];
    uint8_t block[BLOCK_LEN] = {0};
    size_t head = sizeof(block) - sizeof(rng->key);
    if (head > len)
        head = len;

    if (len > 0)
        memset(out, 0, len);
    for (size_t i = 0; i < sizeof(key); i++)
        key[i] = rng->key[i] ^ fresh[i];

    int rc = rng->cipher(key, 0, nonce, block, sizeof(block));
    if (rc == 0) {
        memcpy(rng->key, block, sizeof(rng->key));
        if (len > head)
            rc = rng->cipher(key, 1, nonce, out + head, len - head);
        if (rc == 0 && head > 0)
            memcpy(out, block + sizeof(rng->key), head);
    }
    if (rc != 0 && len > 0)
        memset(out, 0, len);
    WantedWipe(block, sizeof(block));
    WantedWipe(key, sizeof(key));
    return rc;
}
