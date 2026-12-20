/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "graph-internal.h"
#include "graph-list.h"

static void markRowsRange(graph_t *g, int y0, int y1) {
    if (y0 < 0)
        y0 = 0;
    if (y1 > g->cfg.height)
        y1 = g->cfg.height;
    if (y0 < y1)
        memset(g->damage + y0, 1, (size_t)(y1 - y0));
}

static void markBounds(graph_t *g, const graph_layer_t *l) {
    if (l->visible)
        markRowsRange(g, l->by0, l->by1);
}

static void buildViews(graph_t *g) {
    for (unsigned i = 0; i < g->cfg.images; i++) {
        const graph_image_t *im = &g->images[i];
        g->imageViews[i].w = im->w;
        g->imageViews[i].h = im->h;
        g->imageViews[i].pix = im->w != 0 ? g->imagePix + (im->off / 2) : NULL;
    }
    for (unsigned i = 0; i < g->cfg.grids; i++) {
        const graph_grid_t *gr = &g->grids[i];
        g->gridViews[i].cols = gr->liveCols;
        g->gridViews[i].rows = gr->liveRows;
        g->gridViews[i].font = gr->liveFont;
        g->gridViews[i].palette = gr->livePalette;
        g->gridViews[i].glyphs =
            gr->liveCols != 0 ? g->glyphsLive + gr->liveOff : NULL;
        g->gridViews[i].cells =
            gr->liveCols != 0
                ? g->cellsLive + ((size_t)GRAPH_CELL_BYTES * gr->liveOff)
                : NULL;
    }
}

static graph_res_t viewsOf(const graph_t *g) {
    graph_res_t res = {g->imageViews, g->gridViews};
    return res;
}

static bool sameMatrix(const float *a, const float *b) {
    for (int i = 0; i < 6; i++) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

static bool sameClip(const graph_rect_t *a, const graph_rect_t *b) {
    return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
}

/* Build the paint a layer draws with at `nowUs`. */
static void paintOf(const graph_t *g, const graph_layer_t *l, uint64_t nowUs,
                    graph_paint_t *p) {
    graph_pose_t pose;
    float m[6];

    GraphLayerPose(g, l, nowUs, &pose);
    GraphPoseMatrix(&pose, m);
    p->m = (graph_mat_t){m[0], m[1], m[2], m[3], m[4], m[5]};
    p->cx0 = l->liveClip.x;
    p->cy0 = l->liveClip.y;
    p->cx1 = l->liveClip.x + l->liveClip.w;
    p->cy1 = l->liveClip.y + l->liveClip.h;
    p->alpha = GraphAlpha32(l->liveOpacity);
    p->aa = l->liveLen >= GRAPH_LIST_HDR && GraphListAntiAlias(l->live) != 0;
}

/* Damage the rows where a layer draws images and grids that changed. */
static void markResourceRows(graph_t *g, const graph_layer_t *l,
                             const graph_res_t *res) {
    size_t off = GRAPH_LIST_HDR;
    const uint8_t *r;
    int y0;
    int y1;

    while ((r = GraphListNext(l->live, l->liveLen, &off)) != NULL) {
        if (r[0] == GRAPH_OP_IMAGE) {
            const graph_image_t *im = &g->images[r[GRAPH_PLACE_ID]];
            if (im->dirty &&
                GraphRasterPlaceRows(&l->paint, r, 0, im->dirtyH, &y0, &y1))
                markRowsRange(g, y0, y1);
        } else if (r[0] == GRAPH_OP_GRID) {
            const graph_grid_t *gr = &g->grids[r[GRAPH_PLACE_ID]];
            const graph_font_t *f = &graphFonts[gr->dmgFont];
            int r0 = gr->damageAll ? 0 : gr->dmgR0;
            int r1 = gr->damageAll ? (int)gr->dmgRows - 1 : gr->dmgR1;
            if (gr->damaged &&
                GraphRasterPlaceRows(&l->paint, r, r0 * f->height,
                                     (r1 - r0 + 1) * f->height, &y0, &y1))
                markRowsRange(g, y0, y1);
        }
    }
    (void)res;
}

static void clearResourceDamage(graph_t *g) {
    for (unsigned i = 0; i < g->cfg.images; i++)
        g->images[i].dirty = false;
    for (unsigned i = 0; i < g->cfg.grids; i++) {
        g->grids[i].damaged = false;
        g->grids[i].damageAll = false;
        g->grids[i].dmgCols = 0;
    }
}

static bool resourcesDirty(const graph_t *g) {
    for (unsigned i = 0; i < g->cfg.images; i++) {
        if (g->images[i].dirty)
            return true;
    }
    for (unsigned i = 0; i < g->cfg.grids; i++) {
        if (g->grids[i].damaged)
            return true;
    }
    return false;
}

static uint64_t clockUs(const graph_t *g) {
    return g->cfg.clockUs != NULL ? g->cfg.clockUs() : 0;
}

static void updateLayer(graph_t *g, graph_layer_t *l, const graph_res_t *res,
                        uint64_t nowUs, bool resDirty) {
    graph_paint_t p;
    bool had = l->visible;
    int oy0 = l->by0;
    int oy1 = l->by1;

    paintOf(g, l, nowUs, &p);
    bool visible = p.alpha != 0 && p.cx0 < p.cx1 && p.cy0 < p.cy1 &&
                   l->liveLen >= GRAPH_LIST_HDR && GraphListCount(l->live) > 0;
    float sig[6] = {p.m.a, p.m.b, p.m.c, p.m.d, p.m.e, p.m.f};
    bool changed = !l->known || !sameMatrix(sig, l->sigM) ||
                   !sameClip(&l->liveClip, &l->sigClip) ||
                   p.alpha != l->sigAlpha || l->gen != l->sigGen ||
                   visible != l->sigVisible;

    if (!changed && !(resDirty && visible)) {
        l->paint = p;
        return;
    }
    l->paint = p;
    uint64_t t = clockUs(g);
    /* The bins give the layer's rows too, so the list is walked once. */
    l->nBins = visible ? GraphRasterBin(&p, res, l->live, l->liveLen, l->bins,
                                        (l->cap / 16) + 1)
                       : 0;
    g->prof.binUs += clockUs(g) - t;
    l->binned = true;
    l->visible = l->nBins > 0;
    l->by0 = 0;
    l->by1 = 0;
    for (size_t i = 0; i < l->nBins; i++) {
        if (i == 0 || l->bins[i].y0 < l->by0)
            l->by0 = l->bins[i].y0;
        if (i == 0 || l->bins[i].y1 > l->by1)
            l->by1 = l->bins[i].y1;
    }
    if (changed) {
        if (had)
            markRowsRange(g, oy0, oy1);
        markBounds(g, l);
    } else if (l->visible) {
        markResourceRows(g, l, res);
    }
    memcpy(l->sigM, sig, sizeof(sig));
    l->sigClip = l->liveClip;
    l->sigAlpha = p.alpha;
    l->sigGen = l->gen;
    l->sigVisible = visible;
    l->known = true;
}

static uint64_t *layerProf(graph_t *g, unsigned layer) {
    return &g->prof.layerUs[layer < GRAPH_PROF_LAYERS ? layer
                                                      : GRAPH_PROF_LAYERS - 1];
}

int GraphFramePrepare(graph_t *g, uint64_t nowUs) {
    int rows = 0;

    if (g->blanked)
        return 0;
    g->now = nowUs;
    g->busy = true;
    /* Nothing can differ from the last frame: skip the layers. */
    if (g->settled && g->commitReq == g->commitApplied && !g->fullDamage &&
        !resourcesDirty(g)) {
        if (g->damageLast >= 0) {
            memset(g->damage, 0, g->cfg.height);
            g->damageFirst = -1;
            g->damageLast = -1;
        }
        g->quietFrames++;
        return 0;
    }
    uint64_t t0 = clockUs(g);
    if (g->commitReq != g->commitApplied)
        GraphApplyCommit(g, nowUs);
    uint64_t t1 = clockUs(g);
    uint64_t bin0 = g->prof.binUs;
    g->prof.applyUs += t1 - t0;
    memset(g->damage, 0, g->cfg.height);
    if (g->fullDamage) {
        memset(g->damage, 1, g->cfg.height);
        g->fullDamage = false;
    }
    buildViews(g);
    graph_res_t res = viewsOf(g);
    bool resDirty = resourcesDirty(g);
    for (unsigned i = 0; i < g->cfg.layers; i++)
        updateLayer(g, &g->layers[i], &res, nowUs, resDirty);
    clearResourceDamage(g);
    g->damageFirst = -1;
    g->damageLast = -1;
    for (int y = 0; y < g->cfg.height; y++) {
        if (g->damage[y] == 0)
            continue;
        rows++;
        if (g->damageFirst < 0)
            g->damageFirst = y;
        g->damageLast = y;
    }
    g->settled = nowUs > g->settleUs;
    g->prof.prepareUs += clockUs(g) - t1 - (g->prof.binUs - bin0);
    g->prof.rows += (uint64_t)rows;
    return rows;
}

/* Whether the first record drawn into rows [y0, y1) overwrites all of them,
 * so the strip needs no clearing. */
static bool firstCovers(const graph_t *g, const graph_res_t *res, int y0,
                        int y1) {
    for (unsigned i = 0; i < g->cfg.layers; i++) {
        const graph_layer_t *l = &g->layers[i];
        if (!l->visible || l->by1 <= y0 || l->by0 >= y1)
            continue;
        for (size_t k = 0; k < l->nBins; k++) {
            if (l->bins[k].y1 <= y0 || l->bins[k].y0 >= y1)
                continue;
            return GraphRasterCovers(&l->paint, res,
                                     l->live + ((size_t)l->bins[k].off4 * 4),
                                     g->cfg.width, y0, y1);
        }
    }
    return false;
}

int GraphFrameRender(graph_t *g, const graph_sink_t *sink) {
    const unsigned strips = g->cfg.stripRows;
    graph_res_t res = viewsOf(g);
    int sent = 0;
    unsigned index = 0;
    int y = 0;

    while (y < g->cfg.height) {
        if (g->damage[y] == 0) {
            y++;
            continue;
        }
        int n = 0;
        while (y + n < g->cfg.height && g->damage[y + n] != 0 &&
               (unsigned)n < strips)
            n++;
        uint16_t *buf = g->strip[index++ & 1U];
        graph_strip_t s = {buf, g->cfg.width, y, y + n, g->acc};
        uint64_t t = clockUs(g);
        if (!firstCovers(g, &res, y, y + n))
            GraphRasterClear(&s, 0);
        uint64_t now = clockUs(g);
        g->prof.clearUs += now - t;
        for (unsigned i = 0; i < g->cfg.layers; i++) {
            graph_layer_t *l = &g->layers[i];
            if (!l->visible || l->by1 <= y || l->by0 >= y + n)
                continue;
            if (!l->binned) {
                l->nBins = GraphRasterBin(&l->paint, &res, l->live, l->liveLen,
                                          l->bins, (l->cap / 16) + 1);
                l->binned = true;
                t = clockUs(g);
                g->prof.binUs += t - now;
                now = t;
            }
            GraphRasterBinned(&s, &l->paint, &res, l->live, l->bins, l->nBins);
            t = clockUs(g);
            *layerProf(g, i) += t - now;
            now = t;
        }
        int rc = sink->Send(sink->ctx, y, n, buf);
        g->prof.sendUs += clockUs(g) - now;
        if (rc < 0) {
            g->sendFailed = true;
            return rc;
        }
        sent += n;
        y += n;
    }
    if (sink->Drain != NULL) {
        uint64_t t = clockUs(g);
        int rc = sink->Drain(sink->ctx);
        g->prof.sendUs += clockUs(g) - t;
        if (rc < 0) {
            g->sendFailed = true;
            return rc;
        }
    }
    if (sent > 0 && sink->Done != NULL)
        sink->Done(sink->ctx, g->damageFirst, g->damageLast + 1);
    return sent;
}

void GraphFrameEnd(graph_t *g) {
    g->busy = false;
    g->profShown = g->prof;
    /* A failed send redraws the whole screen; Prepare cleared its damage. */
    if (g->sendFailed) {
        g->fullDamage = true;
        g->sendFailed = false;
    }
    if (g->blanked && g->commitReq != g->commitApplied)
        GraphApplyCommit(g, g->now);
}

int GraphFrame(graph_t *g, uint64_t nowUs, const graph_sink_t *sink) {
    int rows = GraphFramePrepare(g, nowUs);
    int rc = 0;

    if (rows > 0)
        rc = GraphFrameRender(g, sink);
    GraphFrameEnd(g);
    return rows > 0 ? rc : 0;
}

void GraphProfile(const graph_t *g, graph_prof_t *out) { *out = g->profShown; }
