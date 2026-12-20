/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../graph/graph-core.h"
#include "../graph/graph-format.h"
#include "vfs-internal.h"
#include <debug_trace.h>
#include <platform.h>
#include <vfs-drivers.h>
#include <vfs-fb.h>
#include <vfs-graph.h>
#include <vfs.h>
#include <wanted-api.h>
#include <wanted-autoconf.h>
#include <wanted_malloc.h>

/* Graph device driver: /dev/graph/<screen>/..., a retained display list per
 * layer drawn by a render thread. The same instance type serves a wapp grant
 * and a native client. */

static const char id[] = {'G', 'r', 'a', 'p'};

#define GRAPH_MAX_FDS 16
#define NS_PER_SEC 1000000000ULL
#define NS_PER_MS 1000000ULL
#define IDLE_SLEEP_NS (10 * NS_PER_MS)
#define POLL_SLEEP_NS NS_PER_MS
#define STATS_RING 256
#define STATS_LINE_MAX 128
#define TEXT_LINE_MAX 256
#define TEXT_MAX 200
#define LIST_MIN 64
#define LIST_MAX 65536
#define POOL_MAX (16U << 20)
#define CELLS_MAX (1U << 20)
#define RENDER_STACK 8192
#define ID_DIGITS_MAX 3

/* The longest numbered directory: layers/, images/ or grids/. */
#define MAX2_(a, b) ((a) > (b) ? (a) : (b))
#define DIR_IDS_MAX                                                            \
    MAX2_(                                                                     \
        CONFIG_WANTED_GRAPH_MAX_LAYERS,                                        \
        MAX2_(CONFIG_WANTED_GRAPH_MAX_IMAGES, CONFIG_WANTED_GRAPH_MAX_GRIDS))
/* The screen directory lists at most six fixed entries. */
#define DIR_ENTRIES_MAX MAX2_(DIR_IDS_MAX, 7)

#define OPT_SCREENS "screens="
#define OPT_LAYERS "layers="
#define OPT_LIST "list="
#define OPT_IMAGES "images="
#define OPT_IMAGE_BYTES "image_bytes="
#define OPT_GRIDS "grids="
#define OPT_GRID_CELLS "grid_cells="

typedef struct sink_entry_t {
    char screen[FB_NAME_MAX + 1];
    const graph_sink_ops_t *ops;
    void *backing;
    graph_sink_cfg_t cfg;
} sink_entry_t;

static struct {
    sink_entry_t sinks[CONFIG_WANTED_FB_MAX_SCREENS];
    uint8_t count;
} table;

/* One drawing session on a screen. */
typedef struct graph_inst_t {
    char screen[FB_NAME_MAX + 1];
    graph_t *core;
    platform_mutex_t *lock;
    plat_ready_t *ready; /* paces the render thread; a stop raises it */
    plat_thread_t *thread;
    const sink_entry_t *sink;
    graph_sink_t iface;
    fb_owner_t kind;
    volatile bool stop;
    bool detached;  /* under `lock`: a grant took the screen */
    bool yieldDone; /* under `lock`: clientYield no longer touches this */
    unsigned hz;
    uint8_t *pixels; /* headless: the screen's pixels */
    uint32_t stride;
    uint16_t width;
    uint16_t height;
    uint8_t layers, images, grids;
    uint16_t *strips[2];
    /* Counters, under `lock`. */
    uint32_t frames;
    uint32_t skipped;
    uint32_t maxUs;
    uint32_t ring[STATS_RING];
    uint16_t ringPos;
    uint16_t ringCount;
    void (*Released)(void *);
    void *relArg;
} graph_inst_t;

/* ── Sinks ───────────────────────────────────────────────────────────────── */

int GraphSinkAttach(const char *screen, const graph_sink_ops_t *ops,
                    void *backing, const graph_sink_cfg_t *cfg) {
    uint16_t w;
    uint16_t h;
    uint8_t fmt;

    if (screen == NULL || ops == NULL || ops->Send == NULL)
        return -EINVAL;
    if (FbScreenGeometry(screen, &w, &h, &fmt) < 0)
        return -ENOENT;
    for (uint8_t i = 0; i < table.count; i++) {
        if (strcmp(table.sinks[i].screen, screen) == 0)
            return -EEXIST;
    }
    if (table.count >= CONFIG_WANTED_FB_MAX_SCREENS)
        return -ENOSPC;
    int rc = FbScreenSetSink(screen, true);
    if (rc < 0)
        return rc;
    sink_entry_t *e = &table.sinks[table.count++];
    memset(e, 0, sizeof(*e));
    strncpy(e->screen, screen, FB_NAME_MAX);
    e->ops = ops;
    e->backing = backing;
    if (cfg != NULL)
        e->cfg = *cfg;
    else
        e->cfg.core = -1;
    return 0;
}

void GraphSinksReset(void) {
    for (uint8_t i = 0; i < table.count; i++)
        FbScreenSetSink(table.sinks[i].screen, false);
    memset(&table, 0, sizeof(table));
}

static const sink_entry_t *findSink(const char *screen) {
    for (uint8_t i = 0; i < table.count; i++) {
        if (strcmp(table.sinks[i].screen, screen) == 0)
            return &table.sinks[i];
    }
    return NULL;
}

static int deviceSend(void *ctx, int y0, int rows, const uint16_t *px) {
    const graph_inst_t *in = ctx;
    return in->sink->ops->Send(in->sink->backing, y0, rows, px);
}

static int deviceDrain(void *ctx) {
    const graph_inst_t *in = ctx;
    return in->sink->ops->Drain != NULL
               ? in->sink->ops->Drain(in->sink->backing)
               : 0;
}

static int headlessSend(void *ctx, int y0, int rows, const uint16_t *px) {
    const graph_inst_t *in = ctx;
    for (int r = 0; r < rows; r++)
        memcpy(in->pixels + ((size_t)(y0 + r) * in->stride),
               px + ((size_t)r * in->width), (size_t)in->width * 2);
    return 0;
}

static void headlessDone(void *ctx, int y0, int y1) {
    const graph_inst_t *in = ctx;
    FbScreenPublish(in->screen, 0, (uint16_t)y0, in->width,
                    (uint16_t)(y1 - y0));
}

/* ── Frames ──────────────────────────────────────────────────────────────── */

static uint64_t nowNs(void) {
    plat_timestamp_t t = 0;
    PlatformClockGetTime(PLAT_CLOCKID_MONOTONIC, &t);
    return t;
}

#ifdef CONFIG_WANTED_GRAPH_PROF
#define PROF_LINE_MAX 512
static uint64_t clockUs(void) { return nowNs() / 1000U; }
#define PROF_CLOCK clockUs
#else
#define PROF_CLOCK NULL
#endif

/* Sleep up to `ns`, at least a millisecond; a stop ends it early. */
static void waitNs(graph_inst_t *in, uint64_t ns) {
    if (ns < POLL_SLEEP_NS)
        ns = POLL_SLEEP_NS;
    PlatformReadyWait(in->ready, (int64_t)ns);
}

static void recordFrame(graph_inst_t *in, uint32_t us) {
    in->frames++;
    if (us > in->maxUs)
        in->maxUs = us;
    in->ring[in->ringPos] = us;
    in->ringPos = (uint16_t)((in->ringPos + 1) % STATS_RING);
    if (in->ringCount < STATS_RING)
        in->ringCount++;
}

static int cmpU32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static uint32_t p95Us(const graph_inst_t *in) {
    uint32_t tmp[STATS_RING];
    uint32_t idx;
    if (in->ringCount == 0)
        return 0;
    memcpy(tmp, in->ring, sizeof(uint32_t) * in->ringCount);
    qsort(tmp, in->ringCount, sizeof(uint32_t), cmpU32);
    idx = (uint32_t)in->ringCount * 95U / 100U;
    return tmp[idx < in->ringCount ? idx : in->ringCount - 1U];
}

static bool blankedNow(graph_inst_t *in) {
    PlatformMutexLock(in->lock);
    bool b = GraphBlanked(in->core);
    PlatformMutexUnlock(in->lock);
    return b;
}

static void *renderMain(void *arg) {
    graph_inst_t *in = arg;
    uint64_t period = NS_PER_SEC / (in->hz > 0 ? in->hz : 1);
    if (period == 0)
        period = 1;
    uint64_t next = nowNs();

    while (!in->stop) {
        if (blankedNow(in)) {
            waitNs(in, IDLE_SLEEP_NS);
            next = nowNs();
            continue;
        }
        if (in->sink != NULL && in->sink->ops->WaitFrame != NULL) {
            in->sink->ops->WaitFrame(in->sink->backing);
        } else {
            uint64_t now = nowNs();
            uint64_t wait = next > now ? next - now : 0;
            waitNs(in, wait < period ? wait : period);
        }
        if (in->stop)
            break;
        uint64_t t0 = nowNs();
        PlatformMutexLock(in->lock);
        int rows = GraphFramePrepare(in->core, t0 / 1000);
        PlatformMutexUnlock(in->lock);
        if (rows > 0)
            GraphFrameRender(in->core, &in->iface);
        uint64_t t1 = nowNs();
        PlatformMutexLock(in->lock);
        GraphFrameEnd(in->core);
        if (rows > 0)
            recordFrame(in, (uint32_t)((t1 - t0) / 1000));
        next += period;
        if (t1 > next) {
            uint64_t missed = ((t1 - next) / period) + 1;
            in->skipped += (uint32_t)missed;
            next += missed * period;
        }
        PlatformMutexUnlock(in->lock);
    }
    return NULL;
}

/* ── Instances ───────────────────────────────────────────────────────────── */

static void freeInst(graph_inst_t *in) {
    if (in == NULL)
        return;
    GraphFree(in->core);
    for (int i = 0; i < 2; i++) {
        if (in->strips[i] != NULL && in->sink != NULL &&
            in->sink->ops->StripFree != NULL)
            in->sink->ops->StripFree(in->sink->backing, in->strips[i]);
    }
    PlatformMutexFree(in->lock);
    PlatformReadyFree(in->ready);
    WantedFree(in);
}

/* The caller that takes the handle under `lock` joins it. */
static void stopThread(graph_inst_t *in) {
    PlatformMutexLock(in->lock);
    plat_thread_t *t = in->thread;
    in->thread = NULL;
    PlatformMutexUnlock(in->lock);
    in->stop = true;
    PlatformReadyStop(in->ready);
    PlatformThreadJoin(t);
}

typedef struct inst_cfg_t {
    const char *screen;
    uint8_t layers;
    uint32_t listBytes;
    const uint32_t *layerBytes; /* NULL, or one list size per layer */
    uint8_t images;
    uint32_t imageBytes;
    uint8_t grids;
    uint32_t gridCells;
} inst_cfg_t;

static int checkCfg(const inst_cfg_t *c) {
    if (c->layers < 1 || c->layers > CONFIG_WANTED_GRAPH_MAX_LAYERS ||
        c->images > CONFIG_WANTED_GRAPH_MAX_IMAGES ||
        c->grids > CONFIG_WANTED_GRAPH_MAX_GRIDS || c->imageBytes > POOL_MAX ||
        c->gridCells > CELLS_MAX)
        return -EINVAL;
    if (c->layerBytes != NULL) {
        for (unsigned i = 0; i < c->layers; i++) {
            if (c->layerBytes[i] < LIST_MIN || c->layerBytes[i] > LIST_MAX)
                return -EINVAL;
        }
    } else if (c->listBytes < LIST_MIN || c->listBytes > LIST_MAX) {
        return -EINVAL;
    }
    if ((c->images > 0 && c->imageBytes == 0) ||
        (c->grids > 0 && c->gridCells == 0))
        return -EINVAL;
    return 0;
}

static unsigned frameHz(const sink_entry_t *sink) {
    unsigned hz = CONFIG_WANTED_GRAPH_FRAME_HZ;
    if (sink != NULL && sink->cfg.frameHz != 0 && sink->cfg.frameHz < hz)
        hz = sink->cfg.frameHz;
    return hz;
}

/* Build an instance for `c`; the screen is not claimed yet. */
static int newInst(const inst_cfg_t *c, graph_inst_t **out) {
    uint16_t w;
    uint16_t h;
    uint8_t fmt;
    int rc = checkCfg(c);

    if (rc < 0)
        return rc;
    rc = FbScreenGeometry(c->screen, &w, &h, &fmt);
    if (rc < 0)
        return rc;
    if (fmt != FB_FORMAT_RGB565)
        return -EINVAL;
    graph_inst_t *in = WantedMalloc(sizeof(*in));
    if (in == NULL)
        return -ENOMEM;
    memset(in, 0, sizeof(*in));
    strncpy(in->screen, c->screen, FB_NAME_MAX);
    in->sink = findSink(c->screen);
    in->width = w;
    in->height = h;
    in->layers = c->layers;
    in->images = c->images;
    in->grids = c->grids;
    in->hz = frameHz(in->sink);
    in->lock = PlatformMutexNew();
    in->ready = PlatformReadyNew();
    if (in->lock == NULL || in->ready == NULL) {
        freeInst(in);
        return -ENOMEM;
    }
    graph_cfg_t cfg = {w,
                       h,
                       c->layers,
                       c->images,
                       c->grids,
                       c->listBytes,
                       c->imageBytes,
                       c->gridCells,
                       CONFIG_WANTED_GRAPH_STRIP_ROWS,
                       CONFIG_WANTED_GRAPH_EXTRAPOLATE_MS,
                       {NULL, NULL},
                       c->layerBytes,
                       PROF_CLOCK};
    if (in->sink != NULL && in->sink->ops->StripAlloc != NULL) {
        size_t bytes = (size_t)w * CONFIG_WANTED_GRAPH_STRIP_ROWS * 2;
        for (int i = 0; i < 2; i++) {
            in->strips[i] = in->sink->ops->StripAlloc(in->sink->backing, bytes);
            cfg.stripMem[i] = in->strips[i];
            if (in->strips[i] == NULL) {
                freeInst(in);
                return -ENOMEM;
            }
        }
    }
    in->core = GraphNew(&cfg);
    if (in->core == NULL) {
        freeInst(in);
        return -ENOMEM;
    }
    if (in->sink != NULL) {
        in->iface.Send = deviceSend;
        in->iface.Drain = deviceDrain;
    } else {
        in->pixels = FbScreenPixelsRw(c->screen, &in->stride);
        if (in->pixels == NULL) {
            freeInst(in);
            return -EINVAL;
        }
        in->iface.Send = headlessSend;
        in->iface.Done = headlessDone;
    }
    in->iface.ctx = in;
    *out = in;
    return 0;
}

static int startInst(graph_inst_t *in) {
    plat_thread_cfg_t tc = {"graph", in->sink != NULL ? in->sink->cfg.core : -1,
                            in->sink != NULL ? in->sink->cfg.priority : 0,
                            RENDER_STACK};
    in->thread = PlatformThreadStart(renderMain, in, &tc);
    return in->thread != NULL ? 0 : -ENOMEM;
}

/* ── Native clients ──────────────────────────────────────────────────────── */

struct graph_client_t {
    graph_inst_t *in;
};

/* A grant took the screen: stop drawing and tell the client. `in` may be
 * freed once yieldDone is set, so the callback is copied out first. */
static void clientYield(void *arg) {
    graph_inst_t *in = arg;
    PlatformMutexLock(in->lock);
    in->detached = true;
    PlatformMutexUnlock(in->lock);
    stopThread(in);
    PlatformMutexLock(in->lock);
    void (*released)(void *) = in->Released;
    void *relArg = in->relArg;
    in->yieldDone = true;
    PlatformMutexUnlock(in->lock);
    if (released != NULL)
        released(relArg);
}

/* Give the screen back. When a grant took it first, its clientYield is
 * running or about to; wait for it before `in` is freed. */
static void clientRelease(graph_inst_t *in) {
    if (FbScreenRelease(in->screen, FB_OWNER_NATIVE))
        return;
    for (;;) {
        PlatformMutexLock(in->lock);
        bool done = in->yieldDone;
        PlatformMutexUnlock(in->lock);
        if (done)
            return;
        PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC, POLL_SLEEP_NS, 0);
    }
}

graph_client_t *GraphClaim(const graph_claim_t *claim, int *err) {
    int dummy;
    int *e = err != NULL ? err : &dummy;
    inst_cfg_t c = {claim->screen,     claim->layers,   claim->listBytes,
                    claim->layerBytes, claim->images,   claim->imageBytes,
                    claim->grids,      claim->gridCells};
    graph_inst_t *in = NULL;

    *e = newInst(&c, &in);
    if (*e < 0)
        return NULL;
    graph_client_t *cl = WantedMalloc(sizeof(*cl));
    if (cl == NULL) {
        freeInst(in);
        *e = -ENOMEM;
        return NULL;
    }
    cl->in = in;
    in->kind = FB_OWNER_NATIVE;
    *e = FbScreenClaim(in->screen, FB_OWNER_NATIVE, in->sink == NULL,
                       clientYield, in);
    if (*e == 0) {
        /* A grant may take the screen before this; then nothing starts and
         * the client is not called back for a claim that failed. */
        PlatformMutexLock(in->lock);
        if (in->detached) {
            *e = -EBUSY;
        } else {
            *e = startInst(in);
            if (*e == 0) {
                in->Released = claim->Released;
                in->relArg = claim->arg;
            }
        }
        PlatformMutexUnlock(in->lock);
        if (*e < 0)
            clientRelease(in);
    }
    if (*e < 0) {
        freeInst(in);
        WantedFree(cl);
        return NULL;
    }
    return cl;
}

void GraphRelease(graph_client_t *c) {
    if (c == NULL)
        return;
    graph_inst_t *in = c->in;
    stopThread(in);
    clientRelease(in);
    freeInst(in);
    WantedFree(c);
}

/* Run `op` on the client's core under its lock. */
#define CLIENT_OP(c, expr)                                                     \
    do {                                                                       \
        graph_inst_t *in_ = (c)->in;                                           \
        int rc_;                                                               \
        PlatformMutexLock(in_->lock);                                          \
        rc_ = in_->detached ? -ENODEV : (expr);                                \
        PlatformMutexUnlock(in_->lock);                                        \
        return rc_;                                                            \
    } while (0)

int GraphClientList(graph_client_t *c, unsigned layer, const void *list,
                    size_t len) {
    if (layer >= c->in->layers)
        return -EINVAL;
    CLIENT_OP(c, GraphLayerList(in_->core, layer, list, len));
}

int GraphClientXform(graph_client_t *c, unsigned layer, const char *text) {
    if (layer >= c->in->layers)
        return -EINVAL;
    CLIENT_OP(c, GraphLayerXformSet(in_->core, layer, text, strlen(text)));
}

int GraphClientOpacity(graph_client_t *c, unsigned layer, const char *text) {
    if (layer >= c->in->layers)
        return -EINVAL;
    CLIENT_OP(c, GraphLayerOpacitySet(in_->core, layer, text, strlen(text)));
}

int GraphClientClip(graph_client_t *c, unsigned layer, const char *text) {
    if (layer >= c->in->layers)
        return -EINVAL;
    CLIENT_OP(c, GraphLayerClipSet(in_->core, layer, text, strlen(text)));
}

int GraphClientBlank(graph_client_t *c, bool on) {
    graph_inst_t *in = c->in;
    int rc = 0;
    PlatformMutexLock(in->lock);
    if (in->detached) {
        rc = -ENODEV;
    } else {
        GraphBlank(in->core, on, nowNs() / 1000);
        if (in->sink != NULL && in->sink->ops->Blank != NULL)
            rc = in->sink->ops->Blank(in->sink->backing, on);
    }
    PlatformMutexUnlock(in->lock);
    return rc;
}

/* Wait until commit `seq` is applied, or the instance goes away. */
static int waitCommit(graph_inst_t *in, uint32_t seq, int wakeFd) {
    for (;;) {
        PlatformMutexLock(in->lock);
        bool done = in->detached || GraphCommitApplied(in->core) >= seq;
        PlatformMutexUnlock(in->lock);
        if (done)
            return 0;
        if (PlatformWakeRaised(wakeFd) || in->stop)
            return -EINTR;
        if (PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC, POLL_SLEEP_NS, 0) ==
            -EINTR)
            return -EINTR;
    }
}

static int commitInst(graph_inst_t *in, int wakeFd) {
    PlatformMutexLock(in->lock);
    if (in->detached) {
        PlatformMutexUnlock(in->lock);
        return -ENODEV;
    }
    uint32_t seq = GraphCommit(in->core, nowNs() / 1000);
    bool blanked = GraphBlanked(in->core);
    PlatformMutexUnlock(in->lock);
    return blanked ? 0 : waitCommit(in, seq, wakeFd);
}

int GraphClientCommit(graph_client_t *c) { return commitInst(c->in, -1); }

int GraphClientImageSize(graph_client_t *c, unsigned image, const char *text) {
    graph_inst_t *in = c->in;
    int rc;
    if (image >= in->images)
        return -EINVAL;
    do {
        PlatformMutexLock(in->lock);
        rc = in->detached
                 ? -ENODEV
                 : GraphImageSizeSet(in->core, image, text, strlen(text));
        PlatformMutexUnlock(in->lock);
        if (rc == -EAGAIN)
            PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC, POLL_SLEEP_NS, 0);
    } while (rc == -EAGAIN);
    return rc;
}

int GraphClientImageData(graph_client_t *c, unsigned image, size_t off,
                         const void *data, size_t len) {
    if (image >= c->in->images)
        return -EINVAL;
    CLIENT_OP(c, (int)GraphImageWrite(in_->core, image, off, data, len));
}

int GraphClientGridSize(graph_client_t *c, unsigned grid, const char *text) {
    if (grid >= c->in->grids)
        return -EINVAL;
    CLIENT_OP(c, GraphGridSizeSet(in_->core, grid, text, strlen(text)));
}

int GraphClientGridCells(graph_client_t *c, unsigned grid, size_t off,
                         const void *cells, size_t len) {
    if (grid >= c->in->grids)
        return -EINVAL;
    CLIENT_OP(c, (int)GraphGridCellsWrite(in_->core, grid, off, cells, len));
}

int GraphClientGridPalette(graph_client_t *c, unsigned grid, const char *text) {
    if (grid >= c->in->grids)
        return -EINVAL;
    CLIENT_OP(c, GraphGridPaletteSet(in_->core, grid, text, strlen(text)));
}

int GraphClientGridScroll(graph_client_t *c, unsigned grid, int lines) {
    if (grid >= c->in->grids)
        return -EINVAL;
    CLIENT_OP(c, GraphGridScroll(in_->core, grid, lines));
}

/* ── Grant parsing ───────────────────────────────────────────────────────── */

typedef struct grant_t {
    char screen[FB_NAME_MAX + 1];
    uint32_t layers, images, imageBytes, grids, gridCells;
    uint32_t list[CONFIG_WANTED_GRAPH_MAX_LAYERS]; /* `lists` sizes */
    unsigned lists;
    unsigned seen;
} grant_t;

enum {
    SEEN_SCREENS = 1,
    SEEN_LAYERS = 2,
    SEEN_LIST = 4,
    SEEN_IMAGES = 8,
    SEEN_IMAGE_BYTES = 16,
    SEEN_GRIDS = 32,
    SEEN_GRID_CELLS = 64
};

static bool parseNum(const char *s, size_t len, uint32_t *out) {
    uint64_t v = 0;
    if (len == 0 || len > 10)
        return false;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > UINT32_MAX)
        return false;
    *out = (uint32_t)v;
    return true;
}

/* The grant field a numeric option names, or NULL; the caller writes it. */
// cppcheck-suppress constParameterPointer
static uint32_t *numberField(grant_t *g, const char *key, unsigned *bit) {
    static const struct {
        const char *key;
        unsigned bit;
    } keys[] = {
        {OPT_LAYERS, SEEN_LAYERS},           {OPT_IMAGES, SEEN_IMAGES},
        {OPT_IMAGE_BYTES, SEEN_IMAGE_BYTES}, {OPT_GRIDS, SEEN_GRIDS},
        {OPT_GRID_CELLS, SEEN_GRID_CELLS},
    };
    uint32_t *fields[] = {&g->layers, &g->images, &g->imageBytes, &g->grids,
                          &g->gridCells};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (strcmp(keys[i].key, key) == 0) {
            *bit = keys[i].bit;
            return fields[i];
        }
    }
    return NULL;
}

/* `list=`: one size for every layer, or one per layer separated by '/'. */
static bool takeLists(grant_t *g, const char *v, size_t len) {
    const char *end = v + len;

    if ((g->seen & SEEN_LIST) != 0)
        return false;
    g->seen |= SEEN_LIST;
    for (;;) {
        const char *s = memchr(v, '/', (size_t)(end - v));
        const char *e = s != NULL ? s : end;
        if (g->lists == CONFIG_WANTED_GRAPH_MAX_LAYERS ||
            !parseNum(v, (size_t)(e - v), &g->list[g->lists]))
            return false;
        g->lists++;
        if (s == NULL)
            return true;
        v = s + 1;
    }
}

/* Take one `key=value` option; false for an unknown, repeated or bad one. */
static bool takeOption(grant_t *g, const char *p, size_t len) {
    const char *eq = memchr(p, '=', len);
    char key[16];
    unsigned bit = 0;

    if (eq == NULL || (size_t)(eq - p) + 1 >= sizeof(key))
        return false;
    memcpy(key, p, (size_t)(eq - p) + 1);
    key[(eq - p) + 1] = '\0';
    const char *value = eq + 1;
    size_t vlen = len - (size_t)(value - p);
    if (strcmp(key, OPT_SCREENS) == 0) {
        if ((g->seen & SEEN_SCREENS) != 0 || vlen == 0 || vlen > FB_NAME_MAX)
            return false;
        memcpy(g->screen, value, vlen);
        g->screen[vlen] = '\0';
        g->seen |= SEEN_SCREENS;
        return true;
    }
    if (strcmp(key, OPT_LIST) == 0)
        return takeLists(g, value, vlen);
    uint32_t *field = numberField(g, key, &bit);
    if (field == NULL || (g->seen & bit) != 0)
        return false;
    g->seen |= bit;
    return parseNum(value, vlen, field);
}

static int parseGrant(grant_t *g, const char *options) {
    const char *p = options;

    memset(g, 0, sizeof(*g));
    if (options == NULL || *options == '\0')
        return -EINVAL;
    for (;;) {
        const char *end = p;
        while (*end != '\0' && *end != ',')
            end++;
        if (!takeOption(g, p, (size_t)(end - p)))
            return -EINVAL;
        if (*end == '\0')
            break;
        p = end + 1;
    }
    if ((g->seen & (SEEN_SCREENS | SEEN_LAYERS | SEEN_LIST)) !=
        (SEEN_SCREENS | SEEN_LAYERS | SEEN_LIST))
        return -EINVAL;
    if (g->layers > UINT8_MAX || g->images > UINT8_MAX || g->grids > UINT8_MAX)
        return -EINVAL;
    if (g->lists != 1 && g->lists != g->layers)
        return -EINVAL;
    return 0;
}

/* ── The tree ────────────────────────────────────────────────────────────── */

enum {
    N_ROOT,
    N_SCREEN,
    N_INFO,
    N_CTL,
    N_STATS,
    N_PROF,
    N_LAYERS,
    N_LAYER,
    N_LIST,
    N_XFORM,
    N_OPACITY,
    N_CLIP,
    N_IMAGES,
    N_IMAGE,
    N_ISIZE,
    N_IDATA,
    N_GRIDS,
    N_GRID,
    N_GSIZE,
    N_CELLS,
    N_PALETTE,
    N_GCTL
};

struct graph_fd_t {
    bool used;
    uint8_t node;
    uint8_t idx;
    bool nonblock;
    uint32_t offset;
#ifdef CONFIG_WANTED_GRAPH_PROF
    graph_prof_t prof; /* taken when a read of `prof` starts */
#endif
};

struct vfs_driver_ctx_t {
    graph_inst_t *in;
    int wakeFd;
    struct graph_fd_t fds[GRAPH_MAX_FDS];
};

/* The next path component: `*p` moves past it and its slash. */
static bool nextToken(const char **p, char *out, size_t cap) {
    const char *s = *p;
    size_t n = 0;
    while (*s == '/')
        s++;
    if (*s == '\0')
        return false;
    while (s[n] != '\0' && s[n] != '/')
        n++;
    if (n >= cap)
        n = cap - 1;
    memcpy(out, s, n);
    out[n] = '\0';
    s += n;
    while (*s != '\0' && *s != '/')
        s++;
    while (*s == '/')
        s++;
    *p = s;
    return true;
}

/* A canonical decimal below `count`, or -1. */
static int parseIndex(const char *s, unsigned count) {
    size_t n = strlen(s);
    uint32_t v = 0;
    if (n == 0 || n > ID_DIGITS_MAX || (n > 1 && s[0] == '0') ||
        !parseNum(s, n, &v) || v >= count)
        return -1;
    return (int)v;
}

/* The directory node of a layers, images or grids tree: the node after it
 * is one entry of that tree. */
static uint8_t dirNode(char kind) {
    if (kind == 'l')
        return N_LAYERS;
    return kind == 'i' ? N_IMAGES : N_GRIDS;
}

static int resolveLeaf(const graph_inst_t *in, const char *dir, const char *p,
                       uint8_t *node, uint8_t *idx) {
    char leaf[24];
    char num[8];
    unsigned count;
    int n;

    if (strcmp(dir, "layers") == 0) {
        count = in->layers;
    } else if (strcmp(dir, "images") == 0) {
        count = in->images;
    } else {
        count = in->grids;
    }
    if (count == 0)
        return -ENOENT;
    if (!nextToken(&p, num, sizeof(num))) {
        *node = dirNode(dir[0]);
        *idx = 0;
        return 0;
    }
    n = parseIndex(num, count);
    if (n < 0)
        return -ENOENT;
    *idx = (uint8_t)n;
    if (!nextToken(&p, leaf, sizeof(leaf))) {
        *node = dirNode(dir[0]) + 1;
        return 0;
    }
    if (nextToken(&p, num, sizeof(num)))
        return -ENOENT;
    static const struct {
        const char *name;
        uint8_t node;
        char dir;
    } leaves[] = {
        {"list", N_LIST, 'l'},       {"xform", N_XFORM, 'l'},
        {"opacity", N_OPACITY, 'l'}, {"clip", N_CLIP, 'l'},
        {"size", N_ISIZE, 'i'},      {"data", N_IDATA, 'i'},
        {"size", N_GSIZE, 'g'},      {"cells", N_CELLS, 'g'},
        {"palette", N_PALETTE, 'g'}, {"ctl", N_GCTL, 'g'},
    };
    for (size_t i = 0; i < sizeof(leaves) / sizeof(leaves[0]); i++) {
        if (leaves[i].dir == dir[0] && strcmp(leaves[i].name, leaf) == 0) {
            *node = leaves[i].node;
            return 0;
        }
    }
    return -ENOENT;
}

static int resolve(const graph_inst_t *in, const char *path, uint8_t *node,
                   uint8_t *idx) {
    char tok[FB_NAME_MAX + 2];
    const char *p = path;

    *idx = 0;
    if (!nextToken(&p, tok, sizeof(tok))) {
        *node = N_ROOT;
        return 0;
    }
    if (strcmp(tok, in->screen) != 0)
        return -ENOENT;
    if (!nextToken(&p, tok, sizeof(tok))) {
        *node = N_SCREEN;
        return 0;
    }
    static const struct {
        const char *name;
        uint8_t node;
    } flat[] = {
        {"info", N_INFO},
        {"ctl", N_CTL},
        {"stats", N_STATS},
#ifdef CONFIG_WANTED_GRAPH_PROF
        {"prof", N_PROF},
#endif
    };
    for (size_t i = 0; i < sizeof(flat) / sizeof(flat[0]); i++) {
        if (strcmp(tok, flat[i].name) == 0) {
            char extra[4];
            *node = flat[i].node;
            return nextToken(&p, extra, sizeof(extra)) ? -ENOENT : 0;
        }
    }
    if (strcmp(tok, "layers") == 0 || strcmp(tok, "images") == 0 ||
        strcmp(tok, "grids") == 0)
        return resolveLeaf(in, tok, p, node, idx);
    return -ENOENT;
}

/* ── Driver lifecycle ────────────────────────────────────────────────────── */

static int _Destroy(struct vfs_driver_t *d);
static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags);
static int _Close(vfs_driver_ctx_t d, int fd);
static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *stat);
static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte);
static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte);
static int _Seek(vfs_driver_ctx_t d, int fd, long off, vfs_whence_t whence,
                 long *pos);
static void _SetWake(vfs_driver_ctx_t d, int fd);
static int _SetFlags(vfs_driver_ctx_t d, int fd, vfs_oflags_t flags);
static int _Poll(vfs_driver_ctx_t d, int fd, uint32_t *avail);
static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed);

vfs_driver_t *VfsGraphInit(const wapp_t *wapp, const char *options) {
    grant_t g;
    graph_inst_t *in = NULL;
    (void)wapp;

    if (parseGrant(&g, options) < 0) {
        DEBUG_TRACE("graph grant is malformed");
        return NULL;
    }
    inst_cfg_t c = {g.screen,          (uint8_t)g.layers,
                    g.list[0],         g.lists > 1 ? g.list : NULL,
                    (uint8_t)g.images, g.imageBytes,
                    (uint8_t)g.grids,  g.gridCells};
    int rc = newInst(&c, &in);
    if (rc < 0) {
        DEBUG_TRACE("graph grant on %s failed: %d", g.screen, rc);
        return NULL;
    }

    vfs_driver_t *driver = WantedMalloc(sizeof(*driver));
    struct vfs_driver_ctx_t *ctx = WantedMalloc(sizeof(*ctx));
    if (driver == NULL || ctx == NULL) {
        DEBUG_TRACE("graph grant on %s failed: %d", g.screen, -ENOMEM);
        WantedFree(driver);
        WantedFree(ctx);
        freeInst(in);
        return NULL;
    }
    memset(ctx, 0, sizeof(*ctx));
    memset(driver, 0, sizeof(*driver));
    ctx->in = in;
    ctx->wakeFd = -1;
    in->kind = FB_OWNER_GRAPH;
    driver->bytesId = *(const uint32_t *)(id);
    driver->filetype = VFS_FILETYPE_DIRECTORY;
    driver->ctx = ctx;
    driver->Destroy = _Destroy;
    driver->Open = _Open;
    driver->Close = _Close;
    driver->Stat = _Stat;
    driver->Read = _Read;
    driver->Write = _Write;
    driver->Seek = _Seek;
    driver->SetWake = _SetWake;
    driver->SetFlags = _SetFlags;
    driver->Poll = _Poll;
    driver->ReadDir = _ReadDir;

    rc =
        FbScreenClaim(in->screen, FB_OWNER_GRAPH, in->sink == NULL, NULL, NULL);
    if (rc < 0) {
        DEBUG_TRACE("graph claim on %s failed: %d", g.screen, rc);
        freeInst(in);
        WantedFree(ctx);
        WantedFree(driver);
        return NULL;
    }
    rc = startInst(in);
    if (rc < 0) {
        DEBUG_TRACE("graph start on %s failed: %d", g.screen, rc);
        FbScreenRelease(in->screen, FB_OWNER_GRAPH);
        freeInst(in);
        WantedFree(ctx);
        WantedFree(driver);
        return NULL;
    }
    return driver;
}

static int _Destroy(struct vfs_driver_t *d) {
    struct vfs_driver_ctx_t *ctx = d->ctx;
    if (ctx != NULL) {
        stopThread(ctx->in);
        FbScreenRelease(ctx->in->screen, FB_OWNER_GRAPH);
        freeInst(ctx->in);
    }
    WantedFree(ctx);
    WantedFree(d);
    return 0;
}

/* ── FS operations ───────────────────────────────────────────────────────── */

static struct graph_fd_t *fdAt(vfs_driver_ctx_t d, int fd) {
    if (fd < 0 || fd >= GRAPH_MAX_FDS || !d->fds[fd].used)
        return NULL;
    return &d->fds[fd];
}

static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags) {
    uint8_t node;
    uint8_t idx;
    int rc = resolve(d->in, path != NULL ? path : "", &node, &idx);
    if (rc < 0)
        return rc;
    for (int i = 0; i < GRAPH_MAX_FDS; i++) {
        if (!d->fds[i].used) {
            memset(&d->fds[i], 0, sizeof(d->fds[i]));
            d->fds[i].used = true;
            d->fds[i].node = node;
            d->fds[i].idx = idx;
            d->fds[i].nonblock = (flags & VFS_O_NONBLOCK) != 0;
            return i;
        }
    }
    return -EMFILE;
}

static int _Close(vfs_driver_ctx_t d, int fd) {
    struct graph_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    memset(f, 0, sizeof(*f));
    return 0;
}

static bool isDir(uint8_t node) {
    return node == N_ROOT || node == N_SCREEN || node == N_LAYERS ||
           node == N_LAYER || node == N_IMAGES || node == N_IMAGE ||
           node == N_GRIDS || node == N_GRID;
}

static size_t dataSize(const graph_inst_t *in, const struct graph_fd_t *f) {
    if (f->node == N_IDATA)
        return GraphImageBytes(in->core, f->idx);
    if (f->node == N_CELLS)
        return GraphGridCellBytes(in->core, f->idx);
    return 0;
}

static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *s) {
    const struct graph_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    memset(s, 0, sizeof(*s));
    s->dev = *(const uint32_t *)(id);
    s->filetype =
        isDir(f->node) ? VFS_FILETYPE_DIRECTORY : VFS_FILETYPE_CHARACTER_DEVICE;
    PlatformMutexLock(d->in->lock);
    s->size = dataSize(d->in, f);
    PlatformMutexUnlock(d->in->lock);
    return 0;
}

/* Serve `line` from the descriptor's offset. */
static int readLine(struct graph_fd_t *f, const char *line, size_t len,
                    void *buf, size_t nbyte) {
    if (f->offset >= len)
        return 0;
    size_t n = len - f->offset;
    if (n > nbyte)
        n = nbyte;
    memcpy(buf, line + f->offset, n);
    f->offset += (uint32_t)n;
    return (int)n;
}

static int readStats(graph_inst_t *in, struct graph_fd_t *f, void *buf,
                     size_t nbyte) {
    char line[STATS_LINE_MAX];
    PlatformMutexLock(in->lock);
    int n = snprintf(line, sizeof(line),
                     "frames %u skipped %u render_p95_us %u frame_max_us %u\n",
                     (unsigned)in->frames, (unsigned)in->skipped,
                     (unsigned)p95Us(in), (unsigned)in->maxUs);
    PlatformMutexUnlock(in->lock);
    return n < 0 ? 0 : readLine(f, line, (size_t)n, buf, nbyte);
}

#ifdef CONFIG_WANTED_GRAPH_PROF
static unsigned long long ull(uint64_t v) { return (unsigned long long)v; }

/* Every read of one open serves the line of the snapshot its first took. */
static int readProf(graph_inst_t *in, struct graph_fd_t *f, void *buf,
                    size_t nbyte) {
    char line[PROF_LINE_MAX];
    const graph_prof_t *p = &f->prof;
    if (f->offset == 0) {
        PlatformMutexLock(in->lock);
        GraphProfile(in->core, &f->prof);
        PlatformMutexUnlock(in->lock);
    }
    int n = snprintf(line, sizeof(line),
                     "apply_us %llu prepare_us %llu bin_us %llu clear_us %llu "
                     "send_us %llu rows %llu layer_us",
                     ull(p->applyUs), ull(p->prepareUs), ull(p->binUs),
                     ull(p->clearUs), ull(p->sendUs), ull(p->rows));
    for (unsigned i = 0;
         i < GRAPH_PROF_LAYERS && n > 0 && (size_t)n < sizeof(line); i++)
        n += snprintf(line + n, sizeof(line) - (size_t)n, "%c%llu",
                      i == 0 ? ' ' : ',', ull(p->layerUs[i]));
    if (n > 0 && (size_t)n < sizeof(line) - 1)
        line[n++] = '\n';
    if (n < 0 || (size_t)n >= sizeof(line))
        return 0;
    return readLine(f, line, (size_t)n, buf, nbyte);
}
#endif

/* Read a text node whose core getter fills `line`. */
static int readText(graph_inst_t *in, struct graph_fd_t *f, void *buf,
                    size_t nbyte) {
    char line[TEXT_LINE_MAX];
    size_t n = 0;

    PlatformMutexLock(in->lock);
    switch (f->node) {
    case N_INFO:
        n = GraphInfoLine(in->core, in->hz, line, sizeof(line));
        break;
    case N_XFORM:
        n = GraphLayerXformGet(in->core, f->idx, line, sizeof(line));
        break;
    case N_OPACITY:
        n = GraphLayerOpacityGet(in->core, f->idx, line, sizeof(line));
        break;
    case N_CLIP:
        n = GraphLayerClipGet(in->core, f->idx, line, sizeof(line));
        break;
    case N_ISIZE:
        n = GraphImageSizeGet(in->core, f->idx, line, sizeof(line));
        break;
    case N_GSIZE:
        n = GraphGridSizeGet(in->core, f->idx, line, sizeof(line));
        break;
    default:
        n = GraphGridPaletteGet(in->core, f->idx, line, sizeof(line));
        break;
    }
    PlatformMutexUnlock(in->lock);
    return readLine(f, line, n, buf, nbyte);
}

static int readData(graph_inst_t *in, struct graph_fd_t *f, void *buf,
                    size_t nbyte) {
    PlatformMutexLock(in->lock);
    size_t n =
        f->node == N_IDATA
            ? GraphImageRead(in->core, f->idx, f->offset, buf, nbyte)
            : GraphGridCellsRead(in->core, f->idx, f->offset, buf, nbyte);
    PlatformMutexUnlock(in->lock);
    f->offset += (uint32_t)n;
    return (int)n;
}

static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte) {
    struct graph_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    switch (f->node) {
    case N_INFO:
    case N_XFORM:
    case N_OPACITY:
    case N_CLIP:
    case N_ISIZE:
    case N_GSIZE:
    case N_PALETTE:
        return readText(d->in, f, buf, nbyte);
    case N_STATS:
        return readStats(d->in, f, buf, nbyte);
#ifdef CONFIG_WANTED_GRAPH_PROF
    case N_PROF:
        return readProf(d->in, f, buf, nbyte);
#endif
    case N_IDATA:
    case N_CELLS:
        return readData(d->in, f, buf, nbyte);
    case N_CTL:
    case N_LIST:
    case N_GCTL:
        return -EPERM;
    default:
        return isDir(f->node) ? -EISDIR : -ENOSYS;
    }
}

/* One ctl line: "commit", "blank on" or "blank off". */
static int runCtl(vfs_driver_ctx_t d, const char *line) {
    graph_inst_t *in = d->in;
    if (strcmp(line, "commit") == 0)
        return commitInst(in, d->wakeFd);
    bool on = strcmp(line, "blank on") == 0;
    if (!on && strcmp(line, "blank off") != 0)
        return -EINVAL;
    PlatformMutexLock(in->lock);
    GraphBlank(in->core, on, nowNs() / 1000);
    int rc = 0;
    if (in->sink != NULL && in->sink->ops->Blank != NULL)
        rc = in->sink->ops->Blank(in->sink->backing, on);
    PlatformMutexUnlock(in->lock);
    return rc;
}

/* `buf` as a NUL-terminated line without one trailing newline. */
static int copyLine(char *line, size_t cap, const void *buf, size_t nbyte) {
    if (nbyte > 0 && ((const char *)buf)[nbyte - 1] == '\n')
        nbyte--;
    if (nbyte >= cap)
        return -EINVAL;
    memcpy(line, buf, nbyte);
    line[nbyte] = '\0';
    return 0;
}

static int writeImageSize(graph_inst_t *in, unsigned idx, const char *text,
                          size_t len, int wakeFd) {
    int rc;
    do {
        PlatformMutexLock(in->lock);
        rc = GraphImageSizeSet(in->core, idx, text, len);
        PlatformMutexUnlock(in->lock);
        if (rc != -EAGAIN)
            break;
        if (PlatformWakeRaised(wakeFd) || in->stop)
            return -EINTR;
        PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC, POLL_SLEEP_NS, 0);
    } while (rc == -EAGAIN);
    return rc;
}

static int writeGridCtl(graph_inst_t *in, unsigned idx, const char *buf,
                        size_t nbyte) {
    char line[TEXT_MAX] = {0};
    int lines = 0;
    int rc = copyLine(line, sizeof(line), buf, nbyte);
    if (rc < 0 || strncmp(line, "scroll ", 7) != 0)
        return -EINVAL;
    const char *s = line + 7;
    bool neg = *s == '-';
    if (neg)
        s++;
    uint32_t v = 0;
    if (!parseNum(s, strlen(s), &v) || v > 65535)
        return -EINVAL;
    lines = neg ? -(int)v : (int)v;
    PlatformMutexLock(in->lock);
    rc = GraphGridScroll(in->core, idx, lines);
    PlatformMutexUnlock(in->lock);
    return rc;
}

/* Write a node whose value is one text blob; returns 0 or -errno. */
static int writeText(vfs_driver_ctx_t d, const struct graph_fd_t *f,
                     const void *buf, size_t nbyte) {
    graph_inst_t *in = d->in;
    const char *text = buf;
    int rc;

    if (nbyte > TEXT_MAX)
        return -EINVAL;
    if (f->node == N_ISIZE)
        return writeImageSize(in, f->idx, text, nbyte, d->wakeFd);
    PlatformMutexLock(in->lock);
    switch (f->node) {
    case N_XFORM:
        rc = GraphLayerXformSet(in->core, f->idx, text, nbyte);
        break;
    case N_OPACITY:
        rc = GraphLayerOpacitySet(in->core, f->idx, text, nbyte);
        break;
    case N_CLIP:
        rc = GraphLayerClipSet(in->core, f->idx, text, nbyte);
        break;
    case N_GSIZE:
        rc = GraphGridSizeSet(in->core, f->idx, text, nbyte);
        break;
    default:
        rc = GraphGridPaletteSet(in->core, f->idx, text, nbyte);
        break;
    }
    PlatformMutexUnlock(in->lock);
    return rc;
}

static int writeData(graph_inst_t *in, struct graph_fd_t *f, const void *buf,
                     size_t nbyte) {
    PlatformMutexLock(in->lock);
    size_t n =
        f->node == N_IDATA
            ? GraphImageWrite(in->core, f->idx, f->offset, buf, nbyte)
            : GraphGridCellsWrite(in->core, f->idx, f->offset, buf, nbyte);
    PlatformMutexUnlock(in->lock);
    f->offset += (uint32_t)n;
    return (int)n;
}

static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte) {
    struct graph_fd_t *f = fdAt(d, fd);
    char line[TEXT_MAX];
    int rc;

    if (f == NULL)
        return -EBADF;
    switch (f->node) {
    case N_LIST:
        PlatformMutexLock(d->in->lock);
        rc = GraphLayerList(d->in->core, f->idx, buf, nbyte);
        PlatformMutexUnlock(d->in->lock);
        return rc < 0 ? rc : (int)nbyte;
    case N_CTL:
        rc = copyLine(line, sizeof(line), buf, nbyte);
        if (rc == 0)
            rc = runCtl(d, line);
        return rc < 0 ? rc : (int)nbyte;
    case N_GCTL:
        rc = writeGridCtl(d->in, f->idx, buf, nbyte);
        return rc < 0 ? rc : (int)nbyte;
    case N_XFORM:
    case N_OPACITY:
    case N_CLIP:
    case N_ISIZE:
    case N_GSIZE:
    case N_PALETTE:
        rc = writeText(d, f, buf, nbyte);
        return rc < 0 ? rc : (int)nbyte;
    case N_IDATA:
    case N_CELLS:
        return writeData(d->in, f, buf, nbyte);
    case N_INFO:
    case N_STATS:
    case N_PROF:
        return -EPERM;
    default:
        return isDir(f->node) ? -EISDIR : -ENOSYS;
    }
}

static int _Seek(vfs_driver_ctx_t d, int fd, long off, vfs_whence_t whence,
                 long *pos) {
    struct graph_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    if (f->node != N_IDATA && f->node != N_CELLS)
        return -ESPIPE;
    long base = 0;
    if (whence == VFS_SEEK_CUR) {
        base = (long)f->offset;
    } else if (whence == VFS_SEEK_END) {
        PlatformMutexLock(d->in->lock);
        base = (long)dataSize(d->in, f);
        PlatformMutexUnlock(d->in->lock);
    } else if (whence != VFS_SEEK_SET) {
        return -EINVAL;
    }
    if (off < -base || (uint64_t)(base + off) > UINT32_MAX)
        return -EINVAL;
    f->offset = (uint32_t)(base + off);
    *pos = base + off;
    return 0;
}

static void _SetWake(vfs_driver_ctx_t d, int fd) { d->wakeFd = fd; }

static int _SetFlags(vfs_driver_ctx_t d, int fd, vfs_oflags_t flags) {
    struct graph_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    f->nonblock = (flags & VFS_O_NONBLOCK) != 0;
    return 0;
}

/* The operation table fixes this signature. */
// NOLINTNEXTLINE(readability-non-const-parameter)
static int _Poll(vfs_driver_ctx_t d, int fd, uint32_t *avail) {
    const struct graph_fd_t *f = fdAt(d, fd);
    (void)avail;
    return f == NULL ? -EBADF : (VFS_POLL_IN | VFS_POLL_OUT);
}

/* Fill `entries` with the decimal names 0 .. count - 1. */
static int listIds(vfs_dir_entry_t *entries, char names[][ID_DIGITS_MAX + 1],
                   unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        snprintf(names[i], ID_DIGITS_MAX + 1, "%u", i % 1000U);
        entries[i].name = names[i];
        entries[i].type = VFS_FILETYPE_DIRECTORY;
    }
    return (int)count;
}

static int readDirOf(const graph_inst_t *in, const struct graph_fd_t *f,
                     void *buf, size_t bufLen, uint64_t *cookie,
                     size_t *bufUsed) {
    static const vfs_dir_entry_t layer[] = {
        {"list", VFS_FILETYPE_CHARACTER_DEVICE},
        {"xform", VFS_FILETYPE_CHARACTER_DEVICE},
        {"opacity", VFS_FILETYPE_CHARACTER_DEVICE},
        {"clip", VFS_FILETYPE_CHARACTER_DEVICE}};
    static const vfs_dir_entry_t image[] = {
        {"size", VFS_FILETYPE_CHARACTER_DEVICE},
        {"data", VFS_FILETYPE_CHARACTER_DEVICE}};
    static const vfs_dir_entry_t grid[] = {
        {"size", VFS_FILETYPE_CHARACTER_DEVICE},
        {"cells", VFS_FILETYPE_CHARACTER_DEVICE},
        {"palette", VFS_FILETYPE_CHARACTER_DEVICE},
        {"ctl", VFS_FILETYPE_CHARACTER_DEVICE}};
    vfs_dir_entry_t entries[DIR_ENTRIES_MAX];
    char names[DIR_IDS_MAX][ID_DIGITS_MAX + 1];
    size_t n = 0;

    switch (f->node) {
    case N_ROOT:
        entries[0].name = in->screen;
        entries[0].type = VFS_FILETYPE_DIRECTORY;
        n = 1;
        break;
    case N_SCREEN:
        entries[n++] = (vfs_dir_entry_t){"info", VFS_FILETYPE_CHARACTER_DEVICE};
        entries[n++] = (vfs_dir_entry_t){"ctl", VFS_FILETYPE_CHARACTER_DEVICE};
        entries[n++] =
            (vfs_dir_entry_t){"stats", VFS_FILETYPE_CHARACTER_DEVICE};
#ifdef CONFIG_WANTED_GRAPH_PROF
        entries[n++] = (vfs_dir_entry_t){"prof", VFS_FILETYPE_CHARACTER_DEVICE};
#endif
        entries[n++] = (vfs_dir_entry_t){"layers", VFS_FILETYPE_DIRECTORY};
        if (in->images > 0)
            entries[n++] = (vfs_dir_entry_t){"images", VFS_FILETYPE_DIRECTORY};
        if (in->grids > 0)
            entries[n++] = (vfs_dir_entry_t){"grids", VFS_FILETYPE_DIRECTORY};
        break;
    case N_LAYERS:
        return VfsFlatDirReadDir(entries,
                                 (size_t)listIds(entries, names, in->layers),
                                 buf, bufLen, cookie, bufUsed);
    case N_IMAGES:
        return VfsFlatDirReadDir(entries,
                                 (size_t)listIds(entries, names, in->images),
                                 buf, bufLen, cookie, bufUsed);
    case N_GRIDS:
        return VfsFlatDirReadDir(entries,
                                 (size_t)listIds(entries, names, in->grids),
                                 buf, bufLen, cookie, bufUsed);
    case N_LAYER:
        return VfsFlatDirReadDir(layer, 4, buf, bufLen, cookie, bufUsed);
    case N_IMAGE:
        return VfsFlatDirReadDir(image, 2, buf, bufLen, cookie, bufUsed);
    case N_GRID:
        return VfsFlatDirReadDir(grid, 4, buf, bufLen, cookie, bufUsed);
    default:
        return -ENOTDIR;
    }
    return VfsFlatDirReadDir(entries, n, buf, bufLen, cookie, bufUsed);
}

static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed) {
    const struct graph_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    return readDirOf(d->in, f, buf, bufLen, cookie, bufUsed);
}
