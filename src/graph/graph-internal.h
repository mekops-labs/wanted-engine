/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "graph-core.h"
#include "graph-raster.h"
#include "graph-xform.h"

#define GRAPH_OPACITY_MAX 100
#define GRAPH_IMAGE_MAX_DIM 4096
#define GRAPH_CELL_BYTES 4

typedef struct graph_rect_t {
    int x, y, w, h;
} graph_rect_t;

typedef struct graph_layer_t {
    uint8_t *live;
    uint8_t *staged;
    uint32_t liveLen;
    uint32_t stagedLen;
    bool listDirty;
    uint32_t gen; /* counts live list swaps */

    graph_xf_t liveXf;
    graph_xf_t stagedXf;
    bool xfDirty;
    graph_pose_t from; /* pose when the live transform became current */
    bool easing;
    uint64_t tCommit;

    uint8_t liveOpacity;
    uint8_t stagedOpacity;
    bool opacityDirty;
    graph_rect_t liveClip;
    graph_rect_t stagedClip;
    bool clipDirty;

    /* What the last frame drew. */
    bool known;
    float sigM[6];
    graph_rect_t sigClip;
    uint8_t sigAlpha;
    uint32_t sigGen;
    bool sigVisible;
    bool visible;
    int bx0, by0, bx1, by1;
    graph_paint_t paint; /* how the last frame drew it */
    graph_bin_t *bins;   /* the rows of each record, for the current paint */
    size_t nBins;
    bool binned;
} graph_layer_t;

typedef struct graph_image_t {
    uint32_t off; /* byte offset in the pool */
    uint16_t w;
    uint16_t h;
    bool dirty;
    uint16_t dirtyW; /* the largest size since the last frame */
    uint16_t dirtyH;
} graph_image_t;

typedef struct graph_grid_t {
    uint16_t cols, rows; /* staged */
    uint8_t font;
    uint32_t off; /* staged offset in cells */
    uint16_t palette[GRAPH_PALETTE_SIZE];
    uint16_t liveCols, liveRows; /* live */
    uint8_t liveFont;
    uint32_t liveOff;
    uint16_t livePalette[GRAPH_PALETTE_SIZE];
    int dirtyR0, dirtyR1; /* staged rows written; R1 < R0 when none */
    /* Rows to damage in the next frame, from the last commit. */
    bool damaged;
    bool damageAll;
    int dmgR0, dmgR1;
    uint16_t dmgCols, dmgRows; /* the larger of the old and new size */
    uint8_t dmgFont;
} graph_grid_t;

struct graph_t {
    graph_cfg_t cfg;
    graph_layer_t *layers;
    graph_image_t *images;
    graph_gridv_t *gridViews;
    graph_img_t *imageViews;
    graph_grid_t *grids;
    uint8_t *imagePool;
    uint8_t *cellsStaged;
    uint8_t *cellsLive;
    uint16_t *glyphsLive; /* glyph index of each live cell */
    uint16_t *strip[2];
    bool ownStrips;
    uint16_t *acc;
    uint8_t *damage; /* one byte per screen row */

    uint32_t commitReq;
    uint32_t commitApplied;
    bool blanked;
    bool fullDamage;
    bool busy;
    uint64_t now;
    int damageFirst; /* bounding rows of this frame's damage */
    int damageLast;
};

/* Apply every staged change. `nowUs` starts motion for new transforms. */
void GraphApplyCommit(graph_t *g, uint64_t nowUs);
/* The pose of a layer at `nowUs`. */
void GraphLayerPose(const graph_t *g, const graph_layer_t *l, uint64_t nowUs,
                    graph_pose_t *out);
