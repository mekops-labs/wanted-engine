/* SPDX-License-Identifier: Apache-2.0 */

/* Unit-test platform: no external RAM, so the PSRAM allocator is the ordinary
 * heap. Keeps PlatformExtram* resolvable in the test build. */

#include <stdlib.h>

#include "dummy-fs.h"
#include <platform.h>

static void (*onMalloc)(void *ptr, size_t size);
static void (*onFree)(void *ptr);

void DummyExtramHooks(void (*mallocHook)(void *ptr, size_t size),
                      void (*freeHook)(void *ptr)) {
    onMalloc = mallocHook;
    onFree = freeHook;
}

static size_t limit;

void DummyExtramLimit(size_t max) { limit = max; }

void *PlatformExtramMalloc(size_t size) {
    void *ptr = limit > 0 && size > limit ? NULL : malloc(size);
    if (onMalloc != NULL)
        onMalloc(ptr, size);
    return ptr;
}
void *PlatformExtramRealloc(void *ptr, size_t size) {
    return realloc(ptr, size);
}
void PlatformExtramFree(void *ptr) {
    if (onFree != NULL)
        onFree(ptr);
    free(ptr);
}
