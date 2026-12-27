/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <ed25519.h>
#include <fe.h>
#include <wanted-wipe.h>

#include "curve25519.h"

#define EXPANDED_LEN 64 /* a seed hashed into its scalar and nonce prefix */

/* More than the deepest call chain below takes: about 1.7 KB on Xtensa. */
#define STACK_USE 3072

static void clearStack(void) {
    uint8_t used[STACK_USE];
    WantedWipe(used, sizeof(used));
}

/* The compiler and the vendored code leave keys, nonces and temporaries in dead
 * frames. Each operation runs in a function of its own, and this clears that
 * stretch of stack once it has returned. */
static void (*volatile const forgetFrames)(void) = clearStack;

/* The ladder's working values; every one of them depends on the scalar. */
struct ladder_t {
    uint8_t k[CURVE25519_LEN];
    fe x1, x2, z2, x3, z3, a, b;
};

/* One ladder step, RFC 7748 section 5. `a` and `b` are scratch. */
static void step(struct ladder_t *l) {
    fe_sub(l->a, l->x3, l->z3);
    fe_sub(l->b, l->x2, l->z2);
    fe_add(l->x2, l->x2, l->z2);
    fe_add(l->z2, l->x3, l->z3);
    fe_mul(l->z3, l->a, l->x2);
    fe_mul(l->z2, l->z2, l->b);
    fe_sq(l->a, l->b);
    fe_sq(l->b, l->x2);
    fe_add(l->x3, l->z3, l->z2);
    fe_sub(l->z2, l->z3, l->z2);
    fe_mul(l->x2, l->b, l->a);
    fe_sub(l->b, l->b, l->a);
    fe_sq(l->z2, l->z2);
    fe_mul121666(l->z3, l->b);
    fe_sq(l->x3, l->x3);
    fe_add(l->a, l->a, l->z3);
    fe_mul(l->z3, l->x1, l->z2);
    fe_mul(l->z2, l->b, l->a);
}

static int mul(const uint8_t scalar[CURVE25519_LEN],
               const uint8_t point[CURVE25519_LEN],
               uint8_t out[CURVE25519_LEN]) {
    struct ladder_t l;
    memcpy(l.k, scalar, sizeof(l.k));
    l.k[0] &= 248;
    l.k[31] &= 127;
    l.k[31] |= 64;

    fe_frombytes(l.x1, point);
    fe_1(l.x2);
    fe_0(l.z2);
    fe_copy(l.x3, l.x1);
    fe_1(l.z3);

    unsigned swap = 0;
    for (int pos = 254; pos >= 0; pos--) {
        unsigned bit = (l.k[pos / 8] >> (pos % 8)) & 1U;
        swap ^= bit;
        fe_cswap(l.x2, l.x3, swap);
        fe_cswap(l.z2, l.z3, swap);
        swap = bit;
        step(&l);
    }
    fe_cswap(l.x2, l.x3, swap);
    fe_cswap(l.z2, l.z3, swap);

    fe_invert(l.z2, l.z2);
    fe_mul(l.x2, l.x2, l.z2);
    fe_tobytes(out, l.x2);
    WantedWipe(&l, sizeof(l));

    uint8_t any = 0;
    for (size_t i = 0; i < CURVE25519_LEN; i++)
        any |= out[i];
    return any == 0 ? -EBADMSG : 0;
}

static void seedPublic(const uint8_t seed[CURVE25519_LEN],
                       uint8_t pubkey[CURVE25519_LEN]) {
    uint8_t expanded[EXPANDED_LEN];
    ed25519_create_keypair(pubkey, expanded, seed);
    WantedWipe(expanded, sizeof(expanded));
}

/* The public key is derived here, never taken from the caller: signing under a
 * public key that does not match the seed reveals the private key. */
static void seedSign(const uint8_t seed[CURVE25519_LEN], const uint8_t *msg,
                     size_t msgLen, uint8_t sig[CURVE25519_SIG_LEN]) {
    uint8_t expanded[EXPANDED_LEN];
    uint8_t pubkey[CURVE25519_LEN];
    ed25519_create_keypair(pubkey, expanded, seed);
    ed25519_sign(sig, msg, msgLen, pubkey, expanded);
    WantedWipe(expanded, sizeof(expanded));
}

/* Called through volatile pointers so that none is inlined: a frame merged into
 * its caller's would outlive the clearing. */
static int (*volatile const mulCall)(const uint8_t *, const uint8_t *,
                                     uint8_t *) = mul;
static void (*volatile const publicCall)(const uint8_t *,
                                         uint8_t *) = seedPublic;
static void (*volatile const signCall)(const uint8_t *, const uint8_t *, size_t,
                                       uint8_t *) = seedSign;

int Curve25519Mul(const uint8_t scalar[CURVE25519_LEN],
                  const uint8_t point[CURVE25519_LEN],
                  uint8_t out[CURVE25519_LEN]) {
    int rc = mulCall(scalar, point, out);
    forgetFrames();
    return rc;
}

void Curve25519SeedPublic(const uint8_t seed[CURVE25519_LEN],
                          uint8_t pubkey[CURVE25519_LEN]) {
    publicCall(seed, pubkey);
    forgetFrames();
}

void Curve25519SeedSign(const uint8_t seed[CURVE25519_LEN], const uint8_t *msg,
                        size_t msgLen, uint8_t sig[CURVE25519_SIG_LEN]) {
    signCall(seed, msg, msgLen, sig);
    forgetFrames();
}
