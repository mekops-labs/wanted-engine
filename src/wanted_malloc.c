/* SPDX-License-Identifier: Apache-2.0 */

#include <debug_trace.h>
#include <platform.h>
#include <wanted_malloc.h>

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
