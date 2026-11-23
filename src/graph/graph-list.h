/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "graph-format.h"

/* What a list may name: image and grid IDs below these counts, and a total
 * size of at most `maxBytes`. */
typedef struct graph_list_limits_t {
    uint32_t maxBytes;
    uint8_t images;
    uint8_t grids;
} graph_list_limits_t;

/* Check a whole display list. 0 when valid, -ENOSPC when longer than
 * `maxBytes`, -EINVAL for anything else the format forbids. */
int GraphListValidate(const uint8_t *list, size_t len,
                      const graph_list_limits_t *lim);

/* A validated list's record count and anti-alias flag. */
uint16_t GraphListCount(const uint8_t *list);
int GraphListAntiAlias(const uint8_t *list);

/* The next record of a validated list: advances `*off` (start it at
 * GRAPH_LIST_HDR) and returns the record's address, or NULL at the end. */
const uint8_t *GraphListNext(const uint8_t *list, size_t len, size_t *off);
