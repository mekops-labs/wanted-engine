/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Clear a secret. Volatile, so the compiler keeps the writes to memory that is
 * about to be freed or to leave scope. */
static inline void WantedWipe(void *p, size_t len) {
    volatile uint8_t *b = p;
    while (len-- > 0)
        *b++ = 0;
}
