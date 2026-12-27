/* SPDX-License-Identifier: Apache-2.0 */

/* The key-erasure generator, over a key stream whose every byte tells which
 * key, block and offset it came from. */

#include "unity_fixture.h"

#include <errno.h>
#include <string.h>

#include <chacha-rng.h>

#define BLOCK 64

static int cipherRc;
static size_t cipherFailAt; /* the call that fails, counted from 1 */
static size_t cipherCalls;

static uint8_t streamByte(const uint8_t *key, size_t at) {
    return (uint8_t)(key[at % CHACHA_RNG_KEY_LEN] * 3 + at * 5 + at / BLOCK);
}

static int fakeCipher(const uint8_t *key, uint32_t counter,
                      const uint8_t *nonce, uint8_t *data, size_t len) {
    (void)nonce;
    if (++cipherCalls == cipherFailAt)
        return cipherRc;
    for (size_t i = 0; i < len; i++)
        data[i] ^= streamByte(key, (size_t)counter * BLOCK + i);
    return 0;
}

static chacha_rng_t rng;
static uint8_t fresh[CHACHA_RNG_KEY_LEN], mixed[CHACHA_RNG_KEY_LEN];

TEST_GROUP(chacha_rng);

TEST_SETUP(chacha_rng) {
    cipherCalls = cipherFailAt = 0;
    cipherRc = -EIO;
    rng.cipher = fakeCipher;
    for (size_t i = 0; i < CHACHA_RNG_KEY_LEN; i++) {
        rng.key[i] = (uint8_t)(i + 1);
        fresh[i] = (uint8_t)(0x90 + 7 * i);
        mixed[i] = rng.key[i] ^ fresh[i];
    }
}

TEST_TEAR_DOWN(chacha_rng) {}

/* The key stream's first 32 bytes become the key, and the rest is output. */
static void expectFill(size_t len) {
    static uint8_t out[300];
    memset(out, 0xEE, sizeof(out));
    TEST_ASSERT_EQUAL(0, ChachaRngFill(&rng, fresh, out, len));
    for (size_t i = 0; i < CHACHA_RNG_KEY_LEN; i++)
        TEST_ASSERT_EQUAL_HEX8(streamByte(mixed, i), rng.key[i]);
    for (size_t i = 0; i < len; i++)
        TEST_ASSERT_EQUAL_HEX8(streamByte(mixed, CHACHA_RNG_KEY_LEN + i),
                               out[i]);
    TEST_ASSERT_EQUAL_HEX8(0xEE, out[len]);
}

TEST(chacha_rng, ShortRequest) { expectFill(5); }
TEST(chacha_rng, RequestEndsWithTheFirstBlock) { expectFill(32); }
TEST(chacha_rng, RequestSpansBlocks) { expectFill(33); }
TEST(chacha_rng, LongRequest) { expectFill(299); }
TEST(chacha_rng, EmptyRequestStillReplacesTheKey) { expectFill(0); }

TEST(chacha_rng, FailureGivesNoOutput) {
    uint8_t out[100];
    static const uint8_t zero[100] = {0};
    for (size_t at = 1; at <= 2; at++) {
        cipherCalls = 0;
        cipherFailAt = at;
        memset(out, 0xEE, sizeof(out));
        TEST_ASSERT_EQUAL(-EIO, ChachaRngFill(&rng, fresh, out, sizeof(out)));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(zero, out, sizeof(out));
    }
}

TEST_GROUP_RUNNER(chacha_rng) {
    RUN_TEST_CASE(chacha_rng, ShortRequest);
    RUN_TEST_CASE(chacha_rng, RequestEndsWithTheFirstBlock);
    RUN_TEST_CASE(chacha_rng, RequestSpansBlocks);
    RUN_TEST_CASE(chacha_rng, LongRequest);
    RUN_TEST_CASE(chacha_rng, EmptyRequestStillReplacesTheKey);
    RUN_TEST_CASE(chacha_rng, FailureGivesNoOutput);
}
