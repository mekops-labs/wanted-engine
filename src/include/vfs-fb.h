/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define FB_FORMAT_RGB565 0
#define FB_FORMAT_RGB888 1
#define FB_FORMAT_MONO1 2 /* 1 bit, the leftmost pixel in the high bit */
#define FB_FORMAT_GRAY4 3 /* 4 bits, the even pixel in the high nibble */

#define FB_NAME_MAX 15

/* Refresh modes of a bistable panel, as a mask in fb_screen_desc_t. */
#define FB_REFRESH_FULL 0x1    /* the rectangle, clearing flash */
#define FB_REFRESH_PARTIAL 0x2 /* the changed area only */
#define FB_REFRESH_FAST 0x4    /* fastest waveform, no clearing flash */

/* Panel operations a backing supplies; all are optional. A NULL Flush or
 * Blank is a backing whose writes already reach the panel. */
typedef struct fb_backing_ops_t {
    /* Return once the panel holds the rectangle. `wakeFd` ends the wait. */
    int (*Flush)(void *backing, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                 int wakeFd);
    int (*Blank)(void *backing, bool on);
    /* Grow a flush rectangle to the unit the panel writes, such as a page of
     * rows. The engine passes the grown rectangle to Flush and reports it to
     * observers, after clamping it to the screen. */
    void (*Widen)(void *backing, uint16_t *x, uint16_t *y, uint16_t *w,
                  uint16_t *h);
    /* Return once the panel holds the rectangle, refreshed in `mode` (one
     * FB_REFRESH_* bit). Called in place of Flush for a screen with refresh
     * modes. `wakeFd` ends the wait. */
    int (*Refresh)(void *backing, uint8_t mode, uint16_t x, uint16_t y,
                   uint16_t w, uint16_t h, int wakeFd);
} fb_backing_ops_t;

typedef struct fb_screen_desc_t {
    const char *name; /* [A-Za-z0-9_-], at most FB_NAME_MAX; not "observe" */
    uint16_t width;
    uint16_t height;
    uint8_t format; /* FB_FORMAT_* */
    const fb_backing_ops_t *ops;
    void *backing;
    /* FB_REFRESH_* modes the backing offers, 0 for a screen with none. A
     * non-zero mask needs ops->Refresh. */
    uint8_t refreshModes;
    /* True for a screen only graph draws, through a board sink: it holds no
     * pixels, and an fb writer or observer grant on it fails its launch. */
    bool noPixels;
} fb_screen_desc_t;

/* Add a screen, allocating pixels unless `noPixels`; an identical
 * redeclaration returns 0. -EEXIST other properties, -EINVAL bad name,
 * geometry or refresh modes, -ENOSPC table full, -ENOMEM no pixel room. */
int FbScreenRegister(const fb_screen_desc_t *desc);

/* The screen's pixels and, when `stride` is not NULL, its row length in bytes.
 * NULL for an unknown name. Valid until FbScreensReset. A backing reads them
 * in its Flush. */
const uint8_t *FbScreenPixels(const char *name, uint32_t *stride);

/* Drop every screen. Only valid while no fb driver instance exists. */
void FbScreensReset(void);

/* A screen has one owner at a time. */
typedef enum fb_owner_t {
    FB_OWNER_NONE,
    FB_OWNER_WRITER, /* an fb writer grant */
    FB_OWNER_GRAPH,  /* a graph grant */
    FB_OWNER_NATIVE, /* engine or board code drawing through graph */
} fb_owner_t;

/* Take a free screen for `kind`; `pixels` says the owner renders into its
 * pixels, as an fb observer needs. A writer or graph grant replaces a native
 * owner, then `yield(arg)` runs. -ENOENT, or -EBUSY when held by a grant. */
int FbScreenClaim(const char *name, fb_owner_t kind, bool pixels,
                  void (*yield)(void *), void *arg);

/* Mark a screen as drawn by a graph sink, which no fb observer can watch.
 * -ENOENT, or -EBUSY when turning it on while an observer watches. */
int FbScreenSetSink(const char *name, bool on);

/* Give the screen up. False, and nothing changes, unless `kind` holds it. */
bool FbScreenRelease(const char *name, fb_owner_t kind);

/* The screen's owner at this instant; FB_OWNER_NONE for a free or unknown
 * screen. A claim can still lose a race with a grant that starts after. */
fb_owner_t FbScreenOwner(const char *name);

/* The pixels the owner renders into, and their row length. NULL for an
 * unknown name. */
uint8_t *FbScreenPixelsRw(const char *name, uint32_t *stride);

/* Width, height and format of a screen. -ENOENT for an unknown name. */
int FbScreenGeometry(const char *name, uint16_t *w, uint16_t *h,
                     uint8_t *format);

/* Report a rectangle the owner rendered to the screen's observers, as one
 * flush does. A no-op without observers. */
void FbScreenPublish(const char *name, uint16_t x, uint16_t y, uint16_t w,
                     uint16_t h);
