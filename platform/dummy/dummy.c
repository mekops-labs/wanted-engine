/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "dummy-fs.h"
#include <platform.h>

/* Clock, PRNG, VFS driver and fs calls live in dummy-fs.c; the registry in
 * dummy-registry.c; wapp runtime state in dummy-wapps.c; PlatformNet* in
 * dummy-net.c. */

/* The unit-test platform offers no platform-specific drivers; a test that needs
 * one registers a deliberate fake here. A config naming an absent driver fails
 * with -ENODEV. */
static const vfs_driver_table_t dummy_driver_table[] = {
    {NULL, NULL},
};

const vfs_driver_table_t *PlatformDriverTable(void) {
    return dummy_driver_table;
}

/* Host filesystem writes and WASM loads are out of scope for the dummy, so
 * PlatformRegistryWrite and PlatformRegistryWappLoad stay stubs. Read and
 * Remove are implemented in dummy-registry.c. */
int PlatformRegistryWrite(write_state_t s, const char *ref, const uint8_t *buf,
                          size_t nbytes) {
    (void)s;
    (void)ref;
    (void)buf;
    (void)nbytes;
    return -ENOSYS;
}
int PlatformRegistryWappLoad(const reg_entry_t *entry, wapp_t *w) {
    (void)entry;
    (void)w;
    return -ENOSYS;
}

/* PlatformNet* live in dummy-net.c (controllable in-memory mock). */

void PlatformMemoryStats(size_t *heap_used, size_t *heap_total) {
    if (heap_used)
        *heap_used = 0;
    if (heap_total)
        *heap_total = 0;
}

static platform_ram_t dummyInternal;
static platform_ram_t dummyExternal;

void DummyRamSet(platform_ram_t internal, platform_ram_t external) {
    dummyInternal = internal;
    dummyExternal = external;
}

void PlatformRamStats(platform_ram_t *internal, platform_ram_t *external) {
    *internal = dummyInternal;
    *external = dummyExternal;
}

int PlatformCpuStats(char *out, size_t cap) {
    if (out == NULL || cap == 0)
        return 0;
    int n = snprintf(out, cap, "uptime_us:\t5000000\nIDLE0\t0\t4000000\t1\n");
    return n < 0 ? -EIO : n;
}

void PlatformStorageStats(size_t *free_b, size_t *total_b) {
    if (free_b)
        *free_b = 0;
    if (total_b)
        *total_b = 0;
}

const char *PlatformName(void) { return "dummy"; }

/* PlatformFirmwareDigest lives with the A/B fake in dummy-ota.c: the running
 * image's identity is a property of which slot booted. */

/* A fixed serial, so a test can assert the value reaches a reader unchanged. */
#define DUMMY_SERIAL "dummyserial00001"

int PlatformSerialNumber(char *buf, size_t bufLen) {
    size_t len = sizeof(DUMMY_SERIAL) - 1;

    if (buf == NULL)
        return -EINVAL;
    if (bufLen < len + 1)
        return -ENOSPC;
    memcpy(buf, DUMMY_SERIAL, len + 1);
    return (int)len;
}
