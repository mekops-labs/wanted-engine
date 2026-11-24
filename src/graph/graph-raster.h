/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "graph-font.h"

/* Layer-pixel to screen-pixel map: x' = a x + c y + e, y' = b x + d y + f. */
typedef struct graph_mat_t {
    float a, b, c, d, e, f;
} graph_mat_t;

/* One image: `pix` is NULL until the image has a size. */
typedef struct graph_img_t {
    const uint16_t *pix;
    uint16_t w;
    uint16_t h;
} graph_img_t;

/* One text grid: `cols` is 0 until the grid has a size. `cells` holds 4-byte
 * little-endian cells and `palette` 16 colours. */
typedef struct graph_gridv_t {
    const uint8_t *cells;
    const uint16_t *glyphs; /* the glyph index of each cell, or NULL */
    const uint16_t *palette;
    uint16_t cols;
    uint16_t rows;
    uint8_t font;
} graph_gridv_t;

typedef struct graph_res_t {
    const graph_img_t *images;
    const graph_gridv_t *grids;
} graph_res_t;

/* The rows being rendered: row `y0 + i` starts at `px + i * width`. `acc` is
 * `width` entries of scratch for anti-aliased edges. */
typedef struct graph_strip_t {
    uint16_t *px;
    uint16_t width;
    int y0;
    int y1;
    uint16_t *acc;
} graph_strip_t;

/* How one layer draws: its map, its clip rectangle in screen pixels
 * (`cx1`, `cy1` exclusive), opacity in 0 to 32, and the anti-alias choice. */
typedef struct graph_paint_t {
    graph_mat_t m;
    int cx0, cy0, cx1, cy1;
    uint8_t alpha;
    bool aa;
} graph_paint_t;

/* Opacity percent to the 0 to 32 blend scale. */
uint8_t GraphAlpha32(uint8_t percent);

/* Green in the high half and red and blue in the low half, so one multiply
 * blends all three channels. */
#define GRAPH_BLEND_MASK 0x07E0F81FU

/* Blend `src` over `dst` at `a` of 32. */
static inline uint16_t GraphBlend(uint16_t dst, uint16_t src, uint32_t a) {
    uint32_t d = ((uint32_t)dst | ((uint32_t)dst << 16)) & GRAPH_BLEND_MASK;
    uint32_t s = ((uint32_t)src | ((uint32_t)src << 16)) & GRAPH_BLEND_MASK;
    uint32_t r = (((s - d) * a >> 5) + d) & GRAPH_BLEND_MASK;
    return (uint16_t)(r | (r >> 16));
}

/* Fill every row of the strip with `colour`. */
void GraphRasterClear(const graph_strip_t *s, uint16_t colour);

/* Draw a validated list into the strip. */
void GraphRasterList(const graph_strip_t *s, const graph_paint_t *p,
                     const graph_res_t *res, const uint8_t *list, size_t len);

/* The screen rectangle a validated list can touch under `p`, inside its clip
 * rectangle. False when it touches nothing. `x1` and `y1` are exclusive. */
bool GraphRasterBounds(const graph_paint_t *p, const graph_res_t *res,
                       const uint8_t *list, size_t len, int *x0, int *y0,
                       int *x1, int *y1);

/* The screen rows of an anchored record (image or grid) when the layer
 * draws `h` rows of it starting `yOff` rows below its anchor, inside the clip
 * rectangle. False when none. `y1` is exclusive. */
bool GraphRasterPlaceRows(const graph_paint_t *p, const uint8_t *rec, int yOff,
                          int h, int *y0, int *y1);

/* The rows one record of a layer touches, found once for a frame. `off4` is
 * the record's offset in the list divided by 4. */
typedef struct graph_bin_t {
    uint16_t off4;
    int16_t y0;
    int16_t y1;
} graph_bin_t;

/* Bin every record of a validated list that can draw inside the clip
 * rectangle, in list order. Returns how many of `cap` it filled. */
size_t GraphRasterBin(const graph_paint_t *p, const graph_res_t *res,
                      const uint8_t *list, size_t len, graph_bin_t *bins,
                      size_t cap);

/* Draw the binned records that touch the strip. */
void GraphRasterBinned(const graph_strip_t *s, const graph_paint_t *p,
                       const graph_res_t *res, const uint8_t *list,
                       const graph_bin_t *bins, size_t n);

/* True when drawing the record covers every pixel of rows [y0, y1) across
 * `width` pixels with no blending: an image that fills them, in a layer of full
 * opacity whose clip rectangle holds them. */
bool GraphRasterCovers(const graph_paint_t *p, const graph_res_t *res,
                       const uint8_t *rec, int width, int y0, int y1);
