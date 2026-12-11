/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What a board supplies to show `graph` output on a panel. Rows are RGB565
 * pixels, `width` of the screen per row. */
typedef struct graph_sink_ops_t {
    /* Wait for the previous send, then start sending `rows` rows from `y0`.
     * `px` is memory the panel can read by DMA. */
    int (*Send)(void *backing, int y0, int rows, const uint16_t *px);
    /* Return once the last send is out. */
    int (*Drain)(void *backing);
    /* Optional: block until the panel's next tearing-effect signal. */
    int (*WaitFrame)(void *backing);
    /* Optional: switch the panel off or on. */
    int (*Blank)(void *backing, bool on);
    /* Optional: memory for one strip of `bytes` the panel can DMA from, and
     * its release. The engine heap supplies strips when absent. */
    uint16_t *(*StripAlloc)(void *backing, size_t bytes);
    void (*StripFree)(void *backing, uint16_t *strip);
} graph_sink_ops_t;

typedef struct graph_sink_cfg_t {
    uint16_t frameHz; /* 0: the engine's maximum */
    int core;         /* render thread core, -1: any */
    int priority;     /* steps above the wapp threads */
} graph_sink_cfg_t;

/* Attach a strip sink to a registered screen; one without renders into its
 * fb pixels. -ENOENT unknown screen, -EEXIST already attached, -EBUSY an fb
 * observer watches it, -ENOSPC table full, -EINVAL bad arguments. */
int GraphSinkAttach(const char *screen, const graph_sink_ops_t *ops,
                    void *backing, const graph_sink_cfg_t *cfg);

/* Drop every sink. Only valid while no graph instance exists. */
void GraphSinksReset(void);

/* ── Native clients ──────────────────────────────────────────────────────── */

typedef struct graph_client_t graph_client_t;

typedef struct graph_claim_t {
    const char *screen;
    uint8_t layers;
    uint32_t listBytes;
    uint8_t images;
    uint32_t imageBytes;
    uint8_t grids;
    uint32_t gridCells;
    /* Called once, from another thread, when a grant takes the screen over.
     * The client then holds nothing but memory; GraphRelease frees it. */
    void (*Released)(void *arg);
    void *arg;
    /* NULL, or `layers` list sizes, one per layer, in place of listBytes. */
    const uint32_t *layerBytes;
} graph_claim_t;

/* Claim a free screen and start drawing it. NULL with `*err` set: -ENOENT,
 * -EBUSY, -EINVAL for limits or a non-rgb565 screen, -ENOMEM. */
graph_client_t *GraphClaim(const graph_claim_t *claim, int *err);

/* Stop drawing and give the screen back. Tolerates NULL. */
void GraphRelease(graph_client_t *c);

/* Operations of the `graph` tree, by node. Return 0 or -errno (ImageData and
 * GridCells return bytes stored), or -ENODEV after a grant takes the screen.
 * Text arguments use the node formats. */
int GraphClientList(graph_client_t *c, unsigned layer, const void *list,
                    size_t len);
int GraphClientXform(graph_client_t *c, unsigned layer, const char *text);
int GraphClientOpacity(graph_client_t *c, unsigned layer, const char *text);
int GraphClientClip(graph_client_t *c, unsigned layer, const char *text);
/* Returns once the next frame has started. */
int GraphClientCommit(graph_client_t *c);
int GraphClientBlank(graph_client_t *c, bool on);
int GraphClientImageSize(graph_client_t *c, unsigned image, const char *text);
int GraphClientImageData(graph_client_t *c, unsigned image, size_t off,
                         const void *data, size_t len);
int GraphClientGridSize(graph_client_t *c, unsigned grid, const char *text);
int GraphClientGridCells(graph_client_t *c, unsigned grid, size_t off,
                         const void *cells, size_t len);
int GraphClientGridPalette(graph_client_t *c, unsigned grid, const char *text);
int GraphClientGridScroll(graph_client_t *c, unsigned grid, int lines);
