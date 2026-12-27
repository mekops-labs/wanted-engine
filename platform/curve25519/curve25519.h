/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* X25519 and Ed25519 signing in portable C over vendor/ed25519, for a platform
 * whose crypto library lacks them. No branch or index depends on a secret. */

#define CURVE25519_LEN 32
#define CURVE25519_SIG_LEN 64

/* X25519 (RFC 7748): clamps `scalar`. -EBADMSG on an all-zero result. */
int Curve25519Mul(const uint8_t scalar[CURVE25519_LEN],
                  const uint8_t point[CURVE25519_LEN],
                  uint8_t out[CURVE25519_LEN]);

/* Ed25519 (RFC 8032) from the 32-byte seed. */
void Curve25519SeedPublic(const uint8_t seed[CURVE25519_LEN],
                          uint8_t pubkey[CURVE25519_LEN]);
void Curve25519SeedSign(const uint8_t seed[CURVE25519_LEN], const uint8_t *msg,
                        size_t msgLen, uint8_t sig[CURVE25519_SIG_LEN]);
