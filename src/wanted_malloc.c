/* SPDX-License-Identifier: Apache-2.0 */

#include <stdatomic.h>
#include <stdbool.h>

#include <debug_trace.h>
#include <platform.h>
#include <wanted-autoconf.h>
#include <wanted_malloc.h>
#include <wapp-ram.h>

#ifndef WANTED_CUSTOM_MALLOC
/* The engine's general allocator routes through the platform external-RAM heap,
 * so engine bookkeeping stays out of scarce internal DRAM, which is reserved
 * for worker stacks and DMA. An allocation needing internal RAM uses malloc. */
void *WantedMalloc(size_t s) {
    void *p = PlatformExtramMalloc(s);
    DEBUG_TRACE("%zu -> %p", s, p);

    return p;
}

void WantedFree(void *ptr) {
    if (!ptr)
        return;
    DEBUG_TRACE("%p", ptr);
    PlatformExtramFree(ptr);
}

#endif

/* Only the owner writes `held`, and only a thread's own entry can match it, so
 * the hooks need no lock. */
typedef struct {
    atomic_bool bound;
    atomic_uintptr_t owner;
    atomic_size_t held;
} account_t;

static account_t accounts[CONFIG_WANTED_MAX_WAPPS];

static account_t *mine(void) {
    uintptr_t self = PlatformThreadSelf();

    for (int i = 0; i < CONFIG_WANTED_MAX_WAPPS; i++) {
        account_t *a = &accounts[i];

        if (atomic_load(&a->bound) && atomic_load(&a->owner) == self)
            return a;
    }
    return NULL;
}

static void charge(account_t *a, const void *ptr) {
    if (a != NULL && ptr != NULL)
        atomic_fetch_add(&a->held, PlatformExtramSize(ptr));
}

static void refund(account_t *a, size_t size) {
    if (a == NULL)
        return;
    size_t held = atomic_load(&a->held);

    /* A block from before the bind was not charged. */
    atomic_store(&a->held, held > size ? held - size : 0);
}

void WappRamBind(uint8_t id) {
    if (id >= CONFIG_WANTED_MAX_WAPPS)
        return;
    atomic_store(&accounts[id].held, 0);
    atomic_store(&accounts[id].owner, PlatformThreadSelf());
    atomic_store(&accounts[id].bound, true);
}

void WappRamUnbind(uint8_t id) {
    if (id >= CONFIG_WANTED_MAX_WAPPS)
        return;
    atomic_store(&accounts[id].bound, false);
    atomic_store(&accounts[id].held, 0);
}

void *WappRamMalloc(unsigned int size) {
    void *ptr = PlatformExtramMalloc(size);

    charge(mine(), ptr);
    return ptr;
}

void *WappRamRealloc(void *ptr, unsigned int size) {
    account_t *a = mine();
    size_t old = a != NULL && ptr != NULL ? PlatformExtramSize(ptr) : 0;
    void *moved = PlatformExtramRealloc(ptr, size);

    /* A failed resize keeps the old block. */
    if (moved != NULL || size == 0)
        refund(a, old);
    charge(a, moved);
    return moved;
}

void WappRamFree(void *ptr) {
    account_t *a = mine();

    if (a != NULL && ptr != NULL)
        refund(a, PlatformExtramSize(ptr));
    PlatformExtramFree(ptr);
}

size_t WappRamHeld(uint8_t id) {
    if (id >= CONFIG_WANTED_MAX_WAPPS || !atomic_load(&accounts[id].bound))
        return 0;
    return atomic_load(&accounts[id].held);
}
