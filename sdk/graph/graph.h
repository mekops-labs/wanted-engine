/* SPDX-License-Identifier: Apache-2.0 */

/* Client library for /dev/graph: builds display lists, formats transform
 * values, and writes node files. Header only, C99, no engine headers.
 *
 * A builder appends records to a caller-owned buffer and refuses what the
 * engine would reject, so a list that ends without error validates. After the
 * first error every call is a no-op and GraphBldEnd returns it. */

#ifndef WANTED_GRAPH_H
#define WANTED_GRAPH_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GRAPH_BLD_MAGIC0 0x47
#define GRAPH_BLD_MAGIC1 0x4C
#define GRAPH_BLD_VERSION 1
#define GRAPH_BLD_HDR 8
#define GRAPH_BLD_AA 0x01

#define GRAPH_BLD_MAX_WIDTH 8
#define GRAPH_BLD_MAX_POLY_POINTS 64
#define GRAPH_BLD_MAX_LINE_POINTS 1024
#define GRAPH_BLD_MAX_TRIANGLES 1024
#define GRAPH_BLD_MAX_FONT 3

#define GRAPH_BLD_LEFT 0
#define GRAPH_BLD_CENTRE 1
#define GRAPH_BLD_RIGHT 2

/* A layer point in 1/16 pixel units. */
#define GRAPH_BLD_Q(px) ((int32_t)((px) * 16))

/* An RGB565 colour from 8-bit channels. */
#define GRAPH_BLD_RGB(r, g, b)                                                 \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

typedef struct graph_pt_t {
    int32_t x;
    int32_t y;
} graph_pt_t;

typedef struct graph_bld_t {
    uint8_t *buf;
    size_t cap;
    size_t len;
    uint16_t count;
    uint8_t images; /* image IDs the grant allows, 0 to images - 1 */
    uint8_t grids;
    int err; /* 0, or a negative errno */
} graph_bld_t;

static inline void graphPut16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void graphPut32(uint8_t *p, uint32_t v) {
    graphPut16(p, v & 0xFFFF);
    graphPut16(p + 2, v >> 16);
}

/* Start a list in `buf` of `cap` bytes. `flags` is 0 or GRAPH_BLD_AA; `images`
 * and `grids` are the counts the grant names. */
static inline void GraphBldBegin(graph_bld_t *b, uint8_t *buf, size_t cap,
                                 unsigned flags, uint8_t images,
                                 uint8_t grids) {
    memset(b, 0, sizeof(*b));
    b->buf = buf;
    b->cap = cap;
    b->images = images;
    b->grids = grids;
    if (cap < GRAPH_BLD_HDR || (flags & ~(unsigned)GRAPH_BLD_AA) != 0) {
        b->err = -EINVAL;
        return;
    }
    memset(buf, 0, GRAPH_BLD_HDR);
    buf[0] = GRAPH_BLD_MAGIC0;
    buf[1] = GRAPH_BLD_MAGIC1;
    buf[2] = GRAPH_BLD_VERSION;
    buf[3] = (uint8_t)flags;
    b->len = GRAPH_BLD_HDR;
}

/* Reserve `n` zeroed bytes for a record and write its header. NULL on error. */
static inline uint8_t *graphBldRecord(graph_bld_t *b, uint8_t op, size_t n) {
    if (b->err != 0)
        return NULL;
    if (n > 0xFFFF || b->count == 0xFFFF) {
        b->err = -EINVAL;
        return NULL;
    }
    if (n > b->cap - b->len) {
        b->err = -ENOSPC;
        return NULL;
    }
    uint8_t *r = b->buf + b->len;
    memset(r, 0, n);
    r[0] = op;
    graphPut16(r + 2, (uint32_t)n);
    b->len += n;
    b->count++;
    return r;
}

static inline void graphBldPoints(uint8_t *dst, const graph_pt_t *pts,
                                  size_t n) {
    for (size_t i = 0; i < n; i++) {
        graphPut32(dst + 8 * i, (uint32_t)pts[i].x);
        graphPut32(dst + 8 * i + 4, (uint32_t)pts[i].y);
    }
}

static inline int GraphBldPolyline(graph_bld_t *b, uint16_t colour, int width,
                                   int closed, const graph_pt_t *pts,
                                   size_t n) {
    if (b->err == 0 &&
        (width < 1 || width > GRAPH_BLD_MAX_WIDTH || n < 2 ||
         n > GRAPH_BLD_MAX_LINE_POINTS || pts == NULL))
        b->err = -EINVAL;
    uint8_t *r = graphBldRecord(b, 0x01, 12 + 8 * n);
    if (r == NULL)
        return b->err;
    graphPut16(r + 4, colour);
    r[6] = (uint8_t)width;
    r[7] = closed ? 1 : 0;
    graphPut16(r + 8, (uint32_t)n);
    graphBldPoints(r + 12, pts, n);
    return 0;
}

/* A convex polygon of 3 to 64 points. */
static inline int GraphBldPolygon(graph_bld_t *b, uint16_t colour,
                                  const graph_pt_t *pts, size_t n) {
    if (b->err == 0 &&
        (n < 3 || n > GRAPH_BLD_MAX_POLY_POINTS || pts == NULL))
        b->err = -EINVAL;
    uint8_t *r = graphBldRecord(b, 0x02, 8 + 8 * n);
    if (r == NULL)
        return b->err;
    graphPut16(r + 4, colour);
    graphPut16(r + 6, (uint32_t)n);
    graphBldPoints(r + 8, pts, n);
    return 0;
}

/* `n` triangles from 3 * n points. */
static inline int GraphBldTriangles(graph_bld_t *b, uint16_t colour,
                                    const graph_pt_t *pts, size_t n) {
    if (b->err == 0 && (n < 1 || n > GRAPH_BLD_MAX_TRIANGLES || pts == NULL))
        b->err = -EINVAL;
    uint8_t *r = graphBldRecord(b, 0x03, 8 + 24 * n);
    if (r == NULL)
        return b->err;
    graphPut16(r + 4, colour);
    graphPut16(r + 6, (uint32_t)n);
    graphBldPoints(r + 8, pts, 3 * n);
    return 0;
}

/* A rectangle with a corner radius in pixels; `w` and `h` are not negative. */
static inline int GraphBldRect(graph_bld_t *b, uint16_t colour, int radius,
                               int32_t x, int32_t y, int32_t w, int32_t h) {
    if (b->err == 0 && (radius < 0 || radius > 255 || w < 0 || h < 0))
        b->err = -EINVAL;
    uint8_t *r = graphBldRecord(b, 0x04, 24);
    if (r == NULL)
        return b->err;
    graphPut16(r + 4, colour);
    r[6] = (uint8_t)radius;
    graphPut32(r + 8, (uint32_t)x);
    graphPut32(r + 12, (uint32_t)y);
    graphPut32(r + 16, (uint32_t)w);
    graphPut32(r + 20, (uint32_t)h);
    return 0;
}

/* UTF-8 text of `n` bytes; (x, y) is the top of the run at the align point. */
static inline int GraphBldText(graph_bld_t *b, uint16_t colour, int font,
                               int align, int32_t x, int32_t y, const char *s,
                               size_t n) {
    if (b->err == 0 && (font < 0 || font > GRAPH_BLD_MAX_FONT || align < 0 ||
                        align > GRAPH_BLD_RIGHT || n > 0xFFFF ||
                        (s == NULL && n > 0)))
        b->err = -EINVAL;
    size_t body = (n + 3U) & ~(size_t)3U;
    uint8_t *r = graphBldRecord(b, 0x05, 20 + body);
    if (r == NULL)
        return b->err;
    graphPut16(r + 4, colour);
    r[6] = (uint8_t)font;
    r[7] = (uint8_t)align;
    graphPut32(r + 8, (uint32_t)x);
    graphPut32(r + 12, (uint32_t)y);
    graphPut16(r + 16, (uint32_t)n);
    if (n > 0)
        memcpy(r + 20, s, n);
    return 0;
}

static inline int graphBldPlace(graph_bld_t *b, uint8_t op, int id, int count,
                                int32_t x, int32_t y) {
    if (b->err == 0 && (id < 0 || id >= count))
        b->err = -EINVAL;
    uint8_t *r = graphBldRecord(b, op, 16);
    if (r == NULL)
        return b->err;
    r[4] = (uint8_t)id;
    graphPut32(r + 8, (uint32_t)x);
    graphPut32(r + 12, (uint32_t)y);
    return 0;
}

static inline int GraphBldImage(graph_bld_t *b, int id, int32_t x, int32_t y) {
    return graphBldPlace(b, 0x06, id, b->images, x, y);
}

static inline int GraphBldGrid(graph_bld_t *b, int id, int32_t x, int32_t y) {
    return graphBldPlace(b, 0x07, id, b->grids, x, y);
}

/* Finish the list: its length, or a negative errno from the first failure. */
static inline long GraphBldEnd(graph_bld_t *b) {
    if (b->err != 0)
        return b->err;
    graphPut16(b->buf + 4, b->count);
    return (long)b->len;
}

/* One 4-byte grid cell: code point, then foreground and background palette
 * indices, inverse, and underline. */
#define GRAPH_BLD_CELL_INVERSE 0x100U
#define GRAPH_BLD_CELL_UNDERLINE 0x200U

static inline void GraphBldCell(uint8_t *out, uint16_t cp, unsigned fg,
                                unsigned bg, unsigned flags) {
    graphPut16(out, cp);
    graphPut16(out + 2, (fg & 0xF) | ((bg & 0xF) << 4) |
                            (flags & (GRAPH_BLD_CELL_INVERSE |
                                      GRAPH_BLD_CELL_UNDERLINE)));
}

#endif
