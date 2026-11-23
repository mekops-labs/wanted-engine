/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdint.h>

/* Display list version 1: an 8-byte header, then records. All integers are
 * little-endian. Coordinates are signed Q27.4 (1/16 pixel) layer units. */

#define GRAPH_LIST_MAGIC0 0x47 /* 'G' */
#define GRAPH_LIST_MAGIC1 0x4C /* 'L' */
#define GRAPH_LIST_VERSION 1
#define GRAPH_LIST_HDR 8
#define GRAPH_LIST_FLAG_AA 0x01

#define GRAPH_REC_HDR 4

#define GRAPH_OP_POLYLINE 0x01
#define GRAPH_OP_POLYGON 0x02
#define GRAPH_OP_TRIANGLES 0x03
#define GRAPH_OP_RECT 0x04
#define GRAPH_OP_TEXT 0x05
#define GRAPH_OP_IMAGE 0x06
#define GRAPH_OP_GRID 0x07

#define GRAPH_POLYLINE_MIN_POINTS 2
#define GRAPH_POLYLINE_MAX_POINTS 1024
#define GRAPH_POLYLINE_MAX_WIDTH 8
#define GRAPH_POLYGON_MIN_POINTS 3
#define GRAPH_POLYGON_MAX_POINTS 64
#define GRAPH_TRIANGLES_MAX 1024

#define GRAPH_ALIGN_LEFT 0
#define GRAPH_ALIGN_CENTRE 1
#define GRAPH_ALIGN_RIGHT 2

#define GRAPH_FONT_COUNT 4
#define GRAPH_PALETTE_SIZE 16

#define GRAPH_Q_SHIFT 4
#define GRAPH_Q_ONE (1 << GRAPH_Q_SHIFT)

/* Byte offsets inside a record, counted from its first byte. */
#define GRAPH_POLYLINE_COLOUR 4
#define GRAPH_POLYLINE_WIDTH 6
#define GRAPH_POLYLINE_CLOSED 7
#define GRAPH_POLYLINE_COUNT 8
#define GRAPH_POLYLINE_POINTS 12

#define GRAPH_POLYGON_COLOUR 4
#define GRAPH_POLYGON_COUNT 6
#define GRAPH_POLYGON_POINTS 8

#define GRAPH_RECT_COLOUR 4
#define GRAPH_RECT_RADIUS 6
#define GRAPH_RECT_X 8
#define GRAPH_RECT_Y 12
#define GRAPH_RECT_W 16
#define GRAPH_RECT_H 20
#define GRAPH_RECT_LEN 24

#define GRAPH_TEXT_COLOUR 4
#define GRAPH_TEXT_FONT 6
#define GRAPH_TEXT_ALIGN 7
#define GRAPH_TEXT_X 8
#define GRAPH_TEXT_Y 12
#define GRAPH_TEXT_COUNT 16
#define GRAPH_TEXT_BYTES 20

#define GRAPH_PLACE_ID 4
#define GRAPH_PLACE_X 8
#define GRAPH_PLACE_Y 12
#define GRAPH_PLACE_LEN 16

#define GRAPH_REC_ROUND4(n) (((n) + 3U) & ~3U)

static inline uint16_t GraphRd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t GraphRd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline int32_t GraphRdS32(const uint8_t *p) {
    return (int32_t)GraphRd32(p);
}
