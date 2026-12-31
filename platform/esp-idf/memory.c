/* SPDX-License-Identifier: Apache-2.0 */

/* ESP-IDF platform memory stats. heap_caps aggregates internal DRAM and, when
 * CONFIG_SPIRAM_USE_MALLOC is set, the PSRAM pool — matching where the engine's
 * allocations land. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>

#include <platform.h>

#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"

void PlatformMemoryStats(size_t *heap_used, size_t *heap_total) {
    size_t total = heap_caps_get_total_size(MALLOC_CAP_DEFAULT);
    size_t freeb = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    if (heap_total)
        *heap_total = total;
    if (heap_used)
        *heap_used = (total > freeb) ? total - freeb : 0;
}

static platform_ram_t ramOf(uint32_t caps) {
    platform_ram_t ram = {
        .free_b = heap_caps_get_free_size(caps),
        .total_b = heap_caps_get_total_size(caps),
    };
    return ram;
}

void PlatformRamStats(platform_ram_t *internal, platform_ram_t *external) {
    *internal = ramOf(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    *external = ramOf(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

/* Registry and volumes live on the "persist" littlefs partition the app mounts
 * at boot; 0 when it is unmounted. The label must match app_main.c's. */
#define PERSIST_PARTITION_LABEL "persist"

void PlatformStorageStats(size_t *free_b, size_t *total_b) {
    size_t total = 0, used = 0;
    if (free_b)
        *free_b = 0;
    if (total_b)
        *total_b = 0;
    if (esp_littlefs_info(PERSIST_PARTITION_LABEL, &total, &used) != ESP_OK)
        return;
    if (total_b)
        *total_b = total;
    if (free_b)
        *free_b = (total > used) ? total - used : 0;
}

const char *PlatformName(void) { return "esp-idf"; }

bool PlatformClockIsHosted(void) { return false; }

/* The toolchain stamps the ELF SHA-256 into the image descriptor at build time,
 * so this reads a digest rather than computing one. The raw field is encoded
 * here because esp_app_get_elf_sha256() truncates; see the platform guide. */
int PlatformFirmwareDigest(char *buf, size_t bufLen) {
    static const char hex[] = "0123456789abcdef";
    const esp_app_desc_t *desc = esp_app_get_description();

    if (desc == NULL)
        return -ENOSYS;

    /* Bound against the field itself, not the advertised length, so a wider
     * digest reports -ENOSPC instead of overrunning the caller. */
    size_t len = 2 * sizeof(desc->app_elf_sha256);
    if (bufLen < len + 1)
        return -ENOSPC;

    for (size_t i = 0; i < sizeof(desc->app_elf_sha256); i++) {
        buf[2 * i] = hex[desc->app_elf_sha256[i] >> 4];
        buf[2 * i + 1] = hex[desc->app_elf_sha256[i] & 0x0f];
    }
    buf[len] = '\0';
    return (int)len;
}

/* The SPI flash chip's factory-burned 64-bit id. It is a separate part from the
 * radio, so this value is never broadcast in a beacon frame the way the MAC is.
 * Not every flash chip implements the command; those report absent. */
int PlatformSerialNumber(char *buf, size_t bufLen) {
    uint64_t id = 0;

    if (buf == NULL)
        return -EINVAL;
    if (bufLen < 17)
        return -ENOSPC;
    if (esp_flash_read_unique_chip_id(NULL, &id) != ESP_OK)
        return -ENOSYS;

    int w = snprintf(buf, bufLen, "%08lx%08lx", (unsigned long)(id >> 32),
                     (unsigned long)(id & 0xffffffffu));
    if (w < 0)
        return -EIO;
    return w < (int)bufLen ? w : -ENOSPC;
}
