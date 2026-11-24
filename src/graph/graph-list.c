/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>

#include "graph-list.h"

/* Coordinate pairs a record carries from `first` for `n` points fit exactly
 * when the record length is `first + 8 * n`. */
#define POINT_BYTES 8U

static bool zeroBytes(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

static bool checkPolyline(const uint8_t *r, uint32_t len) {
    if (len < GRAPH_POLYLINE_POINTS)
        return false;
    uint8_t width = r[GRAPH_POLYLINE_WIDTH];
    uint8_t closed = r[GRAPH_POLYLINE_CLOSED];
    uint16_t n = GraphRd16(r + GRAPH_POLYLINE_COUNT);

    if (width < 1 || width > GRAPH_POLYLINE_MAX_WIDTH || closed > 1 ||
        n < GRAPH_POLYLINE_MIN_POINTS || n > GRAPH_POLYLINE_MAX_POINTS)
        return false;
    if (!zeroBytes(r + GRAPH_POLYLINE_COUNT + 2, 2))
        return false;
    return len == GRAPH_POLYLINE_POINTS + POINT_BYTES * n;
}

static bool checkPolygon(const uint8_t *r, uint32_t len) {
    if (len < GRAPH_POLYGON_POINTS)
        return false;
    uint16_t n = GraphRd16(r + GRAPH_POLYGON_COUNT);

    if (n < GRAPH_POLYGON_MIN_POINTS || n > GRAPH_POLYGON_MAX_POINTS)
        return false;
    return len == GRAPH_POLYGON_POINTS + POINT_BYTES * n;
}

static bool checkTriangles(const uint8_t *r, uint32_t len) {
    if (len < GRAPH_POLYGON_POINTS)
        return false;
    uint16_t n = GraphRd16(r + GRAPH_POLYGON_COUNT);

    if (n < 1 || n > GRAPH_TRIANGLES_MAX)
        return false;
    return len == GRAPH_POLYGON_POINTS + 3 * POINT_BYTES * n;
}

static bool checkRect(const uint8_t *r, uint32_t len) {
    if (len != GRAPH_RECT_LEN || r[GRAPH_RECT_RADIUS + 1] != 0)
        return false;
    return GraphRdS32(r + GRAPH_RECT_W) >= 0 &&
           GraphRdS32(r + GRAPH_RECT_H) >= 0;
}

static bool checkText(const uint8_t *r, uint32_t len) {
    uint16_t n;

    if (len < GRAPH_TEXT_BYTES || r[GRAPH_TEXT_FONT] >= GRAPH_FONT_COUNT ||
        r[GRAPH_TEXT_ALIGN] > GRAPH_ALIGN_RIGHT)
        return false;
    n = GraphRd16(r + GRAPH_TEXT_COUNT);
    if (!zeroBytes(r + GRAPH_TEXT_COUNT + 2, 2))
        return false;
    if (len != GRAPH_TEXT_BYTES + GRAPH_REC_ROUND4((uint32_t)n))
        return false;
    return zeroBytes(r + GRAPH_TEXT_BYTES + n, len - GRAPH_TEXT_BYTES - n);
}

static bool checkPlace(const uint8_t *r, uint32_t len, uint8_t count) {
    return len == GRAPH_PLACE_LEN && r[GRAPH_PLACE_ID] < count &&
           zeroBytes(r + GRAPH_PLACE_ID + 1, 3);
}

static bool checkRecord(const uint8_t *r, uint32_t len,
                        const graph_list_limits_t *lim) {
    switch (r[0]) {
    case GRAPH_OP_POLYLINE:
        return checkPolyline(r, len);
    case GRAPH_OP_POLYGON:
        return checkPolygon(r, len);
    case GRAPH_OP_TRIANGLES:
        return checkTriangles(r, len);
    case GRAPH_OP_RECT:
        return checkRect(r, len);
    case GRAPH_OP_TEXT:
        return checkText(r, len);
    case GRAPH_OP_IMAGE:
        return checkPlace(r, len, lim->images);
    case GRAPH_OP_GRID:
        return checkPlace(r, len, lim->grids);
    default:
        return false;
    }
}

int GraphListValidate(const uint8_t *list, size_t len,
                      const graph_list_limits_t *lim) {
    if (list == NULL || lim == NULL)
        return -EINVAL;
    if (len > lim->maxBytes)
        return -ENOSPC;
    if (len < GRAPH_LIST_HDR || list[0] != GRAPH_LIST_MAGIC0 ||
        list[1] != GRAPH_LIST_MAGIC1 || list[2] != GRAPH_LIST_VERSION ||
        (list[3] & ~GRAPH_LIST_FLAG_AA) != 0 || !zeroBytes(list + 6, 2))
        return -EINVAL;

    uint16_t count = GraphRd16(list + 4);
    size_t off = GRAPH_LIST_HDR;

    for (uint16_t i = 0; i < count; i++) {
        if (len - off < GRAPH_REC_HDR)
            return -EINVAL;
        const uint8_t *r = list + off;
        uint32_t rlen = GraphRd16(r + 2);
        if (r[1] != 0 || rlen < GRAPH_REC_HDR || (rlen & 3U) != 0 ||
            rlen > len - off || !checkRecord(r, rlen, lim))
            return -EINVAL;
        off += rlen;
    }
    return off == len ? 0 : -EINVAL;
}

uint16_t GraphListCount(const uint8_t *list) { return GraphRd16(list + 4); }

int GraphListAntiAlias(const uint8_t *list) {
    return (list[3] & GRAPH_LIST_FLAG_AA) != 0;
}

const uint8_t *GraphListNext(const uint8_t *list, size_t len, size_t *off) {
    if (*off + GRAPH_REC_HDR > len)
        return NULL;
    const uint8_t *r = list + *off;
    *off += GraphRd16(r + 2);
    return r;
}
