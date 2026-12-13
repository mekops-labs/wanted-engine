/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "../include/wanted_malloc.h"
#include "graph-internal.h"
#include "graph-list.h"

#define MAX_COLS_ROWS 65535
#define CLIP_FIELDS 4
#define SIZE_FIELDS 2
#define LINE_MAX_BYTES 64

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

static void *zalloc(size_t n) {
    void *p = n > 0 ? WantedMalloc(n) : NULL;
    if (p != NULL)
        memset(p, 0, n);
    return p;
}

static void defaultPalette(uint16_t *pal) {
    static const uint16_t vga[GRAPH_PALETTE_SIZE] = {
        0x0000, 0xA800, 0x0540, 0xAAA0, 0x0015, 0xA815, 0x0555, 0xAD55,
        0x52AA, 0x52AF, 0x57EA, 0xFFEA, 0x52BF, 0xFABF, 0x57FF, 0xFFFF};
    memcpy(pal, vga, sizeof(vga));
}

graph_t *GraphNew(const graph_cfg_t *cfg) {
    graph_t *g = zalloc(sizeof(*g));
    if (g == NULL)
        return NULL;
    g->cfg = *cfg;
    g->cfg.layerBytes = NULL;
    if (cfg->layerBytes != NULL)
        g->cfg.listBytes = 0; /* only each layer's cap holds its size */
    g->layers = zalloc(sizeof(graph_layer_t) * cfg->layers);
    g->images = zalloc(sizeof(graph_image_t) * cfg->images);
    g->imageViews = zalloc(sizeof(graph_img_t) * cfg->images);
    g->grids = zalloc(sizeof(graph_grid_t) * cfg->grids);
    g->gridViews = zalloc(sizeof(graph_gridv_t) * cfg->grids);
    g->imagePix = zalloc(cfg->imageBytes);
    g->cellsStaged = zalloc((size_t)GRAPH_CELL_BYTES * cfg->gridCells);
    g->cellsLive = zalloc((size_t)GRAPH_CELL_BYTES * cfg->gridCells);
    g->glyphsLive = zalloc(sizeof(uint16_t) * cfg->gridCells);
    g->acc = zalloc(sizeof(uint16_t) * cfg->width);
    g->damage = zalloc(cfg->height);
    bool ok = g->layers != NULL && g->acc != NULL && g->damage != NULL &&
              (cfg->images == 0 || g->images != NULL) &&
              (cfg->images == 0 || g->imageViews != NULL) &&
              (cfg->grids == 0 || (g->grids != NULL && g->gridViews != NULL)) &&
              (cfg->imageBytes == 0 || g->imagePix != NULL) &&
              (cfg->gridCells == 0 ||
               (g->cellsStaged != NULL && g->cellsLive != NULL &&
                g->glyphsLive != NULL));
    size_t stripBytes = sizeof(uint16_t) * cfg->width * cfg->stripRows;
    for (int i = 0; i < 2 && ok; i++) {
        if (cfg->stripMem[i] != NULL) {
            g->strip[i] = cfg->stripMem[i];
        } else {
            g->strip[i] = WantedMalloc(stripBytes);
            g->ownStrips = true;
            ok = g->strip[i] != NULL;
        }
    }
    for (unsigned i = 0; ok && i < cfg->layers; i++) {
        graph_layer_t *l = &g->layers[i];
        l->cap = cfg->layerBytes != NULL ? cfg->layerBytes[i] : cfg->listBytes;
        l->live = WantedMalloc(l->cap);
        l->staged = WantedMalloc(l->cap);
        l->bins = WantedMalloc(sizeof(graph_bin_t) * (l->cap / 16 + 1));
        ok = l->live != NULL && l->staged != NULL && l->bins != NULL;
        GraphXfDefault(&l->liveXf);
        GraphXfDefault(&l->stagedXf);
        l->liveOpacity = l->stagedOpacity = GRAPH_OPACITY_MAX;
        l->liveClip = l->stagedClip =
            (graph_rect_t){0, 0, cfg->width, cfg->height};
    }
    for (unsigned i = 0; ok && i < cfg->grids; i++) {
        defaultPalette(g->grids[i].palette);
        defaultPalette(g->grids[i].livePalette);
        g->grids[i].dirtyR0 = 0;
        g->grids[i].dirtyR1 = -1;
    }
    g->fullDamage = true;
    if (!ok) {
        GraphFree(g);
        return NULL;
    }
    return g;
}

void GraphFree(graph_t *g) {
    if (g == NULL)
        return;
    for (unsigned i = 0; g->layers != NULL && i < g->cfg.layers; i++) {
        WantedFree(g->layers[i].live);
        WantedFree(g->layers[i].staged);
        WantedFree(g->layers[i].bins);
    }
    if (g->ownStrips) {
        WantedFree(g->strip[0]);
        WantedFree(g->strip[1]);
    }
    WantedFree(g->layers);
    WantedFree(g->images);
    WantedFree(g->imageViews);
    WantedFree(g->grids);
    WantedFree(g->gridViews);
    WantedFree(g->imagePix);
    WantedFree(g->cellsStaged);
    WantedFree(g->cellsLive);
    WantedFree(g->glyphsLive);
    WantedFree(g->acc);
    WantedFree(g->damage);
    WantedFree(g);
}

uint16_t GraphWidth(const graph_t *g) { return g->cfg.width; }
uint16_t GraphHeight(const graph_t *g) { return g->cfg.height; }

size_t GraphInfoLine(const graph_t *g, unsigned hz, char *out, size_t cap) {
    int n =
        snprintf(out, cap, "%u %u rgb565 %u %u %u %u\n", (unsigned)g->cfg.width,
                 (unsigned)g->cfg.height, hz, (unsigned)g->cfg.layers,
                 (unsigned)g->cfg.images, (unsigned)g->cfg.grids);
    if (n < 0)
        return 0;
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

/* ── Text field parsing ──────────────────────────────────────────────────── */

/* Split one line (one trailing newline dropped) on single spaces into `max`
 * fields. False for a wrong count or an empty field. */
static bool splitFields(const char *text, size_t len, const char **tok,
                        size_t *tlen, size_t max) {
    size_t n = 0;
    size_t start = 0;

    if (len > 0 && text[len - 1] == '\n')
        len--;
    if (len == 0)
        return false;
    for (size_t i = 0; i <= len; i++) {
        if (i < len && text[i] != ' ')
            continue;
        if (n == max || i == start)
            return false;
        tok[n] = text + start;
        tlen[n++] = i - start;
        start = i + 1;
    }
    return n == max;
}

static bool parseUint(const char *s, size_t len, uint32_t max, uint32_t *out) {
    uint64_t v = 0;
    if (len == 0 || len > 9)
        return false;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > max)
        return false;
    *out = (uint32_t)v;
    return true;
}

static size_t putLine(char *out, size_t cap, const char *line) {
    size_t n = strlen(line);
    if (cap == 0)
        return 0;
    if (n >= cap)
        n = cap - 1;
    memcpy(out, line, n);
    out[n] = '\0';
    return n;
}

/* ── Layers ──────────────────────────────────────────────────────────────── */

int GraphLayerList(graph_t *g, unsigned layer, const uint8_t *data,
                   size_t len) {
    graph_layer_t *l = &g->layers[layer];
    graph_list_limits_t lim = {l->cap, g->cfg.images, g->cfg.grids};
    int rc = GraphListValidate(data, len, &lim);
    if (rc < 0)
        return rc;
    memcpy(l->staged, data, len);
    l->stagedLen = (uint32_t)len;
    l->listDirty = true;
    return 0;
}

int GraphLayerXformSet(graph_t *g, unsigned layer, const char *text,
                       size_t len) {
    graph_layer_t *l = &g->layers[layer];
    int rc = GraphXfParse(&l->stagedXf, text, len);
    if (rc == 0)
        l->xfDirty = true;
    return rc;
}

size_t GraphLayerXformGet(const graph_t *g, unsigned layer, char *out,
                          size_t cap) {
    return GraphXfFormat(&g->layers[layer].stagedXf, out, cap);
}

int GraphLayerOpacitySet(graph_t *g, unsigned layer, const char *text,
                         size_t len) {
    uint32_t v;
    if (len > 0 && text[len - 1] == '\n')
        len--;
    if (!parseUint(text, len, GRAPH_OPACITY_MAX, &v))
        return -EINVAL;
    g->layers[layer].stagedOpacity = (uint8_t)v;
    g->layers[layer].opacityDirty = true;
    return 0;
}

size_t GraphLayerOpacityGet(const graph_t *g, unsigned layer, char *out,
                            size_t cap) {
    char line[LINE_MAX_BYTES];
    snprintf(line, sizeof(line), "%u\n",
             (unsigned)g->layers[layer].stagedOpacity);
    return putLine(out, cap, line);
}

int GraphLayerClipSet(graph_t *g, unsigned layer, const char *text,
                      size_t len) {
    const char *tok[CLIP_FIELDS];
    size_t tlen[CLIP_FIELDS];
    uint32_t v[CLIP_FIELDS];
    graph_layer_t *l = &g->layers[layer];

    if (!splitFields(text, len, tok, tlen, CLIP_FIELDS))
        return -EINVAL;
    for (int i = 0; i < CLIP_FIELDS; i++) {
        if (!parseUint(tok[i], tlen[i], 65535, &v[i]))
            return -EINVAL;
    }
    if (v[0] + v[2] > g->cfg.width || v[1] + v[3] > g->cfg.height)
        return -EINVAL;
    l->stagedClip = (graph_rect_t){(int)v[0], (int)v[1], (int)v[2], (int)v[3]};
    l->clipDirty = true;
    return 0;
}

size_t GraphLayerClipGet(const graph_t *g, unsigned layer, char *out,
                         size_t cap) {
    char line[LINE_MAX_BYTES];
    const graph_rect_t *c = &g->layers[layer].stagedClip;
    snprintf(line, sizeof(line), "%d %d %d %d\n", c->x, c->y, c->w, c->h);
    return putLine(out, cap, line);
}

/* ── Grids ───────────────────────────────────────────────────────────────── */

static uint32_t gridCellCount(const graph_grid_t *gr) {
    return (uint32_t)gr->cols * gr->rows;
}

int GraphGridSizeSet(graph_t *g, unsigned grid, const char *text, size_t len) {
    const char *tok[3];
    size_t tlen[3];
    uint32_t v[3];
    graph_grid_t *gr = &g->grids[grid];

    if (!splitFields(text, len, tok, tlen, 3))
        return -EINVAL;
    for (int i = 0; i < 3; i++) {
        if (!parseUint(tok[i], tlen[i], MAX_COLS_ROWS, &v[i]))
            return -EINVAL;
    }
    if (v[0] == 0 || v[1] == 0 || v[2] >= GRAPH_FONT_COUNT ||
        graphFonts[v[2]].proportional)
        return -EINVAL;

    uint64_t others = 0;
    for (unsigned i = 0; i < g->cfg.grids; i++) {
        if (i != grid)
            others += gridCellCount(&g->grids[i]);
    }
    uint64_t cells = (uint64_t)v[0] * v[1];
    if (others + cells > g->cfg.gridCells)
        return -ENOSPC;

    /* Pack the staged cells in grid order: grids after this one shift. */
    uint32_t oldCells = gridCellCount(gr);
    int64_t delta = (int64_t)cells - (int64_t)oldCells;
    uint32_t tail = gr->off + oldCells;
    uint32_t used = 0;
    for (unsigned i = 0; i < g->cfg.grids; i++)
        used += gridCellCount(&g->grids[i]);
    if (delta != 0 && used > tail) {
        memmove(g->cellsStaged + (GRAPH_CELL_BYTES * (size_t)(tail + delta)),
                g->cellsStaged + (GRAPH_CELL_BYTES * (size_t)tail),
                GRAPH_CELL_BYTES * (size_t)(used - tail));
    }
    gr->cols = (uint16_t)v[0];
    gr->rows = (uint16_t)v[1];
    gr->font = (uint8_t)v[2];
    uint32_t off = 0;
    for (unsigned i = 0; i < g->cfg.grids; i++) {
        g->grids[i].off = off;
        off += gridCellCount(&g->grids[i]);
    }
    memset(g->cellsStaged + (GRAPH_CELL_BYTES * (size_t)gr->off), 0,
           GRAPH_CELL_BYTES * (size_t)cells);
    gr->dirtyR0 = 0;
    gr->dirtyR1 = (int)gr->rows - 1;
    return 0;
}

size_t GraphGridSizeGet(const graph_t *g, unsigned grid, char *out,
                        size_t cap) {
    char line[LINE_MAX_BYTES];
    const graph_grid_t *gr = &g->grids[grid];
    snprintf(line, sizeof(line), "%u %u %u\n", (unsigned)gr->cols,
             (unsigned)gr->rows, (unsigned)gr->font);
    return putLine(out, cap, line);
}

size_t GraphGridCellBytes(const graph_t *g, unsigned grid) {
    return (size_t)GRAPH_CELL_BYTES * gridCellCount(&g->grids[grid]);
}

size_t GraphGridCellsWrite(graph_t *g, unsigned grid, size_t off,
                           const uint8_t *in, size_t n) {
    graph_grid_t *gr = &g->grids[grid];
    size_t total = GraphGridCellBytes(g, grid);
    if (off >= total || n == 0)
        return 0;
    if (n > total - off)
        n = total - off;
    memcpy(g->cellsStaged + ((size_t)GRAPH_CELL_BYTES * gr->off) + off, in, n);
    size_t rowBytes = (size_t)GRAPH_CELL_BYTES * gr->cols;
    int r0 = (int)(off / rowBytes);
    int r1 = (int)((off + n - 1) / rowBytes);
    if (gr->dirtyR1 < gr->dirtyR0) {
        gr->dirtyR0 = r0;
        gr->dirtyR1 = r1;
    } else {
        gr->dirtyR0 = r0 < gr->dirtyR0 ? r0 : gr->dirtyR0;
        gr->dirtyR1 = r1 > gr->dirtyR1 ? r1 : gr->dirtyR1;
    }
    return n;
}

size_t GraphGridCellsRead(const graph_t *g, unsigned grid, size_t off,
                          uint8_t *out, size_t n) {
    const graph_grid_t *gr = &g->grids[grid];
    size_t total = GraphGridCellBytes(g, grid);
    if (off >= total || n == 0)
        return 0;
    if (n > total - off)
        n = total - off;
    memcpy(out, g->cellsStaged + ((size_t)GRAPH_CELL_BYTES * gr->off) + off, n);
    return n;
}

int GraphGridPaletteSet(graph_t *g, unsigned grid, const char *text,
                        size_t len) {
    uint16_t pal[GRAPH_PALETTE_SIZE];
    size_t pos = 0;

    for (int i = 0; i < GRAPH_PALETTE_SIZE; i++) {
        uint32_t v = 0;
        for (int d = 0; d < 4; d++, pos++) {
            char c = pos < len ? text[pos] : '\0';
            uint32_t h;
            if (c >= '0' && c <= '9')
                h = (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f')
                h = (uint32_t)(c - 'a') + 10;
            else if (c >= 'A' && c <= 'F')
                h = (uint32_t)(c - 'A') + 10;
            else
                return -EINVAL;
            v = (v << 4) | h;
        }
        pal[i] = (uint16_t)v;
        if (pos < len && text[pos] == '\n')
            pos++;
        else if (i + 1 < GRAPH_PALETTE_SIZE || pos < len)
            return -EINVAL;
    }
    if (pos != len)
        return -EINVAL;
    memcpy(g->grids[grid].palette, pal, sizeof(pal));
    return 0;
}

size_t GraphGridPaletteGet(const graph_t *g, unsigned grid, char *out,
                           size_t cap) {
    size_t used = 0;
    for (int i = 0; i < GRAPH_PALETTE_SIZE && used + 5 <= cap; i++)
        used += (size_t)snprintf(out + used, cap - used, "%04x\n",
                                 (unsigned)g->grids[grid].palette[i]);
    return used;
}

int GraphGridScroll(graph_t *g, unsigned grid, int lines) {
    graph_grid_t *gr = &g->grids[grid];
    size_t rowBytes = (size_t)GRAPH_CELL_BYTES * gr->cols;
    uint8_t *base = g->cellsStaged + ((size_t)GRAPH_CELL_BYTES * gr->off);
    int rows = (int)gr->rows;
    int n = lines < 0 ? -lines : lines;

    if (gr->cols == 0 || lines == 0)
        return 0;
    if (n >= rows) {
        memset(base, 0, rowBytes * (size_t)rows);
    } else if (lines > 0) {
        memmove(base, base + (rowBytes * (size_t)n),
                rowBytes * (size_t)(rows - n));
        memset(base + (rowBytes * (size_t)(rows - n)), 0, rowBytes * (size_t)n);
    } else {
        memmove(base + (rowBytes * (size_t)n), base,
                rowBytes * (size_t)(rows - n));
        memset(base, 0, rowBytes * (size_t)n);
    }
    gr->dirtyR0 = 0;
    gr->dirtyR1 = rows - 1;
    return 0;
}

/* ── Images ──────────────────────────────────────────────────────────────── */

static size_t imageBytesOf(const graph_image_t *im) {
    return (size_t)im->w * im->h * 2;
}

int GraphImageSizeSet(graph_t *g, unsigned image, const char *text,
                      size_t len) {
    const char *tok[SIZE_FIELDS];
    size_t tlen[SIZE_FIELDS];
    uint32_t v[SIZE_FIELDS];
    graph_image_t *im = &g->images[image];

    if (!splitFields(text, len, tok, tlen, SIZE_FIELDS))
        return -EINVAL;
    for (int i = 0; i < SIZE_FIELDS; i++) {
        if (!parseUint(tok[i], tlen[i], GRAPH_IMAGE_MAX_DIM, &v[i]))
            return -EINVAL;
    }
    bool release = v[0] == 0 && v[1] == 0;
    if (!release && (v[0] == 0 || v[1] == 0))
        return -EINVAL;
    if (g->busy)
        return -EAGAIN;

    size_t others = 0;
    size_t used = 0;
    for (unsigned i = 0; i < g->cfg.images; i++) {
        used += imageBytesOf(&g->images[i]);
        if (i != image)
            others += imageBytesOf(&g->images[i]);
    }
    size_t want = release ? 0 : (size_t)v[0] * v[1] * 2;
    if (others + want > g->cfg.imageBytes)
        return -ENOSPC;

    /* Images lie in id order: later ones move by the change in this size. */
    size_t old = imageBytesOf(im);
    size_t tail = im->off + old;
    if (want != old && used > tail) {
        memmove(GRAPH_POOL8(g) + tail + want - old, GRAPH_POOL8(g) + tail,
                used - tail);
    }
    if (!im->dirty) {
        im->dirtyW = im->w;
        im->dirtyH = im->h;
    }
    im->dirtyW = im->dirtyW > (uint16_t)v[0] ? im->dirtyW : (uint16_t)v[0];
    im->dirtyH = im->dirtyH > (uint16_t)v[1] ? im->dirtyH : (uint16_t)v[1];
    im->dirty = true;
    im->w = (uint16_t)v[0];
    im->h = (uint16_t)v[1];
    size_t off = 0;
    for (unsigned i = 0; i < g->cfg.images; i++) {
        g->images[i].off = (uint32_t)off;
        off += imageBytesOf(&g->images[i]);
    }
    memset(GRAPH_POOL8(g) + im->off, 0, want);
    return 0;
}

size_t GraphImageSizeGet(const graph_t *g, unsigned image, char *out,
                         size_t cap) {
    char line[LINE_MAX_BYTES];
    const graph_image_t *im = &g->images[image];
    snprintf(line, sizeof(line), "%u %u\n", (unsigned)im->w, (unsigned)im->h);
    return putLine(out, cap, line);
}

size_t GraphImageBytes(const graph_t *g, unsigned image) {
    return imageBytesOf(&g->images[image]);
}

size_t GraphImageWrite(graph_t *g, unsigned image, size_t off,
                       const uint8_t *in, size_t n) {
    graph_image_t *im = &g->images[image];
    size_t total = imageBytesOf(im);
    if (off >= total || n == 0)
        return 0;
    if (n > total - off)
        n = total - off;
    memcpy(GRAPH_POOL8(g) + im->off + off, in, n);
    if (!im->dirty) {
        im->dirtyW = im->w;
        im->dirtyH = im->h;
    }
    im->dirty = true;
    return n;
}

size_t GraphImageRead(const graph_t *g, unsigned image, size_t off,
                      uint8_t *out, size_t n) {
    const graph_image_t *im = &g->images[image];
    size_t total = imageBytesOf(im);
    if (off >= total || n == 0)
        return 0;
    if (n > total - off)
        n = total - off;
    memcpy(out, GRAPH_POOL8(g) + im->off + off, n);
    return n;
}

/* ── Commit ──────────────────────────────────────────────────────────────── */

void GraphLayerPose(const graph_t *g, const graph_layer_t *l, uint64_t nowUs,
                    graph_pose_t *out) {
    double dt = nowUs > l->tCommit ? (double)(nowUs - l->tCommit) / 1.0e6 : 0.0;
    double limit = (double)g->cfg.extrapolateMs / 1000.0;
    graph_pose_t target;

    GraphXfPose(&l->liveXf, dt < limit ? dt : limit, &target);
    if (l->easing && l->liveXf.ease > 0 &&
        dt * 1000.0 < (double)l->liveXf.ease) {
        GraphPoseEase(&l->from, &target, dt * 1000.0 / l->liveXf.ease, out);
        return;
    }
    *out = target;
}

/* Note rows [r0, r1] of grid `gr` for the next frame's damage. */
static void markRows(graph_grid_t *gr, int r0, int r1) {
    if (gr->damageAll)
        return;
    if (!gr->damaged) {
        gr->damaged = true;
        gr->dmgR0 = r0;
        gr->dmgR1 = r1;
        return;
    }
    gr->dmgR0 = r0 < gr->dmgR0 ? r0 : gr->dmgR0;
    gr->dmgR1 = r1 > gr->dmgR1 ? r1 : gr->dmgR1;
}

static void markAll(graph_grid_t *gr) {
    gr->damaged = true;
    gr->damageAll = true;
}

/* Look up the glyph of every live cell in rows [r0, r1] once, at commit. */
static void refreshGlyphs(graph_t *g, const graph_grid_t *gr, int r0, int r1) {
    const graph_font_t *f = &graphFonts[gr->font];
    const uint8_t *cells = g->cellsLive + ((size_t)GRAPH_CELL_BYTES * gr->off);
    uint16_t *out = g->glyphsLive + gr->off;

    for (int r = r0; r <= r1; r++) {
        for (int c = 0; c < gr->cols; c++) {
            size_t k = ((size_t)r * gr->cols) + (size_t)c;
            out[k] =
                GraphFontGlyph(f, GraphRd16(cells + (GRAPH_CELL_BYTES * k)));
        }
    }
}

static void commitGrid(graph_t *g, unsigned i) {
    graph_grid_t *gr = &g->grids[i];
    bool moved = gr->liveCols != gr->cols || gr->liveRows != gr->rows ||
                 gr->liveOff != gr->off || gr->liveFont != gr->font;
    size_t rowBytes = (size_t)GRAPH_CELL_BYTES * gr->cols;
    const uint8_t *src = g->cellsStaged + ((size_t)GRAPH_CELL_BYTES * gr->off);
    uint8_t *dst = g->cellsLive + ((size_t)GRAPH_CELL_BYTES * gr->off);

    /* The rows damaged are those of the larger of the old and new size. */
    if (!gr->damaged || gr->dmgCols == 0) {
        gr->dmgCols = gr->liveCols > gr->cols ? gr->liveCols : gr->cols;
        gr->dmgRows = gr->liveRows > gr->rows ? gr->liveRows : gr->rows;
        gr->dmgFont = gr->liveCols != 0 ? gr->liveFont : gr->font;
    }
    if (moved) {
        memcpy(dst, src, rowBytes * gr->rows);
        refreshGlyphs(g, gr, 0, (int)gr->rows - 1);
        gr->liveCols = gr->cols;
        gr->liveRows = gr->rows;
        gr->liveFont = gr->font;
        gr->liveOff = gr->off;
        markAll(gr);
    } else if (gr->dirtyR1 >= gr->dirtyR0) {
        for (int r = gr->dirtyR0; r <= gr->dirtyR1; r++) {
            if (memcmp(dst + (rowBytes * (size_t)r),
                       src + (rowBytes * (size_t)r), rowBytes) == 0)
                continue;
            memcpy(dst + (rowBytes * (size_t)r), src + (rowBytes * (size_t)r),
                   rowBytes);
            refreshGlyphs(g, gr, r, r);
            markRows(gr, r, r);
        }
    }
    if (memcmp(gr->livePalette, gr->palette, sizeof(gr->palette)) != 0) {
        memcpy(gr->livePalette, gr->palette, sizeof(gr->palette));
        markAll(gr);
    }
    gr->dirtyR0 = 0;
    gr->dirtyR1 = -1;
}

/* When a layer's pose stops changing: its velocity runs out at the
 * extrapolation limit, and an ease ends after its duration. */
static uint64_t settleOf(const graph_t *g, const graph_layer_t *l) {
    const graph_xf_t *x = &l->liveXf;
    uint64_t span = 0;

    if (x->vx != 0 || x->vy != 0 || x->vrot != 0)
        span = (uint64_t)g->cfg.extrapolateMs * 1000U;
    if (l->easing && (uint64_t)x->ease * 1000U > span)
        span = (uint64_t)x->ease * 1000U;
    return l->tCommit + span;
}

void GraphApplyCommit(graph_t *g, uint64_t nowUs) {
    for (unsigned i = 0; i < g->cfg.layers; i++) {
        graph_layer_t *l = &g->layers[i];
        if (l->listDirty) {
            uint8_t *t = l->live;
            l->live = l->staged;
            l->staged = t;
            l->liveLen = l->stagedLen;
            l->listDirty = false;
            l->gen++;
        }
        if (l->xfDirty) {
            GraphLayerPose(g, l, nowUs, &l->from);
            l->liveXf = l->stagedXf;
            l->easing = l->liveXf.ease > 0;
            l->tCommit = nowUs;
            l->xfDirty = false;
        }
        if (l->opacityDirty) {
            l->liveOpacity = l->stagedOpacity;
            l->opacityDirty = false;
        }
        if (l->clipDirty) {
            l->liveClip = l->stagedClip;
            l->clipDirty = false;
        }
    }
    for (unsigned i = 0; i < g->cfg.grids; i++)
        commitGrid(g, i);
    g->commitApplied = g->commitReq;
    g->settleUs = 0;
    for (unsigned i = 0; i < g->cfg.layers; i++) {
        uint64_t t = settleOf(g, &g->layers[i]);
        if (t > g->settleUs)
            g->settleUs = t;
    }
    g->settled = false;
}

uint32_t GraphCommit(graph_t *g, uint64_t nowUs) {
    g->commitReq++;
    if (g->blanked && !g->busy)
        GraphApplyCommit(g, nowUs);
    return g->commitReq;
}

uint32_t GraphCommitApplied(const graph_t *g) { return g->commitApplied; }

void GraphBlank(graph_t *g, bool on, uint64_t nowUs) {
    if (!on && g->blanked)
        g->fullDamage = true;
    g->blanked = on;
    /* No frame runs while blanked, so a pending commit lands now. */
    if (on && !g->busy && g->commitReq != g->commitApplied)
        GraphApplyCommit(g, nowUs);
}

bool GraphBlanked(const graph_t *g) { return g->blanked; }
