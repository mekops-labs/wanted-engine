/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* The RAM the WASM runtime takes for each wapp: what its allocator hands to
 * the wapp's own thread between bind and unbind. The linear memory is not
 * here, since the runtime maps it another way. */

/* On the wapp's own thread: count its blocks for slot `id`, and stop. */
void WappRamBind(uint8_t id);
void WappRamUnbind(uint8_t id);

/* The runtime's allocator. A block of any other thread is not counted. */
void *WappRamMalloc(unsigned int size);
void *WappRamRealloc(void *ptr, unsigned int size);
void WappRamFree(void *ptr);

/* Bytes slot `id` holds, or 0 when it is not bound. Any thread may ask. */
size_t WappRamHeld(uint8_t id);
