/* SPDX-License-Identifier: Apache-2.0 */

#include "graph-font.h"

#define CP_REPLACEMENT 0xFFFD
#define CP_MAX 0x10FFFF

uint16_t GraphFontGlyph(const graph_font_t *f, uint32_t cp) {
    if (cp > 0xFFFF)
        return f->placeholder;
    /* Printable ASCII leads every font's table. */
    if (cp >= 0x20 && cp < 0x7F && cp - 0x20 < f->count &&
        f->cps[cp - 0x20] == cp)
        return (uint16_t)(cp - 0x20);
    uint32_t lo = 0;
    uint32_t hi = f->count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (f->cps[mid] < cp)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < f->count && f->cps[lo] == cp)
        return (uint16_t)lo;
    return f->placeholder;
}

/* Continuation bytes a lead byte announces, or -1 for an invalid lead. */
static int utf8Extra(uint8_t lead, uint32_t *cp, uint32_t *min) {
    if (lead < 0x80) {
        *cp = lead;
        *min = 0;
        return 0;
    }
    if (lead >= 0xC2 && lead <= 0xDF) {
        *cp = lead & 0x1FU;
        *min = 0x80;
        return 1;
    }
    if (lead >= 0xE0 && lead <= 0xEF) {
        *cp = lead & 0x0FU;
        *min = 0x800;
        return 2;
    }
    if (lead >= 0xF0 && lead <= 0xF4) {
        *cp = lead & 0x07U;
        *min = 0x10000;
        return 3;
    }
    return -1;
}

size_t GraphUtf8Next(const uint8_t *s, size_t n, uint32_t *cp) {
    uint32_t v = 0;
    uint32_t min = 0;
    int extra = utf8Extra(s[0], &v, &min);

    if (extra < 0 || (size_t)extra >= n) {
        *cp = CP_REPLACEMENT;
        return 1;
    }
    for (int i = 1; i <= extra; i++) {
        if ((s[i] & 0xC0U) != 0x80U) {
            *cp = CP_REPLACEMENT;
            return 1;
        }
        v = (v << 6) | (s[i] & 0x3FU);
    }
    if (v < min || v > CP_MAX || (v >= 0xD800 && v <= 0xDFFF)) {
        *cp = CP_REPLACEMENT;
        return 1;
    }
    *cp = v;
    return (size_t)extra + 1;
}

uint32_t GraphTextWidth(const graph_font_t *f, const uint8_t *s, size_t n) {
    uint32_t w = 0;
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        i += GraphUtf8Next(s + i, n - i, &cp);
        w += GraphFontAdvance(f, GraphFontGlyph(f, cp));
    }
    return w;
}
