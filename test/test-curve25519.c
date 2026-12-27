/* SPDX-License-Identifier: Apache-2.0 */

/* The portable X25519 and Ed25519 signing code against RFC 7748 and RFC 8032,
 * without the platform wiring. */

#include "unity_fixture.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>

#include <curve25519.h>
#include <ed25519.h>
#include <sha512.h>

TEST_GROUP(curve25519);

TEST_SETUP(curve25519) {}
TEST_TEAR_DOWN(curve25519) {}

static size_t unhex(const char *hex, uint8_t *out) {
    size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        for (size_t j = 0; j < 2; j++) {
            char c = hex[2 * i + j];
            v = v << 4 | (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
        }
        out[i] = (uint8_t)v;
    }
    return n;
}

static void expectMul(const char *scalar, const char *point, const char *want) {
    uint8_t k[32], u[32], w[32], out[32];
    unhex(scalar, k);
    unhex(point, u);
    unhex(want, w);
    TEST_ASSERT_EQUAL(0, Curve25519Mul(k, u, out));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(w, out, 32);
}

TEST(curve25519, X25519Vectors) {
    expectMul(
        "a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4",
        "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c",
        "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");
    /* A u-coordinate with its top bit set, which X25519 ignores. */
    expectMul(
        "4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d",
        "e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493",
        "95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957");
}

TEST(curve25519, X25519Iterated) {
    uint8_t k[32] = {9}, u[32] = {9}, out[32], want[32];
    for (int i = 0; i < 1000; i++) {
        TEST_ASSERT_EQUAL(0, Curve25519Mul(k, u, out));
        memcpy(u, k, 32);
        memcpy(k, out, 32);
    }
    unhex("684cf59ba83309552800ef566f2f4d3c1c3887c49360e3875f2eb94d99532c51",
          want);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, k, 32);
}

TEST(curve25519, X25519ZeroResultRefused) {
    static const uint8_t k[32] = {8, 1, 2, 3};
    uint8_t u[32] = {0}, out[32];
    TEST_ASSERT_EQUAL(-EBADMSG, Curve25519Mul(k, u, out));
    u[0] = 1;
    TEST_ASSERT_EQUAL(-EBADMSG, Curve25519Mul(k, u, out));
}

/* RFC 8032 section 7.1: seed, public key, message, signature. */
static const struct {
    const char *seed, *pubkey, *msg, *sig;
} signVectors[] = {
    {"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
     "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
    {"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
     "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
     "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
    {"c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
     "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
     "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
     "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
};

TEST(curve25519, Ed25519Vectors) {
    for (size_t i = 0; i < sizeof(signVectors) / sizeof(signVectors[0]); i++) {
        uint8_t seed[32], pubkey[32], msg[8], sig[64], out[64] = {0};
        unhex(signVectors[i].seed, seed);
        unhex(signVectors[i].pubkey, pubkey);
        size_t len = unhex(signVectors[i].msg, msg);
        unhex(signVectors[i].sig, sig);
        Curve25519SeedPublic(seed, out);
        TEST_ASSERT_EQUAL_HEX8_ARRAY(pubkey, out, 32);
        Curve25519SeedSign(seed, msg, len, out);
        TEST_ASSERT_EQUAL_HEX8_ARRAY(sig, out, 64);
    }
}

TEST(curve25519, LongMessageVerifies) {
    static uint8_t msg[64 * 1024];
    uint8_t seed[32] = {1, 2, 3}, pubkey[32] = {0}, sig[64] = {0};
    for (size_t i = 0; i < sizeof(msg); i++)
        msg[i] = (uint8_t)(i * 7);
    Curve25519SeedPublic(seed, pubkey);
    Curve25519SeedSign(seed, msg, sizeof(msg), sig);
    TEST_ASSERT_EQUAL(1, ed25519_verify(sig, msg, sizeof(msg), pubkey));
}

/* ── What an operation leaves on the stack ───────────────────────────────── */

#define STACK_LEN (256 * 1024)
#define STACK_ALIGN 4096
#define PIECE 8 /* bytes of a secret that count as a leak */

static uint8_t opSeed[32], opMsg[200], opOut[64];

static void *runMul(void *arg) {
    static const uint8_t base[32] = {9};
    (void)Curve25519Mul(opSeed, base, opOut);
    return arg;
}

static void *runPublic(void *arg) {
    Curve25519SeedPublic(opSeed, opOut);
    return arg;
}

static void *runSign(void *arg) {
    Curve25519SeedSign(opSeed, opMsg, sizeof(opMsg), opOut);
    return arg;
}

/* Copies of any piece of `secret`, as bytes or as SHA-512's swapped words. */
static size_t leaks(const uint8_t *stack, const uint8_t *secret, size_t len) {
    size_t found = 0;
    for (size_t p = 0; p + PIECE <= len; p += PIECE) {
        uint8_t swapped[PIECE];
        for (size_t i = 0; i < PIECE; i++)
            swapped[i] = secret[p + PIECE - 1 - i];
        for (size_t i = 0; i + PIECE <= STACK_LEN; i++)
            found += memcmp(stack + i, secret + p, PIECE) == 0 ||
                     memcmp(stack + i, swapped, PIECE) == 0;
    }
    return found;
}

static void expectCleanStack(void *(*op)(void *), const char *name) {
    uint8_t expanded[64], nonce[64];
    sha512_context hash;
    for (size_t i = 0; i < sizeof(opSeed); i++)
        opSeed[i] = (uint8_t)(0x51 + 37 * i);
    sha512(opSeed, sizeof(opSeed), expanded);
    sha512_init(&hash);
    sha512_update(&hash, expanded + 32, 32);
    sha512_update(&hash, opMsg, sizeof(opMsg));
    sha512_final(&hash, nonce);

    static uint8_t room[STACK_LEN + STACK_ALIGN];
    uint8_t *stack =
        room + (STACK_ALIGN - (uintptr_t)room % STACK_ALIGN) % STACK_ALIGN;
    memset(stack, 0, STACK_LEN);
    pthread_attr_t attr;
    pthread_t thread;
    TEST_ASSERT_EQUAL(0, pthread_attr_init(&attr));
    TEST_ASSERT_EQUAL(0, pthread_attr_setstack(&attr, stack, STACK_LEN));
    TEST_ASSERT_EQUAL(0, pthread_create(&thread, &attr, op, NULL));
    TEST_ASSERT_EQUAL(0, pthread_join(thread, NULL));
    pthread_attr_destroy(&attr);

    size_t found = leaks(stack, opSeed, sizeof(opSeed)) +
                   leaks(stack, expanded, sizeof(expanded)) +
                   leaks(stack, nonce, sizeof(nonce));
    TEST_ASSERT_EQUAL_MESSAGE(0, found, name);
}

TEST(curve25519, StackHoldsNoSecret) {
    expectCleanStack(runMul, "x25519");
    expectCleanStack(runPublic, "ed25519 public");
    expectCleanStack(runSign, "ed25519 sign");
}

TEST_GROUP_RUNNER(curve25519) {
    RUN_TEST_CASE(curve25519, X25519Vectors);
    RUN_TEST_CASE(curve25519, X25519Iterated);
    RUN_TEST_CASE(curve25519, X25519ZeroResultRefused);
    RUN_TEST_CASE(curve25519, Ed25519Vectors);
    RUN_TEST_CASE(curve25519, LongMessageVerifies);
    RUN_TEST_CASE(curve25519, StackHoldsNoSecret);
}
