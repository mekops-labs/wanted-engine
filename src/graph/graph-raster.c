/* SPDX-License-Identifier: Apache-2.0 */

#include <math.h>
#include <string.h>

#include "graph-format.h"
#include "graph-list.h"
#include "graph-raster.h"

#define Q_TO_PX (1.0f / GRAPH_Q_ONE)
#define COORD_LIMIT 1.0e7f
#define AA_SAMPLES 4
#define AA_UNIT 64.0F /* 256 over AA_SAMPLES */
#define ALPHA_FULL 32
#define MAX_POLY 96
#define HALF_MASK 0x7BEFU /* each channel without its low bit */
#define ARC_SEGS_MAX 8
#define JOIN_POINTS 8

uint8_t GraphAlpha32(uint8_t percent) {
    if (percent >= 100)
        return ALPHA_FULL;
    return (uint8_t)((percent * ALPHA_FULL + 50) / 100);
}

/* ── Small float helpers: no libm ────────────────────────────────────────── */

static float clampf(float v) {
    if (v > COORD_LIMIT)
        return COORD_LIMIT;
    if (v < -COORD_LIMIT)
        return -COORD_LIMIT;
    return v;
}

static int floorInt(float v) {
    int i = (int)v;
    return (float)i > v ? i - 1 : i;
}

static int ceilInt(float v) {
    int i = (int)v;
    return (float)i < v ? i + 1 : i;
}

static int maxi(int a, int b) { return a > b ? a : b; }
static int mini(int a, int b) { return a < b ? a : b; }

static void mapPoint(const graph_mat_t *m, float x, float y, float *ox,
                     float *oy) {
    *ox = clampf((m->a * x) + (m->c * y) + m->e);
    *oy = clampf((m->b * x) + (m->d * y) + m->f);
}

/* ── Pixels ──────────────────────────────────────────────────────────────── */

static uint16_t *rowPtr(const graph_strip_t *s, int y) {
    return s->px + ((size_t)(y - s->y0) * s->width);
}

void GraphRasterClear(const graph_strip_t *s, uint16_t colour) {
    size_t n = (size_t)(s->y1 - s->y0) * s->width;
    if ((colour & 0xFF) == (colour >> 8)) {
        memset(s->px, colour & 0xFF, n * sizeof(uint16_t));
        return;
    }
    for (size_t i = 0; i < n; i++)
        s->px[i] = colour;
}

/* Rows of the strip the paint may touch. */
static int rowLo(const graph_strip_t *s, const graph_paint_t *p) {
    return maxi(s->y0, p->cy0);
}

static int rowHi(const graph_strip_t *s, const graph_paint_t *p) {
    return mini(s->y1, p->cy1);
}

static void fillSpan(const graph_strip_t *s, const graph_paint_t *p, int y,
                     int x0, int x1, uint16_t colour) {
    x0 = maxi(x0, p->cx0);
    x1 = mini(x1, p->cx1);
    if (x0 >= x1)
        return;
    uint16_t *row = rowPtr(s, y);
    if (p->alpha >= ALPHA_FULL) {
        for (int x = x0; x < x1; x++)
            row[x] = colour;
    } else if (p->alpha == ALPHA_FULL / 2) {
        /* Half and half: the mean of the two, without a multiply. */
        const uint32_t half = (uint32_t)(colour >> 1) & HALF_MASK;
        for (int x = x0; x < x1; x++)
            row[x] = (uint16_t)(((row[x] >> 1) & HALF_MASK) + half);
    } else {
        const uint32_t a = p->alpha;
        const uint32_t src =
            ((uint32_t)colour | ((uint32_t)colour << 16)) & GRAPH_BLEND_MASK;
        for (int x = x0; x < x1; x++) {
            uint32_t d = ((uint32_t)row[x] | ((uint32_t)row[x] << 16)) &
                         GRAPH_BLEND_MASK;
            uint32_t r = (((src - d) * a >> 5) + d) & GRAPH_BLEND_MASK;
            row[x] = (uint16_t)(r | (r >> 16));
        }
    }
}

static void putPixel(const graph_strip_t *s, const graph_paint_t *p, int x,
                     int y, uint16_t colour) {
    uint16_t *px = rowPtr(s, y) + x;
    *px = p->alpha >= ALPHA_FULL ? colour : GraphBlend(*px, colour, p->alpha);
}

/* ── Convex polygons ─────────────────────────────────────────────────────── */

/* One polygon edge, oriented downwards, with its slope. */
typedef struct edge_t {
    float y0, y1, x0, dxdy;
} edge_t;

static int buildEdges(const float *xy, int n, edge_t *e) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        int j = i + 1 == n ? 0 : i + 1;
        float ya = xy[(2 * (size_t)i) + 1];
        float yb = xy[(2 * (size_t)j) + 1];
        if (ya == yb)
            continue;
        if (ya < yb)
            e[m++] =
                (edge_t){ya, yb, xy[2 * (size_t)i],
                         (xy[2 * (size_t)j] - xy[2 * (size_t)i]) / (yb - ya)};
        else
            e[m++] =
                (edge_t){yb, ya, xy[2 * (size_t)j],
                         (xy[2 * (size_t)i] - xy[2 * (size_t)j]) / (ya - yb)};
    }
    return m;
}

/* The span a convex polygon covers on the line y = `yc`. False when none. */
static bool spanAt(const edge_t *e, int m, float yc, float *lo, float *hi) {
    bool any = false;
    float l = 0.0F;
    float h = 0.0F;
    for (int i = 0; i < m; i++) {
        if (!(e[i].y0 <= yc && yc < e[i].y1))
            continue;
        float x = e[i].x0 + ((yc - e[i].y0) * e[i].dxdy);
        if (!any) {
            l = h = x;
            any = true;
        } else {
            if (x < l)
                l = x;
            if (x > h)
                h = x;
        }
    }
    *lo = l;
    *hi = h;
    return any;
}

static void fillPolyPlain(const graph_strip_t *s, const graph_paint_t *p,
                          const edge_t *e, int m, int ya, int yb,
                          uint16_t colour) {
    for (int y = ya; y < yb; y++) {
        float lo;
        float hi;
        if (!spanAt(e, m, (float)y + 0.5F, &lo, &hi))
            continue;
        fillSpan(s, p, y, ceilInt(lo - 0.5F), ceilInt(hi - 0.5F), colour);
    }
}

static void fillPolyAa(const graph_strip_t *s, const graph_paint_t *p,
                       const edge_t *e, int m, int ya, int yb,
                       uint16_t colour) {
    for (int y = ya; y < yb; y++) {
        int minX = p->cx1;
        int maxX = p->cx0;
        for (int k = 0; k < AA_SAMPLES; k++) {
            float lo;
            float hi;
            float yc = (float)y + (((float)k + 0.5F) / AA_SAMPLES);
            if (!spanAt(e, m, yc, &lo, &hi))
                continue;
            if (lo < (float)p->cx0)
                lo = (float)p->cx0;
            if (hi > (float)p->cx1)
                hi = (float)p->cx1;
            if (lo >= hi)
                continue;
            int xa = floorInt(lo);
            int xb = ceilInt(hi);
            minX = mini(minX, xa);
            maxX = maxi(maxX, xb);
            for (int x = xa; x < xb; x++) {
                float l = lo > (float)x ? lo : (float)x;
                float h = hi < (float)(x + 1) ? hi : (float)(x + 1);
                s->acc[x] = (uint16_t)(s->acc[x] + (int)((h - l) * AA_UNIT));
            }
        }
        if (minX >= maxX)
            continue;
        uint16_t *row = rowPtr(s, y);
        for (int x = minX; x < maxX; x++) {
            uint32_t cov = s->acc[x] > 255 ? 255U : s->acc[x];
            s->acc[x] = 0;
            uint32_t a = (cov * p->alpha + 127) / 255;
            if (a >= ALPHA_FULL)
                row[x] = colour;
            else if (a > 0)
                row[x] = GraphBlend(row[x], colour, a);
        }
    }
}

/* Fill a convex polygon of `n` screen points, `xy` pairs. */
static void fillPoly(const graph_strip_t *s, const graph_paint_t *p,
                     const float *xy, int n, uint16_t colour) {
    if (n < 3 || p->alpha == 0)
        return;
    float minY = xy[1];
    float maxY = xy[1];
    float minX = xy[0];
    float maxX = xy[0];
    for (int i = 1; i < n; i++) {
        float x = xy[2 * (size_t)i];
        float y = xy[(2 * (size_t)i) + 1];
        minY = y < minY ? y : minY;
        maxY = y > maxY ? y : maxY;
        minX = x < minX ? x : minX;
        maxX = x > maxX ? x : maxX;
    }
    if (maxX < (float)p->cx0 || minX > (float)p->cx1)
        return;
    int ya = maxi(floorInt(minY), rowLo(s, p));
    int yb = mini(ceilInt(maxY), rowHi(s, p));
    if (ya >= yb)
        return;
    edge_t edges[MAX_POLY];
    int m = buildEdges(xy, n, edges);
    if (p->aa)
        fillPolyAa(s, p, edges, m, ya, yb, colour);
    else
        fillPolyPlain(s, p, edges, m, ya, yb, colour);
}

/* ── Records ─────────────────────────────────────────────────────────────── */

static void loadPoints(const graph_paint_t *p, const uint8_t *src, int n,
                       float *xy) {
    for (int i = 0; i < n; i++) {
        float x = (float)GraphRdS32(src + (8 * (size_t)i)) * Q_TO_PX;
        float y = (float)GraphRdS32(src + (8 * (size_t)i) + 4) * Q_TO_PX;
        mapPoint(&p->m, x, y, &xy[2 * (size_t)i], &xy[(2 * (size_t)i) + 1]);
    }
}

static void drawPolygon(const graph_strip_t *s, const graph_paint_t *p,
                        const uint8_t *r) {
    float xy[2 * GRAPH_POLYGON_MAX_POINTS];
    int n = GraphRd16(r + GRAPH_POLYGON_COUNT);
    loadPoints(p, r + GRAPH_POLYGON_POINTS, n, xy);
    fillPoly(s, p, xy, n, GraphRd16(r + GRAPH_POLYGON_COLOUR));
}

static void drawTriangles(const graph_strip_t *s, const graph_paint_t *p,
                          const uint8_t *r) {
    float xy[6];
    int n = GraphRd16(r + GRAPH_POLYGON_COUNT);
    uint16_t colour = GraphRd16(r + GRAPH_POLYGON_COLOUR);
    for (int t = 0; t < n; t++) {
        loadPoints(p, r + GRAPH_POLYGON_POINTS + (24 * (size_t)t), 3, xy);
        fillPoly(s, p, xy, 3, colour);
    }
}

/* A cap or joint for a wide line: a regular polygon of radius `hw`. */
static void fillJoint(const graph_strip_t *s, const graph_paint_t *p, float cx,
                      float cy, float hw, uint16_t colour) {
    static const float ring[JOIN_POINTS][2] = {
        {1.0F, 0.0F},        {0.7071F, 0.7071F}, {0.0F, 1.0F},
        {-0.7071F, 0.7071F}, {-1.0F, 0.0F},      {-0.7071F, -0.7071F},
        {0.0F, -1.0F},       {0.7071F, -0.7071F}};
    float xy[2 * JOIN_POINTS];
    for (int i = 0; i < JOIN_POINTS; i++) {
        xy[2 * (size_t)i] = cx + ring[i][0] * hw;
        xy[(2 * (size_t)i) + 1] = cy + ring[i][1] * hw;
    }
    fillPoly(s, p, xy, JOIN_POINTS, colour);
}

#define FIX_SHIFT 16
#define FIX_ONE (1 << FIX_SHIFT)
#define FIX_RANGE 16000.0f

/* A one-pixel line without anti-aliasing: one pixel for each row, or for each
 * column when it is flatter than steep, at the centre of that row or column.
 * Positions step in 16.16 fixed point while the line stays within +-16,000
 * pixels. */
static void drawThin(const graph_strip_t *s, const graph_paint_t *p,
                     const float *a, const float *b, uint16_t colour) {
    float dx = b[0] - a[0];
    float dy = b[1] - a[1];
    const bool steep = fabsf(dy) >= fabsf(dx);
    /* Major axis: 0 is x, 1 is y. */
    const int m = steep ? 1 : 0;
    const int n = 1 - m;
    float lo = a[m] < b[m] ? a[m] : b[m];
    float hi = a[m] < b[m] ? b[m] : a[m];
    float slope = (b[m] != a[m]) ? (b[n] - a[n]) / (b[m] - a[m]) : 0.0F;
    int m0 = maxi(ceilInt(lo - 0.5F), steep ? rowLo(s, p) : p->cx0);
    int m1 = mini(ceilInt(hi - 0.5F), steep ? rowHi(s, p) : p->cx1);
    if (m0 >= m1)
        return;
    float minor0 = a[n] + (((float)m0 + 0.5F - a[m]) * slope);
    float minor1 = a[n] + (((float)m1 + 0.5F - a[m]) * slope);
    bool opaque = p->alpha >= ALPHA_FULL;
    if (fabsf(minor0) < FIX_RANGE && fabsf(minor1) < FIX_RANGE) {
        float scaled = minor0 * FIX_ONE;
        int pos = (int)scaled;
        int step = (int)(slope * FIX_ONE);
        if ((float)pos > scaled)
            pos -= 1;
        if (steep && opaque) {
            uint16_t *row = rowPtr(s, m0);
            for (int i = m0; i < m1; i++, pos += step, row += s->width) {
                int q = pos >> FIX_SHIFT;
                if (q >= p->cx0 && q < p->cx1)
                    row[q] = colour;
            }
            return;
        }
        for (int i = m0; i < m1; i++, pos += step) {
            int q = pos >> FIX_SHIFT;
            int x = steep ? q : i;
            int y = steep ? i : q;
            if (x < p->cx0 || x >= p->cx1 || y < rowLo(s, p) ||
                y >= rowHi(s, p))
                continue;
            uint16_t *px = rowPtr(s, y) + x;
            *px = opaque ? colour : GraphBlend(*px, colour, p->alpha);
        }
        return;
    }
    for (int i = m0; i < m1; i++) {
        int q = floorInt(a[n] + (((float)i + 0.5F - a[m]) * slope));
        int x = steep ? q : i;
        int y = steep ? i : q;
        if (x >= p->cx0 && x < p->cx1 && y >= rowLo(s, p) && y < rowHi(s, p))
            putPixel(s, p, x, y, colour);
    }
}

/* One segment as a quad `width` pixels wide, in screen pixels. */
static void drawSegment(const graph_strip_t *s, const graph_paint_t *p,
                        const float *a, const float *b, float hw,
                        uint16_t colour) {
    if (hw <= 0.5F && !p->aa) {
        drawThin(s, p, a, b, colour);
        return;
    }
    float dx = b[0] - a[0];
    float dy = b[1] - a[1];
    float len = sqrtf((dx * dx) + (dy * dy));
    if (len < 1.0e-3F)
        return;
    float nx = -dy / len * hw;
    float ny = dx / len * hw;
    const float xy[8] = {a[0] + nx, a[1] + ny, b[0] + nx, b[1] + ny,
                         b[0] - nx, b[1] - ny, a[0] - nx, a[1] - ny};
    fillPoly(s, p, xy, 4, colour);
}

static void drawPolyline(const graph_strip_t *s, const graph_paint_t *p,
                         const uint8_t *r) {
    uint16_t colour = GraphRd16(r + GRAPH_POLYLINE_COLOUR);
    int width = r[GRAPH_POLYLINE_WIDTH];
    bool closed = r[GRAPH_POLYLINE_CLOSED] != 0;
    int n = GraphRd16(r + GRAPH_POLYLINE_COUNT);
    const uint8_t *pts = r + GRAPH_POLYLINE_POINTS;
    float hw = (float)width * 0.5F;
    float prev[2] = {0.0F, 0.0F};
    float first[2] = {0.0F, 0.0F};
    float cur[2] = {0.0F, 0.0F};

    for (int i = 0; i < n; i++) {
        float x = (float)GraphRdS32(pts + (8 * (size_t)i)) * Q_TO_PX;
        float y = (float)GraphRdS32(pts + (8 * (size_t)i) + 4) * Q_TO_PX;
        mapPoint(&p->m, x, y, &cur[0], &cur[1]);
        if (i == 0) {
            first[0] = cur[0];
            first[1] = cur[1];
        } else {
            drawSegment(s, p, prev, cur, hw, colour);
        }
        if (width >= 3)
            fillJoint(s, p, cur[0], cur[1], hw, colour);
        prev[0] = cur[0];
        prev[1] = cur[1];
    }
    if (closed)
        drawSegment(s, p, prev, first, hw, colour);
}

/* Quarter-circle steps of 11.25 degrees: cosine, and sine as the reverse. */
static const float arcCos[ARC_SEGS_MAX + 1] = {
    1.0F, 0.9808F, 0.9239F, 0.8315F, 0.7071F, 0.5556F, 0.3827F, 0.1951F, 0.0F};

/* The rectangle as a polygon, clockwise on screen; corners get arcs of radius
 * `rad` pixels in `segs` steps (2, 4 or 8). */
static int rectPoints(float *xy, const graph_mat_t *m, float x, float y,
                      float w, float h, float rad, int segs) {
    const float cx[4] = {x + w - rad, x + w - rad, x + rad, x + rad};
    const float cy[4] = {y + rad, y + h - rad, y + h - rad, y + rad};
    int n = 0;

    for (int c = 0; c < 4; c++) {
        for (int k = 0; k <= segs; k++) {
            int step = k * (ARC_SEGS_MAX / segs);
            float cs = arcCos[step];
            float sn = arcCos[ARC_SEGS_MAX - step];
            float dx;
            float dy;
            switch (c) {
            case 0:
                dx = sn;
                dy = -cs;
                break;
            case 1:
                dx = cs;
                dy = sn;
                break;
            case 2:
                dx = -sn;
                dy = cs;
                break;
            default:
                dx = -cs;
                dy = -sn;
                break;
            }
            mapPoint(m, cx[c] + (dx * rad), cy[c] + (dy * rad),
                     &xy[2 * (size_t)n], &xy[(2 * (size_t)n) + 1]);
            n++;
        }
    }
    return n;
}

static void drawRect(const graph_strip_t *s, const graph_paint_t *p,
                     const uint8_t *r) {
    float x = (float)GraphRdS32(r + GRAPH_RECT_X) * Q_TO_PX;
    float y = (float)GraphRdS32(r + GRAPH_RECT_Y) * Q_TO_PX;
    float w = (float)GraphRdS32(r + GRAPH_RECT_W) * Q_TO_PX;
    float h = (float)GraphRdS32(r + GRAPH_RECT_H) * Q_TO_PX;
    float rad = (float)r[GRAPH_RECT_RADIUS];
    uint16_t colour = GraphRd16(r + GRAPH_RECT_COLOUR);
    float xy[2 * 4 * (ARC_SEGS_MAX + 1)];

    if (w <= 0.0F || h <= 0.0F)
        return;
    if (rad > w * 0.5F)
        rad = w * 0.5F;
    if (rad > h * 0.5F)
        rad = h * 0.5F;
    if (rad < 0.5F && p->m.b == 0.0F && p->m.c == 0.0F && !p->aa) {
        float xa = (p->m.a * x) + p->m.e;
        float xb = (p->m.a * (x + w)) + p->m.e;
        float ya = (p->m.d * y) + p->m.f;
        float yb = (p->m.d * (y + h)) + p->m.f;
        if (xa > xb) {
            float t = xa;
            xa = xb;
            xb = t;
        }
        if (ya > yb) {
            float t = ya;
            ya = yb;
            yb = t;
        }
        int r0 = maxi(ceilInt(ya - 0.5F), rowLo(s, p));
        int r1 = mini(ceilInt(yb - 0.5F), rowHi(s, p));
        int c0 = ceilInt(xa - 0.5F);
        int c1 = ceilInt(xb - 0.5F);
        for (int row = r0; row < r1; row++)
            fillSpan(s, p, row, c0, c1, colour);
        return;
    }
    if (rad < 0.5F) {
        const float corner[8] = {x, y, x + w, y, x + w, y + h, x, y + h};
        for (int i = 0; i < 4; i++)
            mapPoint(&p->m, corner[2 * (size_t)i], corner[(2 * (size_t)i) + 1],
                     &xy[2 * (size_t)i], &xy[(2 * (size_t)i) + 1]);
        fillPoly(s, p, xy, 4, colour);
        return;
    }
    int segs = 2;
    float sr = rad * sqrtf((p->m.a * p->m.a) + (p->m.b * p->m.b));
    if (sr > 3.0F)
        segs = 4;
    if (sr > 10.0F)
        segs = 8;
    int n = rectPoints(xy, &p->m, x, y, w, h, rad, segs);
    fillPoly(s, p, xy, n, colour);
}

/* Anchored items are placed at the rounded screen position of their point. */
static void anchor(const graph_paint_t *p, const uint8_t *r, int xOff, int yOff,
                   int *ix, int *iy) {
    float x = (float)GraphRdS32(r + xOff) * Q_TO_PX;
    float y = (float)GraphRdS32(r + yOff) * Q_TO_PX;
    float sx;
    float sy;
    mapPoint(&p->m, x, y, &sx, &sy);
    *ix = floorInt(sx + 0.5F);
    *iy = floorInt(sy + 0.5F);
}

/* One glyph with its top-left at (gx, gy); `cols` columns are drawn. When
 * `bg` is not negative the cell background fills first. */
static void drawGlyph(const graph_strip_t *s, const graph_paint_t *p,
                      const graph_font_t *f, uint16_t idx, int gx, int gy,
                      int cols, uint16_t fg, int bg, bool underline) {
    int ya = maxi(gy, rowLo(s, p));
    int yb = mini(gy + f->height, rowHi(s, p));
    int xa = maxi(gx, p->cx0);
    int xb = mini(gx + cols, p->cx1);
    if (ya >= yb || xa >= xb)
        return;
    const uint8_t *rows = GraphFontRows(f, idx);
    const bool opaque = p->alpha >= ALPHA_FULL;
    if (opaque && bg >= 0 && f->rowBytes == 1 && xa == gx && xb == gx + cols) {
        /* A whole cell on screen: two colours, one lookup for each pixel. */
        const uint16_t pick[2] = {(uint16_t)bg, fg};
        for (int y = ya; y < yb; y++) {
            uint16_t *dst = rowPtr(s, y) + gx;
            uint32_t bits = rows[y - gy];
            if (underline && y == gy + f->height - 1)
                bits = 0xFF;
            for (int c = 0; c < cols; c++, bits <<= 1)
                dst[c] = pick[(bits >> 7) & 1];
        }
        return;
    }
    if (opaque && bg < 0 && !underline && f->rowBytes == 1) {
        /* Glyph over the picture: write the lit pixels only. */
        for (int y = ya; y < yb; y++) {
            uint32_t bits = rows[y - gy];
            if (bits == 0)
                continue;
            uint16_t *row = rowPtr(s, y);
            bits = (bits << (xa - gx)) & 0xFFU;
            for (int x = xa; x < xb && bits != 0; x++, bits <<= 1) {
                if ((bits & 0x80U) != 0)
                    row[x] = fg;
            }
        }
        return;
    }
    for (int y = ya; y < yb; y++) {
        const uint8_t *bits = rows + ((size_t)(y - gy) * f->rowBytes);
        uint16_t *row = rowPtr(s, y);
        bool line = underline && y == gy + f->height - 1;
        for (int x = xa; x < xb; x++) {
            int col = x - gx;
            uint8_t byte = bits[col >> 3];
            if (!line && bg < 0 && byte == 0) {
                x += 7 - (col & 7);
                continue;
            }
            int colour;
            if (line || ((byte >> (7 - (col & 7))) & 1))
                colour = fg;
            else
                colour = bg;
            if (colour < 0)
                continue;
            row[x] = opaque ? (uint16_t)colour
                            : GraphBlend(row[x], (uint16_t)colour, p->alpha);
        }
    }
}

static void drawText(const graph_strip_t *s, const graph_paint_t *p,
                     const uint8_t *r) {
    const graph_font_t *f = &graphFonts[r[GRAPH_TEXT_FONT]];
    uint16_t colour = GraphRd16(r + GRAPH_TEXT_COLOUR);
    const uint8_t *text = r + GRAPH_TEXT_BYTES;
    size_t n = GraphRd16(r + GRAPH_TEXT_COUNT);
    int ix;
    int iy;

    anchor(p, r, GRAPH_TEXT_X, GRAPH_TEXT_Y, &ix, &iy);
    if (iy >= rowHi(s, p) || iy + f->height <= rowLo(s, p))
        return;
    uint32_t width = GraphTextWidth(f, text, n);
    int x = ix;
    if (r[GRAPH_TEXT_ALIGN] == GRAPH_ALIGN_CENTRE)
        x -= (int)(width / 2);
    else if (r[GRAPH_TEXT_ALIGN] == GRAPH_ALIGN_RIGHT)
        x -= (int)width;
    if (x >= p->cx1 || x + (int)width <= p->cx0)
        return;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        i += GraphUtf8Next(text + i, n - i, &cp);
        uint16_t idx = GraphFontGlyph(f, cp);
        int adv = GraphFontAdvance(f, idx);
        if (x >= p->cx1)
            break;
        if (x + adv > p->cx0)
            drawGlyph(s, p, f, idx, x, iy, adv, colour, -1, false);
        x += adv;
    }
}

static void drawImage(const graph_strip_t *s, const graph_paint_t *p,
                      const graph_res_t *res, const uint8_t *r) {
    const graph_img_t *img = &res->images[r[GRAPH_PLACE_ID]];
    int ix;
    int iy;

    if (img->pix == NULL)
        return;
    anchor(p, r, GRAPH_PLACE_X, GRAPH_PLACE_Y, &ix, &iy);
    int ya = maxi(iy, rowLo(s, p));
    int yb = mini(iy + img->h, rowHi(s, p));
    int xa = maxi(ix, p->cx0);
    int xb = mini(ix + img->w, p->cx1);
    for (int y = ya; y < yb; y++) {
        const uint16_t *src = img->pix + ((size_t)(y - iy) * img->w) - ix;
        uint16_t *dst = rowPtr(s, y);
        if (xa >= xb) {
            continue;
        }
        if (p->alpha >= ALPHA_FULL) {
            memcpy(dst + xa, src + xa, (size_t)(xb - xa) * sizeof(uint16_t));
        } else {
            for (int x = xa; x < xb; x++)
                dst[x] = GraphBlend(dst[x], src[x], p->alpha);
        }
    }
}

#define CELL_BYTES 4
#define ATTR_FG_MASK 0x0FU
#define ATTR_BG_SHIFT 4
#define ATTR_INVERSE 0x0100U
#define ATTR_UNDERLINE 0x0200U

#define GRID_FAST_COLS 64

/* One visible cell of a row, decoded once for every pixel row it draws. */
typedef struct cell_t {
    const uint8_t *rows;
    uint16_t pick[2];
    bool underline;
    bool full; /* inside the clip, so the row loop may draw it */
} cell_t;

static void cellRows(const graph_strip_t *s, int ya, int yb, int gy, int x0,
                     int fw, int fh, const cell_t *cells, int n) {
    for (int y = ya; y < yb; y++) {
        uint16_t *dst = rowPtr(s, y) + x0;
        int r = y - gy;
        for (int k = 0; k < n; k++, dst += fw) {
            if (!cells[k].full)
                continue;
            uint32_t bits =
                cells[k].underline && r == fh - 1 ? 0xFFU : cells[k].rows[r];
            const uint16_t *pick = cells[k].pick;
            if (fw == 6) {
                dst[0] = pick[(bits >> 7) & 1];
                dst[1] = pick[(bits >> 6) & 1];
                dst[2] = pick[(bits >> 5) & 1];
                dst[3] = pick[(bits >> 4) & 1];
                dst[4] = pick[(bits >> 3) & 1];
                dst[5] = pick[(bits >> 2) & 1];
            } else {
                for (int c = 0; c < fw; c++, bits <<= 1)
                    dst[c] = pick[(bits >> 7) & 1];
            }
        }
    }
}

static void drawGrid(const graph_strip_t *s, const graph_paint_t *p,
                     const graph_res_t *res, const uint8_t *r) {
    const graph_gridv_t *g = &res->grids[r[GRAPH_PLACE_ID]];
    int ix;
    int iy;

    if (g->cols == 0 || g->cells == NULL)
        return;
    const graph_font_t *f = &graphFonts[g->font];
    anchor(p, r, GRAPH_PLACE_X, GRAPH_PLACE_Y, &ix, &iy);
    int rowSpan = rowHi(s, p) - iy;
    int colSpan = p->cx1 - ix;
    int row0 = maxi(rowLo(s, p) - iy, 0) / f->height;
    int row1 = rowSpan <= 0
                   ? 0
                   : mini((rowSpan + f->height - 1) / f->height, (int)g->rows);
    int col0 = maxi(p->cx0 - ix, 0) / f->width;
    int col1 = colSpan <= 0
                   ? 0
                   : mini((colSpan + f->width - 1) / f->width, (int)g->cols);
    const bool fast = p->alpha >= ALPHA_FULL && f->rowBytes == 1 &&
                      col1 - col0 <= GRID_FAST_COLS;
    cell_t cells[GRID_FAST_COLS];

    for (int row = row0; row < row1; row++) {
        int gy = iy + (row * f->height);
        for (int col = col0; col < col1; col++) {
            const uint8_t *cell =
                g->cells + ((size_t)CELL_BYTES * (row * g->cols + col));
            uint16_t attr = GraphRd16(cell + 2);
            uint16_t fg = g->palette[attr & ATTR_FG_MASK];
            uint16_t bg = g->palette[(attr >> ATTR_BG_SHIFT) & ATTR_FG_MASK];
            if ((attr & ATTR_INVERSE) != 0) {
                uint16_t t = fg;
                fg = bg;
                bg = t;
            }
            uint16_t idx = g->glyphs != NULL
                               ? g->glyphs[(row * g->cols) + col]
                               : GraphFontGlyph(f, GraphRd16(cell));
            int gx = ix + (col * f->width);
            bool inside = gx >= p->cx0 && gx + f->width <= p->cx1;
            if (fast && inside) {
                cell_t *c = &cells[col - col0];
                c->rows = GraphFontRows(f, idx);
                c->pick[0] = bg;
                c->pick[1] = fg;
                c->underline = (attr & ATTR_UNDERLINE) != 0;
                c->full = true;
                continue;
            }
            if (fast)
                cells[col - col0].full = false;
            drawGlyph(s, p, f, idx, gx, gy, f->width, fg, bg,
                      (attr & ATTR_UNDERLINE) != 0);
        }
        if (fast)
            cellRows(s, maxi(gy, rowLo(s, p)),
                     mini(gy + f->height, rowHi(s, p)), gy,
                     ix + (col0 * f->width), f->width, f->height, cells,
                     col1 - col0);
    }
}

static void drawRecord(const graph_strip_t *s, const graph_paint_t *p,
                       const graph_res_t *res, const uint8_t *r) {
    switch (r[0]) {
    case GRAPH_OP_POLYLINE:
        drawPolyline(s, p, r);
        break;
    case GRAPH_OP_POLYGON:
        drawPolygon(s, p, r);
        break;
    case GRAPH_OP_TRIANGLES:
        drawTriangles(s, p, r);
        break;
    case GRAPH_OP_RECT:
        drawRect(s, p, r);
        break;
    case GRAPH_OP_TEXT:
        drawText(s, p, r);
        break;
    case GRAPH_OP_IMAGE:
        drawImage(s, p, res, r);
        break;
    case GRAPH_OP_GRID:
        drawGrid(s, p, res, r);
        break;
    default:
        break;
    }
}

void GraphRasterList(const graph_strip_t *s, const graph_paint_t *p,
                     const graph_res_t *res, const uint8_t *list, size_t len) {
    size_t off = GRAPH_LIST_HDR;
    const uint8_t *r;

    if (p->alpha == 0 || p->cx0 >= p->cx1 || p->cy0 >= p->cy1)
        return;
    graph_paint_t local = *p;
    local.aa = p->aa && GraphListAntiAlias(list);
    while ((r = GraphListNext(list, len, &off)) != NULL)
        drawRecord(s, &local, res, r);
}

/* ── Bounds ──────────────────────────────────────────────────────────────── */

typedef struct box_t {
    float x0, y0, x1, y1;
    bool any;
} box_t;

static void boxAdd(box_t *b, float x, float y) {
    if (!b->any) {
        b->x0 = b->x1 = x;
        b->y0 = b->y1 = y;
        b->any = true;
        return;
    }
    b->x0 = x < b->x0 ? x : b->x0;
    b->x1 = x > b->x1 ? x : b->x1;
    b->y0 = y < b->y0 ? y : b->y0;
    b->y1 = y > b->y1 ? y : b->y1;
}

static void boxPoints(box_t *b, const graph_paint_t *p, const uint8_t *pts,
                      int n, float grow) {
    const graph_mat_t *m = &p->m;
    float x0 = 0.0F;
    float y0 = 0.0F;
    float x1 = 0.0F;
    float y1 = 0.0F;

    for (int i = 0; i < n; i++) {
        float x = (float)GraphRdS32(pts + (8 * (size_t)i)) * Q_TO_PX;
        float y = (float)GraphRdS32(pts + (8 * (size_t)i) + 4) * Q_TO_PX;
        float sx = (m->a * x) + (m->c * y) + m->e;
        float sy = (m->b * x) + (m->d * y) + m->f;
        if (i == 0) {
            x0 = x1 = sx;
            y0 = y1 = sy;
            continue;
        }
        x0 = sx < x0 ? sx : x0;
        x1 = sx > x1 ? sx : x1;
        y0 = sy < y0 ? sy : y0;
        y1 = sy > y1 ? sy : y1;
    }
    boxAdd(b, clampf(x0) - grow, clampf(y0) - grow);
    boxAdd(b, clampf(x1) + grow, clampf(y1) + grow);
}

static void boxAnchored(box_t *b, const graph_paint_t *p, const uint8_t *r,
                        int xOff, int yOff, int dx, int w, int h) {
    int ix;
    int iy;
    anchor(p, r, xOff, yOff, &ix, &iy);
    boxAdd(b, (float)(ix + dx), (float)iy);
    boxAdd(b, (float)(ix + dx + w), (float)(iy + h));
}

static void boxRecord(box_t *b, const graph_paint_t *p, const graph_res_t *res,
                      const uint8_t *r) {
    /* An anti-aliased edge reaches one pixel past the geometry. */
    const float edge = p->aa ? 1.0F : 0.0F;
    switch (r[0]) {
    case GRAPH_OP_POLYLINE:
        boxPoints(b, p, r + GRAPH_POLYLINE_POINTS,
                  GraphRd16(r + GRAPH_POLYLINE_COUNT),
                  ((float)r[GRAPH_POLYLINE_WIDTH] * 0.5F) + edge);
        break;
    case GRAPH_OP_POLYGON:
        boxPoints(b, p, r + GRAPH_POLYGON_POINTS,
                  GraphRd16(r + GRAPH_POLYGON_COUNT), edge);
        break;
    case GRAPH_OP_TRIANGLES:
        boxPoints(b, p, r + GRAPH_POLYGON_POINTS,
                  3 * GraphRd16(r + GRAPH_POLYGON_COUNT), edge);
        break;
    case GRAPH_OP_RECT: {
        float x = (float)GraphRdS32(r + GRAPH_RECT_X) * Q_TO_PX;
        float y = (float)GraphRdS32(r + GRAPH_RECT_Y) * Q_TO_PX;
        float w = (float)GraphRdS32(r + GRAPH_RECT_W) * Q_TO_PX;
        float h = (float)GraphRdS32(r + GRAPH_RECT_H) * Q_TO_PX;
        const float cx[4] = {x, x + w, x + w, x};
        const float cy[4] = {y, y, y + h, y + h};
        for (int i = 0; i < 4; i++) {
            float sx;
            float sy;
            mapPoint(&p->m, cx[i], cy[i], &sx, &sy);
            boxAdd(b, sx - edge, sy - edge);
            boxAdd(b, sx + edge, sy + edge);
        }
        break;
    }
    case GRAPH_OP_TEXT: {
        const graph_font_t *f = &graphFonts[r[GRAPH_TEXT_FONT]];
        int w = (int)GraphTextWidth(f, r + GRAPH_TEXT_BYTES,
                                    GraphRd16(r + GRAPH_TEXT_COUNT));
        int dx = 0;
        if (r[GRAPH_TEXT_ALIGN] == GRAPH_ALIGN_CENTRE)
            dx = -(w / 2);
        else if (r[GRAPH_TEXT_ALIGN] == GRAPH_ALIGN_RIGHT)
            dx = -w;
        boxAnchored(b, p, r, GRAPH_TEXT_X, GRAPH_TEXT_Y, dx, w, f->height);
        break;
    }
    case GRAPH_OP_IMAGE: {
        const graph_img_t *img = &res->images[r[GRAPH_PLACE_ID]];
        if (img->pix != NULL)
            boxAnchored(b, p, r, GRAPH_PLACE_X, GRAPH_PLACE_Y, 0, img->w,
                        img->h);
        break;
    }
    case GRAPH_OP_GRID: {
        const graph_gridv_t *g = &res->grids[r[GRAPH_PLACE_ID]];
        if (g->cols != 0) {
            const graph_font_t *f = &graphFonts[g->font];
            boxAnchored(b, p, r, GRAPH_PLACE_X, GRAPH_PLACE_Y, 0,
                        g->cols * f->width, g->rows * f->height);
        }
        break;
    }
    default:
        break;
    }
}

bool GraphRasterBounds(const graph_paint_t *p, const graph_res_t *res,
                       const uint8_t *list, size_t len, int *x0, int *y0,
                       int *x1, int *y1) {
    size_t off = GRAPH_LIST_HDR;
    const uint8_t *r;
    box_t b;

    memset(&b, 0, sizeof(b));
    if (p->cx0 >= p->cx1 || p->cy0 >= p->cy1)
        return false;
    while ((r = GraphListNext(list, len, &off)) != NULL)
        boxRecord(&b, p, res, r);
    if (!b.any)
        return false;
    *x0 = maxi(floorInt(b.x0), p->cx0);
    *y0 = maxi(floorInt(b.y0), p->cy0);
    *x1 = mini(ceilInt(b.x1), p->cx1);
    *y1 = mini(ceilInt(b.y1), p->cy1);
    return *x0 < *x1 && *y0 < *y1;
}

bool GraphRasterPlaceRows(const graph_paint_t *p, const uint8_t *rec, int yOff,
                          int h, int *y0, int *y1) {
    int ix;
    int iy;

    anchor(p, rec, GRAPH_PLACE_X, GRAPH_PLACE_Y, &ix, &iy);
    *y0 = maxi(iy + yOff, p->cy0);
    *y1 = mini(iy + yOff + h, p->cy1);
    return *y0 < *y1 && p->cx0 < p->cx1;
}

size_t GraphRasterBin(const graph_paint_t *p, const graph_res_t *res,
                      const uint8_t *list, size_t len, graph_bin_t *bins,
                      size_t cap) {
    size_t off = GRAPH_LIST_HDR;
    size_t n = 0;
    const uint8_t *r;

    if (p->alpha == 0 || p->cx0 >= p->cx1 || p->cy0 >= p->cy1)
        return 0;
    graph_paint_t local = *p;
    local.aa = p->aa && GraphListAntiAlias(list);
    while (n < cap && (r = GraphListNext(list, len, &off)) != NULL) {
        box_t b;
        memset(&b, 0, sizeof(b));
        boxRecord(&b, &local, res, r);
        if (!b.any)
            continue;
        int y0 = maxi(floorInt(b.y0), local.cy0);
        int y1 = mini(ceilInt(b.y1), local.cy1);
        if (y0 >= y1 || b.x1 <= (float)local.cx0 || b.x0 >= (float)local.cx1)
            continue;
        bins[n].off4 = (uint16_t)((size_t)(r - list) / 4);
        bins[n].y0 = (int16_t)y0;
        bins[n].y1 = (int16_t)y1;
        n++;
    }
    return n;
}

void GraphRasterBinned(const graph_strip_t *s, const graph_paint_t *p,
                       const graph_res_t *res, const uint8_t *list,
                       const graph_bin_t *bins, size_t n) {
    graph_paint_t local = *p;
    local.aa = p->aa && GraphListAntiAlias(list);
    for (size_t i = 0; i < n; i++) {
        if (bins[i].y1 <= s->y0 || bins[i].y0 >= s->y1)
            continue;
        drawRecord(s, &local, res, list + ((size_t)bins[i].off4 * 4));
    }
}

bool GraphRasterCovers(const graph_paint_t *p, const graph_res_t *res,
                       const uint8_t *rec, int width, int y0, int y1) {
    int ix;
    int iy;

    if (rec[0] != GRAPH_OP_IMAGE || p->alpha < ALPHA_FULL || p->cx0 > 0 ||
        p->cx1 < width || p->cy0 > y0 || p->cy1 < y1)
        return false;
    const graph_img_t *img = &res->images[rec[GRAPH_PLACE_ID]];
    if (img->pix == NULL)
        return false;
    anchor(p, rec, GRAPH_PLACE_X, GRAPH_PLACE_Y, &ix, &iy);
    return ix <= 0 && ix + img->w >= width && iy <= y0 && iy + img->h >= y1;
}
