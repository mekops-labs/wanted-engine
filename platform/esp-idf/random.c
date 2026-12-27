/* SPDX-License-Identifier: Apache-2.0 */

/* ESP-IDF platform randomness: a CTR-DRBG seeded at boot. The hardware RNG
 * alone is only pseudo-random while the radios and the ADC source are off. */

#include <errno.h>
#include <stdbool.h>

#include <platform.h>
#include <random-seed.h>

#include "bootloader_random.h"
#include "esp_random.h"
#include "mbedtls/ctr_drbg.h"

/* Hardware RNG bytes mixed into each request, so an enabled radio adds to the
 * state. */
#define FRESH_LEN 16

static mbedtls_ctr_drbg_context drbg;
static platform_mutex_t *lock;
static bool seeded;

static int hardwareEntropy(void *ctx, unsigned char *out, size_t len) {
    (void)ctx;
    esp_fill_random(out, len);
    return 0;
}

int EspRandomSeed(void) {
    if (seeded)
        return 0;
    if (lock == NULL)
        lock = PlatformMutexNew();
    if (lock == NULL)
        return -ENOMEM;

    mbedtls_ctr_drbg_init(&drbg);
    bootloader_random_enable();
    int rc = mbedtls_ctr_drbg_seed(&drbg, hardwareEntropy, NULL, NULL, 0);
    bootloader_random_disable();
    if (rc != 0) {
        mbedtls_ctr_drbg_free(&drbg);
        return -EIO;
    }
    seeded = true;
    return 0;
}

int64_t PlatfromGetRandom(uint8_t *buf, size_t buf_len) {
    if (buf == NULL)
        return -EINVAL;
    if (!seeded)
        return -EIO;
    if (buf_len > MBEDTLS_CTR_DRBG_MAX_REQUEST)
        buf_len = MBEDTLS_CTR_DRBG_MAX_REQUEST;

    uint8_t fresh[FRESH_LEN];
    esp_fill_random(fresh, sizeof(fresh));

    PlatformMutexLock(lock);
    int rc = mbedtls_ctr_drbg_random_with_add(&drbg, buf, buf_len, fresh,
                                              sizeof(fresh));
    PlatformMutexUnlock(lock);
    return rc == 0 ? (int64_t)buf_len : -EIO;
}
