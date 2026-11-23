/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "graph-format.h"

/* A bitmap font: glyph rows are `rowBytes` bytes, leftmost pixel in the high
 * bit, `height` rows per glyph, in the order of the sorted `cps`. */
typedef struct graph_font_t {
    uint8_t width; /* cell width, the widest advance */
    uint8_t height;
    uint8_t rowBytes;
    uint8_t proportional; /* 1 when `adv` holds a width per glyph */
    uint16_t count;
    uint16_t placeholder; /* index of the glyph drawn for an uncovered point */
    const uint16_t *cps;
    const uint8_t *bits;
    const uint8_t *adv; /* NULL for a monospace font */
} graph_font_t;

extern const graph_font_t graphFonts[GRAPH_FONT_COUNT];

/* Glyph index for a code point, the placeholder when the font lacks it. */
uint16_t GraphFontGlyph(const graph_font_t *f, uint32_t cp);

/* Advance of glyph `idx` in pixels. */
static inline uint8_t GraphFontAdvance(const graph_font_t *f, uint16_t idx) {
    return f->adv != NULL ? f->adv[idx] : f->width;
}

/* The glyph's rows. */
static inline const uint8_t *GraphFontRows(const graph_font_t *f,
                                           uint16_t idx) {
    return f->bits + ((size_t)idx * f->height * f->rowBytes);
}

/* Decode one UTF-8 sequence at `s` of `n` bytes into `*cp`; returns the bytes
 * used. Invalid input yields U+FFFD and consumes one byte. */
size_t GraphUtf8Next(const uint8_t *s, size_t n, uint32_t *cp);

/* Pixel width of `n` bytes of UTF-8 text in font `f`. */
uint32_t GraphTextWidth(const graph_font_t *f, const uint8_t *s, size_t n);
