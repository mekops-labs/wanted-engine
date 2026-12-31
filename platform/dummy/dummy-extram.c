/* SPDX-License-Identifier: Apache-2.0 */

/* Unit-test platform: no external RAM, so the PSRAM allocator is the ordinary
 * heap. Keeps PlatformExtram* resolvable in the test build. */

#include <malloc.h>
#include <stdbool.h>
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

static size_t refuseMin;
static size_t refuseMax;

void DummyExtramRefuse(size_t min, size_t max) {
    refuseMin = min;
    refuseMax = max;
}

void *PlatformExtramMalloc(size_t size) {
    bool refused = size > 0 && size >= refuseMin && size <= refuseMax;
    void *ptr = refused ? NULL : malloc(size);
    if (onMalloc != NULL)
        onMalloc(ptr, size);
    return ptr;
}
void *PlatformExtramRealloc(void *ptr, size_t size) {
    return realloc(ptr, size);
}
size_t PlatformExtramSize(const void *ptr) {
    return malloc_usable_size((void *)ptr);
}
void PlatformExtramFree(void *ptr) {
    if (onFree != NULL)
        onFree(ptr);
    free(ptr);
}
