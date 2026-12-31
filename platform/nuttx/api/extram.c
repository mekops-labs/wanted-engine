/* SPDX-License-Identifier: Apache-2.0 */

/* External-RAM (PSRAM) heap for large engine buffers, carved as a private NuttX
 * `mm` heap out of one allocation too big for internal RAM, which guarantees it
 * is PSRAM-backed. Without PSRAM the calls fall back to the ordinary heap. */

#include <stdlib.h>
#include <string.h>

#include <platform.h>

#ifdef __NuttX__

#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>

#include <nuttx/mm/mm.h>

#if defined(CONFIG_RP23XX_PSRAM_HEAP_SEPARATE)
#include <arch/chip/psram.h>
#endif

#include <debug_trace.h>

#ifndef WANTED_EXTRAM_POOL_SIZE
#define WANTED_EXTRAM_POOL_SIZE (3 * 1024 * 1024)
#endif

/* PSRAM cached window, per target - this file is shared across every NuttX
 * board the engine runs on, and the two currently supported have PSRAM at
 * unrelated addresses. */
#if defined(CONFIG_ARCH_CHIP_RP23XX)
/* RP2350 Feather, CS1 cached window: 8 MB @ 0x11000000. */
#define PSRAM_LO 0x11000000u
#define PSRAM_HI 0x11800000u
#else
/* ESP32 PSRAM cached window (CONFIG_HEAP2_BASE, 4 MB). */
#define PSRAM_LO 0x3f800000u
#define PSRAM_HI 0x3fc00000u
#endif

static struct mm_heap_s *g_extram;
static uintptr_t
    g_extram_lo; /* pool bounds, for routing free()/realloc() of a */
static uintptr_t g_extram_hi; /* pointer to the right heap (see in_extram). */
static bool g_extram_tried;

/* True when ptr was handed out by the PSRAM pool (vs the ordinary heap). The
 * pool is one contiguous mm region, so a range check is exact. NULL is treated
 * as "not ours" so free(NULL)/realloc(NULL,..) take the libc path. */
static bool in_extram(const void *ptr) {
    uintptr_t a = (uintptr_t)ptr;
    return (g_extram != NULL) && (a >= g_extram_lo) && (a < g_extram_hi);
}

static void extram_init(void) {
    if (g_extram_tried)
        return;
    g_extram_tried = true;

#if defined(CONFIG_RP23XX_PSRAM_HEAP_SEPARATE)
    /* PSRAM is its own independent mm_heap_s here, so no malloc()-probe dance
     * is needed: the whole region is already known and initialized by the arch
     * layer before this runs. */
    g_extram = rp23xx_psram_heap();
    if (g_extram != NULL) {
        g_extram_lo = PSRAM_LO;
        g_extram_hi = PSRAM_HI;
        DEBUG_TRACE("extram: separate PSRAM heap @ %p", (void *)g_extram);
    } else {
        DEBUG_TRACE("extram: rp23xx_psram_heap() returned NULL");
    }
    return;
#endif

    /* Grab as much PSRAM as possible from the common heap, so that heap then
     * hands out internal RAM only and WiFi DMA and task stacks stay there
     * without a separate DMA iheap. Try from near the full HEAP2 size down. */
    static const size_t try_sizes[] = {
        0x3F0000, 0x3E0000, 0x3C0000, 0x380000, 0x300000, 0x200000, 0x100000,
    };
    void *pool = NULL;
    size_t got = 0;
    for (unsigned i = 0; i < sizeof(try_sizes) / sizeof(try_sizes[0]); i++) {
        pool = malloc(try_sizes[i]);
        if (pool == NULL)
            continue;
        uintptr_t a = (uintptr_t)pool;
        if (a < PSRAM_LO || a >= PSRAM_HI) {
            free(pool); /* internal — not what we want for the pool */
            pool = NULL;
            continue;
        }
        got = try_sizes[i];
        break;
    }

    if (pool == NULL) {
        DEBUG_TRACE("extram: no PSRAM pool, using internal heap");
        return;
    }

    g_extram = mm_initialize("wanted-extram", pool, got);
    g_extram_lo = (uintptr_t)pool;
    g_extram_hi = (uintptr_t)pool + got;
    DEBUG_TRACE("extram: PSRAM heap @ %p (%u bytes)", pool, (unsigned)got);
}

/* Forces the PSRAM grab as early in boot as possible, before RP2350's merged
 * SRAM+PSRAM heap fragments its one giant free node. Not needed on ESP32; see
 * the platform guide. */
void PlatformExtramEarlyInit(void) { extram_init(); }

void *PlatformExtramMalloc(size_t size) {
    extram_init();
    return (g_extram != NULL) ? mm_malloc(g_extram, size) : malloc(size);
}

void *PlatformExtramRealloc(void *ptr, size_t size) {
    extram_init();
    /* Grow a pool pointer (or a fresh alloc, ptr==NULL) in the pool; resize an
     * ordinary-heap pointer with libc. mm_realloc must never see a foreign
     * pointer, hence the explicit in_extram gate. */
    if (g_extram != NULL && (ptr == NULL || in_extram(ptr)))
        return mm_realloc(g_extram, ptr, size);
    return realloc(ptr, size);
}

void PlatformExtramFree(void *ptr) {
    if (in_extram(ptr))
        mm_free(g_extram, ptr);
    else
        free(ptr);
}

size_t PlatformExtramSize(const void *ptr) {
    return in_extram(ptr) ? mm_malloc_size(g_extram, (void *)ptr)
                          : malloc_size((void *)ptr);
}

#ifdef CONFIG_RP23XX_PSRAM_HEAP_SEPARATE
static platform_ram_t ramOf(struct mallinfo mi) {
    platform_ram_t ram = {
        .free_b = (size_t)mi.fordblks,
        .total_b = (size_t)mi.arena,
    };
    return ram;
}
#endif

/* A heap that merges both kinds of RAM cannot tell them apart. */
void PlatformRamStats(platform_ram_t *internal, platform_ram_t *external) {
    memset(internal, 0, sizeof(*internal));
    memset(external, 0, sizeof(*external));
#ifdef CONFIG_RP23XX_PSRAM_HEAP_SEPARATE
    extram_init();
    *internal = ramOf(mallinfo());
    if (g_extram != NULL)
        *external = ramOf(mm_mallinfo(g_extram));
#endif
}

#else /* !__NuttX__ — host scaffolding, no PSRAM */

void PlatformRamStats(platform_ram_t *internal, platform_ram_t *external) {
    memset(internal, 0, sizeof(*internal));
    memset(external, 0, sizeof(*external));
}

void *PlatformExtramMalloc(size_t size) { return malloc(size); }
void *PlatformExtramRealloc(void *ptr, size_t size) {
    return realloc(ptr, size);
}
void PlatformExtramFree(void *ptr) { free(ptr); }
size_t PlatformExtramSize(const void *ptr) {
    (void)ptr;
    return 0;
}
void PlatformExtramEarlyInit(void) {}

#endif /* __NuttX__ */
