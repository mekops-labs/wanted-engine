/* SPDX-License-Identifier: Apache-2.0 */

/* ESP-IDF platform randomness: a ChaCha20 generator seeded at boot. The
 * hardware RNG alone is only pseudo-random while the radios and the ADC source
 * are off. ChaCha20 is software, so a request allocates nothing. */

#include <errno.h>
#include <stdbool.h>

#include <chacha-rng.h>
#include <platform.h>
#include <random-seed.h>
#include <wanted-wipe.h>

#include "bootloader_random.h"
#include "esp_random.h"
#include "mbedtls/chacha20.h"
#include "mbedtls/sha256.h"

/* Hardware RNG bytes hashed into the 32-byte seed. */
#define RAW_SEED_LEN 128

static int cipher(const uint8_t key[CHACHA_RNG_KEY_LEN], uint32_t counter,
                  const uint8_t nonce[CHACHA_RNG_NONCE_LEN], uint8_t *data,
                  size_t len) {
    return mbedtls_chacha20_crypt(key, nonce, counter, len, data, data) == 0
               ? 0
               : -EIO;
}

static chacha_rng_t rng = {.cipher = cipher};
static platform_mutex_t *lock;
static bool seeded;

int EspRandomSeed(void) {
    if (seeded)
        return 0;
    if (lock == NULL)
        lock = PlatformMutexNew();
    if (lock == NULL)
        return -ENOMEM;

    uint8_t raw[RAW_SEED_LEN];
    bootloader_random_enable();
    esp_fill_random(raw, sizeof(raw));
    bootloader_random_disable();
    int rc = mbedtls_sha256(raw, sizeof(raw), rng.key, 0 /* not SHA-224 */);
    WantedWipe(raw, sizeof(raw));
    if (rc != 0)
        return -EIO;
    seeded = true;
    return 0;
}

int64_t PlatfromGetRandom(uint8_t *buf, size_t buf_len) {
    if (buf == NULL)
        return -EINVAL;
    if (!seeded)
        return -EIO;

    /* Mixed into each request, so an enabled radio adds to the state. */
    uint8_t fresh[CHACHA_RNG_KEY_LEN];
    esp_fill_random(fresh, sizeof(fresh));

    PlatformMutexLock(lock);
    int rc = ChachaRngFill(&rng, fresh, buf, buf_len);
    PlatformMutexUnlock(lock);
    return rc == 0 ? (int64_t)buf_len : rc;
}
