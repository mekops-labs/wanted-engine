/* SPDX-License-Identifier: Apache-2.0 */

/* graphcheck: ROLE picks a drawer that submits two layers to /dev/graph/main
 * and commits them, or an observer that waits on the screen's damage records
 * and checks the rendered pixels. Each role reports its findings to its log. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "graph.h"

#define GRAPH "/dev/graph/main/"
#define FB_DATA "/dev/fb/main/data"
#define FB_DAMAGE "/dev/fb/main/damage"

#define SCREEN_W 16
#define SCREEN_H 8
#define STRIDE (SCREEN_W * 2)
#define LIST_BYTES 256
#define RED 0xF800
#define GREEN 0x07E0
#define SETTLE_MS 600
#define WAIT_MS 5000
#define RECORD_BYTES 8
#define XFORM "10 4 0 0 0 1 0 0 0 0"
#define XFORM_BACK "10.0000 4.0000 0.0000 0.0000 0.0000 1.0000 0.0000 0.0000 0.0000 0\n"

static uint8_t listBuf[LIST_BYTES + 64];

static void emit(const char *s) { write(1, s, strlen(s)); }

/* Write `n` bytes to `path`; the byte count, or -1 with errno set. */
static long put(const char *path, const void *data, size_t n) {
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    long rc = (long)write(fd, data, n);
    int e = errno;
    close(fd);
    errno = e;
    return rc;
}

static int readText(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    int n = (int)read(fd, buf, cap - 1);
    close(fd);
    if (n >= 0)
        buf[n] = '\0';
    return n;
}

static long rectList(uint16_t colour, int x, int y, int w, int h) {
    graph_bld_t b;
    GraphBldBegin(&b, listBuf, LIST_BYTES, 0, 0, 0);
    GraphBldRect(&b, colour, 0, GRAPH_BLD_Q(x), GRAPH_BLD_Q(y), GRAPH_BLD_Q(w),
                 GRAPH_BLD_Q(h));
    return GraphBldEnd(&b);
}

static int drawer(void) {
    char buf[128];
    unsigned w, h, hz, layers, images, grids;
    char fmt[16];

    if (readText(GRAPH "info", buf, sizeof(buf)) <= 0 ||
        sscanf(buf, "%u %u %15s %u %u %u %u", &w, &h, fmt, &hz, &layers,
               &images, &grids) != 7 ||
        w != SCREEN_W || h != SCREEN_H || strcmp(fmt, "rgb565") != 0 ||
        layers != 2) {
        emit("graph-draw:no-screen\n");
        return 1;
    }

    long n = rectList(RED, 2, 1, 6, 4);
    int ok = put(GRAPH "layers/0/list", listBuf, (size_t)n) == n;
    n = rectList(GREEN, 0, 0, 4, 2);
    ok = ok && put(GRAPH "layers/1/list", listBuf, (size_t)n) == n;
    ok = ok && put(GRAPH "layers/1/xform", XFORM, strlen(XFORM)) > 0;
    emit(ok ? "graph-staged\n" : "graph-stage:failed\n");

    /* A malformed list and an oversized one are refused. */
    memset(listBuf, 0, 16);
    emit(put(GRAPH "layers/0/list", listBuf, 16) < 0 && errno == EINVAL
             ? "graph-bad:einval\n"
             : "graph-bad:wrong\n");
    memset(listBuf, 0, sizeof(listBuf));
    emit(put(GRAPH "layers/0/list", listBuf, LIST_BYTES + 64) < 0 &&
                 errno == ENOSPC
             ? "graph-big:enospc\n"
             : "graph-big:wrong\n");
    emit(readText(GRAPH "layers/1/xform", buf, sizeof(buf)) > 0 &&
                 strcmp(buf, XFORM_BACK) == 0
             ? "graph-xform:readback\n"
             : "graph-xform:wrong\n");

    emit(put(GRAPH "ctl", "commit", 6) == 6 ? "graph-committed\n"
                                            : "graph-commit:failed\n");
    poll(NULL, 0, SETTLE_MS);

    unsigned frames = 0;
    emit(readText(GRAPH "stats", buf, sizeof(buf)) > 0 &&
                 sscanf(buf, "frames %u", &frames) == 1 && frames > 0
             ? "graph-stats:frames\n"
             : "graph-stats:none\n");
    emit("graph-draw:done\n");
    return 0;
}

static unsigned pixel(int fd, int x, int y) {
    uint8_t px[2];
    if (pread(fd, px, 2, (off_t)y * STRIDE + (off_t)x * 2) != 2)
        return 0xFFFFFFFFu;
    return (unsigned)px[0] | ((unsigned)px[1] << 8);
}

/* The picture the drawer commits: red under the first layer's rectangle,
 * green where the second layer's transform puts its own, black elsewhere. */
static int pictureShows(int fd) {
    return pixel(fd, 3, 2) == RED && pixel(fd, 11, 4) == GREEN &&
           pixel(fd, 1, 5) == 0 && pixel(fd, 15, 7) == 0 &&
           pixel(fd, 1, 1) == 0;
}

static int observer(void) {
    int dfd = open(FB_DATA, O_RDONLY);
    int mfd = open(FB_DAMAGE, O_RDONLY);
    if (dfd < 0 || mfd < 0) {
        emit("graph-observer:no-screen\n");
        return 1;
    }

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int shown = 0;
    int records = 0;
    uint8_t rec[RECORD_BYTES * 8];
    for (;;) {
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long left = WAIT_MS - ((long)(t1.tv_sec - t0.tv_sec) * 1000 +
                               (t1.tv_nsec - t0.tv_nsec) / 1000000);
        struct pollfd pfd = {.fd = mfd, .events = POLLIN};
        if (left <= 0 || poll(&pfd, 1, (int)left) <= 0)
            break;
        int n = (int)read(mfd, rec, sizeof(rec));
        records += n / RECORD_BYTES;
        if (n > 0 && pictureShows(dfd)) {
            shown = 1;
            break;
        }
    }
    emit(records > 0 ? "graph-damage:records\n" : "graph-damage:none\n");
    emit(shown ? "graph-pixels:ok\n" : "graph-pixels:wrong\n");
    emit("graph-done\n");
    return 0;
}

int main(void) {
    const char *role = getenv("ROLE");
    return role != NULL && strcmp(role, "draw") == 0 ? drawer() : observer();
}
