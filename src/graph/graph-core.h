/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The portable core of the graph driver: staged state, commit, layer motion,
 * damage and strip rendering. It holds no lock and reads no clock; callers
 * serialise access and pass the time of every call that needs it. */

typedef struct graph_t graph_t;

typedef struct graph_cfg_t {
    uint16_t width;
    uint16_t height;
    uint8_t layers;
    uint8_t images;
    uint8_t grids;
    uint32_t listBytes; /* each layer's list; 0 after GraphNew if layerBytes */
    uint32_t imageBytes;
    uint32_t gridCells;
    uint8_t stripRows;
    uint16_t extrapolateMs;
    /* Two strips of stripRows * width pixels the sink can send from, or
     * NULL to take them from the engine heap. */
    uint16_t *stripMem[2];
    /* NULL, or `layers` list sizes, one per layer; read by GraphNew only. */
    const uint32_t *layerBytes;
    /* NULL, or a microsecond clock that times the parts of each frame. */
    uint64_t (*clockUs)(void);
} graph_cfg_t;

/* Layers timed apart; a higher layer counts in the last. */
#define GRAPH_PROF_LAYERS 8

/* Microseconds in each part of rendering, summed over all frames. */
typedef struct graph_prof_t {
    uint64_t applyUs;   /* applying commits */
    uint64_t prepareUs; /* the rest of preparing: poses and damage */
    uint64_t binUs;     /* sorting layers' records into row bins */
    uint64_t clearUs;   /* clearing strips no record covers */
    uint64_t layerUs[GRAPH_PROF_LAYERS]; /* rasterizing each layer */
    uint64_t sendUs;                     /* in the sink, with its waits */
    uint64_t rows;                       /* rows rendered */
} graph_prof_t;

/* Where rendered rows go. `Send` waits for the previous send, then starts
 * sending `rows` rows from `y0`. `Drain` waits for the last send. `Done` gets
 * the bounding rows of a frame with damage. Only `Send` is required. */
typedef struct graph_sink_t {
    int (*Send)(void *ctx, int y0, int rows, const uint16_t *px);
    int (*Drain)(void *ctx);
    void (*Done)(void *ctx, int y0, int y1);
    void *ctx;
} graph_sink_t;

/* Allocate everything the configuration asks for, or return NULL. */
graph_t *GraphNew(const graph_cfg_t *cfg);
void GraphFree(graph_t *g);

/* ── Staged state: nothing shows until a commit ──────────────────────────── */

/* Replace the staged list of `layer`. -EINVAL, -ENOSPC, or 0. */
int GraphLayerList(graph_t *g, unsigned layer, const uint8_t *data, size_t len);
int GraphLayerXformSet(graph_t *g, unsigned layer, const char *text,
                       size_t len);
size_t GraphLayerXformGet(const graph_t *g, unsigned layer, char *out,
                          size_t cap);
int GraphLayerOpacitySet(graph_t *g, unsigned layer, const char *text,
                         size_t len);
size_t GraphLayerOpacityGet(const graph_t *g, unsigned layer, char *out,
                            size_t cap);
int GraphLayerClipSet(graph_t *g, unsigned layer, const char *text, size_t len);
size_t GraphLayerClipGet(const graph_t *g, unsigned layer, char *out,
                         size_t cap);

/* Grid size "<cols> <rows> <font>", cells by byte offset, palette lines, and
 * scroll lines. Sizes and scroll return 0 or -errno; cell and palette
 * transfers return the bytes moved. */
int GraphGridSizeSet(graph_t *g, unsigned grid, const char *text, size_t len);
size_t GraphGridSizeGet(const graph_t *g, unsigned grid, char *out, size_t cap);
size_t GraphGridCellBytes(const graph_t *g, unsigned grid);
size_t GraphGridCellsWrite(graph_t *g, unsigned grid, size_t off,
                           const uint8_t *in, size_t n);
size_t GraphGridCellsRead(const graph_t *g, unsigned grid, size_t off,
                          uint8_t *out, size_t n);
int GraphGridPaletteSet(graph_t *g, unsigned grid, const char *text,
                        size_t len);
size_t GraphGridPaletteGet(const graph_t *g, unsigned grid, char *out,
                           size_t cap);
int GraphGridScroll(graph_t *g, unsigned grid, int lines);

/* ── Images: not staged ──────────────────────────────────────────────────── */

/* Size "<width> <height>"; `0 0` releases. -EAGAIN while a frame renders. */
int GraphImageSizeSet(graph_t *g, unsigned image, const char *text, size_t len);
size_t GraphImageSizeGet(const graph_t *g, unsigned image, char *out,
                         size_t cap);
size_t GraphImageBytes(const graph_t *g, unsigned image);
size_t GraphImageWrite(graph_t *g, unsigned image, size_t off,
                       const uint8_t *in, size_t n);
size_t GraphImageRead(const graph_t *g, unsigned image, size_t off,
                      uint8_t *out, size_t n);

/* ── Commit, blank, frames ───────────────────────────────────────────────── */

/* Ask for every staged change to show from the next frame. While blanked the
 * change applies at once, or when the frame in flight ends. Returns the
 * commit's number. */
uint32_t GraphCommit(graph_t *g, uint64_t nowUs);
/* The number of the last commit that has been applied. */
uint32_t GraphCommitApplied(const graph_t *g);

/* `blank on` stops frames and applies a pending commit; `blank off` damages
 * the whole screen. */
void GraphBlank(graph_t *g, bool on, uint64_t nowUs);
bool GraphBlanked(const graph_t *g);

/* Apply a pending commit and compute this frame's damage. Sets the frame
 * busy: image sizes wait until GraphFrameEnd. Returns the damaged row count. */
int GraphFramePrepare(graph_t *g, uint64_t nowUs);
/* Render the damaged rows through `sink`. Returns the rows sent or -errno;
 * after -errno, GraphFrameEnd damages the whole screen. */
int GraphFrameRender(graph_t *g, const graph_sink_t *sink);
void GraphFrameEnd(graph_t *g);
/* The part times and rows as of the last GraphFrameEnd. Times stay zero
 * without a clock. */
void GraphProfile(const graph_t *g, graph_prof_t *out);
/* Prepare, render and end in one call. Returns the rows sent or -errno. */
int GraphFrame(graph_t *g, uint64_t nowUs, const graph_sink_t *sink);

/* The "<width> <height> rgb565 <hz> <layers> <images> <grids>\n" line. */
size_t GraphInfoLine(const graph_t *g, unsigned hz, char *out, size_t cap);
uint16_t GraphWidth(const graph_t *g);
uint16_t GraphHeight(const graph_t *g);
