/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <graph/graph-format.h>
#include <platform.h>
#include <vfs-devfs.h>
#include <vfs-drivers.h>

#ifdef CONFIG_WANTED_GRAPH_PROF
#define PROF_ENTRY "prof,"
#define PROF_WRITE_RC (-EPERM)
#else
#define PROF_ENTRY ""
#define PROF_WRITE_RC (-ENOENT)
#endif
#include <vfs-fb.h>
#include <vfs-graph.h>
#include <vfs.h>
#include <vfs/vfs-internal.h>
#include <wanted-vfs-api.h>

#include "../sdk/graph/graph.h"

/* /dev/graph on the host: the grant grammar, the tree, ownership, observers,
 * a device sink, and native clients. The platform clock is the suite's fake
 * one, so these tests wait on real time only for the render thread. */

#define W 64
#define H 48
#define OTHER_W 32
#define OTHER_H 16
#define RED 0xF800
#define WAIT_MS 3000
#define GRANT                                                                  \
    "screens=main,layers=2,list=1024,images=2,image_bytes=2048,grids=1,"       \
    "grid_cells=40"

typedef struct peer_t {
    vfs_ctx_t vfs;
    vfs_driver_t *drv;
} peer_t;

static peer_t gp;
static peer_t other;
static peer_t watcher;

static void msleep(int ms) {
    struct timespec ts = {0, (long)ms * 1000000L};
    nanosleep(&ts, NULL);
}

/* The screen table holds two screens by default: `main` and one more. */
static void registerScreens(const char *second) {
    fb_screen_desc_t main = {"main", W, H, FB_FORMAT_RGB565, NULL, NULL};
    fb_screen_desc_t aux = {"aux", 8, 4, FB_FORMAT_RGB888, NULL, NULL};
    fb_screen_desc_t dev = {"panel", OTHER_W, OTHER_H, FB_FORMAT_RGB565,
                            NULL,    NULL,    0,       true};
    TEST_ASSERT_EQUAL_INT(0, FbScreenRegister(&main));
    if (second != NULL && strcmp(second, "aux") == 0)
        TEST_ASSERT_EQUAL_INT(0, FbScreenRegister(&aux));
    if (second != NULL && strcmp(second, "panel") == 0)
        TEST_ASSERT_EQUAL_INT(0, FbScreenRegister(&dev));
}

static bool attachGraph(peer_t *p, const char *options) {
    p->vfs = VfsInit();
    p->drv = VfsGraphInit(NULL, options);
    if (p->drv == NULL) {
        VfsDestroy(&p->vfs);
        return false;
    }
    DevFs_Register(p->vfs, "graph", p->drv);
    return true;
}

static bool attachFb(peer_t *p, const char *options) {
    p->vfs = VfsInit();
    p->drv = VfsFbInit(NULL, options);
    if (p->drv == NULL) {
        VfsDestroy(&p->vfs);
        return false;
    }
    DevFs_Register(p->vfs, "fb", p->drv);
    return true;
}

static void detach(peer_t *p) {
    if (p->vfs != NULL)
        VfsDestroy(&p->vfs);
    p->drv = NULL;
}

static void teardown(void) {
    detach(&gp);
    detach(&other);
    detach(&watcher);
    GraphSinksReset();
    FbScreensReset();
}

static int readNode(peer_t *p, const char *path, char *buf, size_t len) {
    int fd = VfsOpen(p->vfs, path, VFS_O_RDONLY);
    if (fd < 0)
        return fd;
    int n = VfsRead(p->vfs, fd, buf, len - 1);
    VfsClose(p->vfs, fd);
    if (n >= 0)
        buf[n] = '\0';
    return n;
}

static int writeBytes(peer_t *p, const char *path, const void *data, size_t n) {
    int fd = VfsOpen(p->vfs, path, VFS_O_WRONLY);
    if (fd < 0)
        return fd;
    int rc = VfsWrite(p->vfs, fd, data, n);
    VfsClose(p->vfs, fd);
    return rc;
}

static int writeNode(peer_t *p, const char *path, const char *text) {
    return writeBytes(p, path, text, strlen(text));
}

static int listDir(peer_t *p, const char *path, char *out, size_t outLen) {
    int fd = VfsOpen(p->vfs, path, VFS_O_RDONLY);
    if (fd < 0)
        return fd;
    uint8_t buf[512];
    uint64_t cookie = 0;
    size_t used = 0;
    int rc = VfsReadDir(p->vfs, fd, buf, sizeof(buf), &cookie, &used);
    VfsClose(p->vfs, fd);
    if (rc < 0)
        return rc;
    out[0] = '\0';
    size_t off = 0;
    while (off + sizeof(vfs_dirent_t) <= used) {
        vfs_dirent_t ent;
        memcpy(&ent, buf + off, sizeof(ent));
        off += sizeof(ent);
        if (out[0] != '\0')
            strncat(out, ",", outLen - strlen(out) - 1);
        strncat(out, (const char *)buf + off, ent.d_namlen);
        off += ent.d_namlen;
    }
    return 0;
}

/* The pixel at (x, y) of a screen, as the screen holds it. */
static uint16_t pixelOf(const char *screen, int x, int y) {
    uint32_t stride;
    const uint8_t *px = FbScreenPixels(screen, &stride);
    TEST_ASSERT_NOT_NULL(px);
    return (uint16_t)(px[y * stride + 2 * x] |
                      (px[y * stride + 2 * x + 1] << 8));
}

static bool waitPixel(const char *screen, int x, int y, uint16_t want) {
    for (int i = 0; i < WAIT_MS / 5; i++) {
        if (pixelOf(screen, x, y) == want)
            return true;
        msleep(5);
    }
    return false;
}

/* One rectangle on layer `layer` through the node, committed. */
static void drawRect(peer_t *p, int layer, int x, int y, int w, int h,
                     uint16_t colour) {
    uint8_t buf[64];
    char path[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 1);
    GraphBldRect(&b, colour, 0, GRAPH_BLD_Q(x), GRAPH_BLD_Q(y), GRAPH_BLD_Q(w),
                 GRAPH_BLD_Q(h));
    long n = GraphBldEnd(&b);
    snprintf(path, sizeof(path), "/dev/graph/main/layers/%d/list", layer);
    TEST_ASSERT_EQUAL_INT((int)n, writeBytes(p, path, buf, (size_t)n));
}

/***************************************/
TEST_GROUP(graph_grant);
/***************************************/

TEST_SETUP(graph_grant) { registerScreens("aux"); }
TEST_TEAR_DOWN(graph_grant) { teardown(); }

#define EXPECT_REJECTED(opts) TEST_ASSERT_NULL(VfsGraphInit(NULL, opts))

TEST(graph_grant, TheLargestGrantListsItsLayersAndGrids) {
    char grant[128];
    char out[512];
    snprintf(grant, sizeof(grant), "screens=main,layers=%d,list=64",
             CONFIG_WANTED_GRAPH_MAX_LAYERS);
    if (CONFIG_WANTED_GRAPH_MAX_GRIDS > 0)
        snprintf(grant + strlen(grant), sizeof(grant) - strlen(grant),
                 ",grids=%d,grid_cells=40", CONFIG_WANTED_GRAPH_MAX_GRIDS);
    TEST_ASSERT_TRUE(attachGraph(&gp, grant));
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/layers", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING_LEN("0,", out, 2);
    if (CONFIG_WANTED_GRAPH_MAX_GRIDS > 0) {
        TEST_ASSERT_EQUAL_INT(
            0, listDir(&gp, "/dev/graph/main/grids", out, sizeof(out)));
        TEST_ASSERT_EQUAL_STRING_LEN("0", out, 1);
    }
}

TEST(graph_grant, MalformedGrantsFailTheLaunch) {
    EXPECT_REJECTED(NULL);
    EXPECT_REJECTED("");
    EXPECT_REJECTED("layers=1,list=64");
    EXPECT_REJECTED("screens=main,list=64");
    EXPECT_REJECTED("screens=main,layers=1");
    EXPECT_REJECTED("screens=main,layers=1,list=64,bogus=1");
    EXPECT_REJECTED("screens=main,layers=1,layers=1,list=64");
    EXPECT_REJECTED("screens=main,layers=1,list=64,");
    EXPECT_REJECTED("screens=main,,layers=1,list=64");
    EXPECT_REJECTED("screens=,layers=1,list=64");
    EXPECT_REJECTED("screens=main,layers=x,list=64");
    EXPECT_REJECTED("screens=main,layers=-1,list=64");
    EXPECT_REJECTED("screens=main,layers=1,list=64,list=64");
    EXPECT_REJECTED("screens=main,layers=2,list=64/");
    EXPECT_REJECTED("screens=main,layers=2,list=/64");
    EXPECT_REJECTED("screens=main,layers=2,list=64//64");
    EXPECT_REJECTED("screens=main,layers=2,list=64/64/64");
    EXPECT_REJECTED("screens=main,layers=3,list=64/64");
}

TEST(graph_grant, OutOfRangeLimitsFailTheLaunch) {
    EXPECT_REJECTED("screens=main,layers=0,list=64");
    EXPECT_REJECTED("screens=main,layers=9,list=64");
    EXPECT_REJECTED("screens=main,layers=1,list=63");
    EXPECT_REJECTED("screens=main,layers=1,list=65537");
    EXPECT_REJECTED("screens=main,layers=1,list=64,images=9,image_bytes=64");
    EXPECT_REJECTED("screens=main,layers=1,list=64,grids=3,grid_cells=64");
    EXPECT_REJECTED("screens=main,layers=1,list=64,images=1");
    EXPECT_REJECTED("screens=main,layers=1,list=64,grids=1");
    EXPECT_REJECTED("screens=main,layers=1,list=64,images=1,image_bytes=0");
    EXPECT_REJECTED("screens=main,layers=2,list=64/63");
    EXPECT_REJECTED("screens=main,layers=2,list=65537/64");
    EXPECT_REJECTED("screens=main,layers=2,list=64/65537");
}

TEST(graph_grant, MoreSizesThanTheMostLayersFailTheLaunch) {
    char grant[256];
    snprintf(grant, sizeof(grant), "screens=main,layers=%d,list=64",
             CONFIG_WANTED_GRAPH_MAX_LAYERS);
    for (int i = 0; i < CONFIG_WANTED_GRAPH_MAX_LAYERS; i++)
        snprintf(grant + strlen(grant), sizeof(grant) - strlen(grant), "/64");
    EXPECT_REJECTED(grant);
}

TEST(graph_grant, EachLayerTakesTheListSizeTheGrantGivesIt) {
    uint8_t buf[128];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 1);
    for (int i = 0; i < 4; i++)
        GraphBldRect(&b, RED, 0, GRAPH_BLD_Q(i), GRAPH_BLD_Q(i), GRAPH_BLD_Q(4),
                     GRAPH_BLD_Q(4));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_GREATER_THAN(64, n);
    TEST_ASSERT_LESS_OR_EQUAL(128, n);
    TEST_ASSERT_TRUE(attachGraph(&gp, "screens=main,layers=2,list=64/128"));
    TEST_ASSERT_EQUAL_INT(
        -ENOSPC,
        writeBytes(&gp, "/dev/graph/main/layers/0/list", buf, (size_t)n));
    TEST_ASSERT_EQUAL_INT(
        (int)n,
        writeBytes(&gp, "/dev/graph/main/layers/1/list", buf, (size_t)n));
}

TEST(graph_grant, ScreenNameRules) {
    EXPECT_REJECTED("screens=nope,layers=1,list=64");
    EXPECT_REJECTED("screens=main,screens=main,layers=1,list=64");
    EXPECT_REJECTED("screens=main,screens=panel,layers=1,list=64");
    EXPECT_REJECTED("screens=main,panel,layers=1,list=64");
}

TEST(graph_grant, OnlyRgb565ScreensAreGranted) {
    EXPECT_REJECTED("screens=aux,layers=1,list=64");
}

TEST(graph_grant, ASecondOwnerFailsItsLaunch) {
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
    EXPECT_REJECTED(GRANT);
    TEST_ASSERT_NULL(VfsFbInit(NULL, "screens=main"));
    detach(&gp);
    TEST_ASSERT_TRUE(attachFb(&other, "screens=main"));
    EXPECT_REJECTED(GRANT);
    detach(&other);
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
}

/***************************************/
TEST_GROUP(graph_tree);
/***************************************/

TEST_SETUP(graph_tree) {
    registerScreens(NULL);
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
}
TEST_TEAR_DOWN(graph_tree) { teardown(); }

TEST(graph_tree, DirectoriesListTheGrantedNodes) {
    char out[128];
    TEST_ASSERT_EQUAL_INT(0, listDir(&gp, "/dev/graph", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("main", out);
    TEST_ASSERT_EQUAL_INT(0, listDir(&gp, "/dev/graph/main", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("info,ctl,stats," PROF_ENTRY "layers,images,grids",
                             out);
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/layers", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("0,1", out);
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/layers/1", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("list,xform,opacity,clip", out);
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/images", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("0,1", out);
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/images/0", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("size,data", out);
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/grids", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("0", out);
    TEST_ASSERT_EQUAL_INT(
        0, listDir(&gp, "/dev/graph/main/grids/0", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("size,cells,palette,ctl", out);
}

TEST(graph_tree, UngrantedNamesAndNumbersAreEnoent) {
    char out[64];
    static const char *const missing[] = {
        "/dev/graph/nope/info",          "/dev/graph/main/nope",
        "/dev/graph/main/layers/2/list", "/dev/graph/main/layers/01/list",
        "/dev/graph/main/layers/x",      "/dev/graph/main/layers/0/nope",
        "/dev/graph/main/images/2/size", "/dev/graph/main/grids/1/size",
        "/dev/graph/main/info/extra",    "/dev/graph/main/layers/0/list/x",
    };
    for (size_t i = 0; i < sizeof(missing) / sizeof(missing[0]); i++)
        TEST_ASSERT_EQUAL_INT_MESSAGE(
            -ENOENT, readNode(&gp, missing[i], out, sizeof(out)), missing[i]);
    detach(&gp);
    TEST_ASSERT_TRUE(attachGraph(&gp, "screens=main,layers=1,list=64"));
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, readNode(&gp, "/dev/graph/main/images", out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(-ENOENT, readNode(&gp, "/dev/graph/main/grids/0/size",
                                            out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(0, listDir(&gp, "/dev/graph/main", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("info,ctl,stats," PROF_ENTRY "layers", out);
}

TEST(graph_tree, InfoAndStatsFormats) {
    char out[512];
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/info", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("64 48 rgb565 60 2 2 1\n", out);
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/stats", out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(0, strncmp(out, "frames ", 7));
    TEST_ASSERT_NOT_NULL(strstr(out, " skipped "));
    TEST_ASSERT_NOT_NULL(strstr(out, " render_p95_us "));
    TEST_ASSERT_NOT_NULL(strstr(out, " frame_max_us "));
    TEST_ASSERT_NULL(strstr(out, "apply_us"));
#ifdef CONFIG_WANTED_GRAPH_PROF
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/prof", out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(0, strncmp(out, "apply_us ", 9));
    TEST_ASSERT_NOT_NULL(strstr(out, " send_us "));
    TEST_ASSERT_NOT_NULL(strstr(out, " rows "));
    TEST_ASSERT_NOT_NULL(strstr(out, " layer_us 0,"));
    TEST_ASSERT_EQUAL_INT('\n', out[strlen(out) - 1]);
#else
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, readNode(&gp, "/dev/graph/main/prof", out, sizeof(out)));
#endif
}

TEST(graph_tree, ModesOfTheNodes) {
    char out[64];
    TEST_ASSERT_EQUAL_INT(
        -EPERM, readNode(&gp, "/dev/graph/main/ctl", out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(-EPERM, readNode(&gp, "/dev/graph/main/layers/0/list",
                                           out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(
        -EPERM, readNode(&gp, "/dev/graph/main/grids/0/ctl", out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(-EPERM, writeNode(&gp, "/dev/graph/main/info", "x"));
    TEST_ASSERT_EQUAL_INT(-EPERM, writeNode(&gp, "/dev/graph/main/stats", "x"));
    TEST_ASSERT_EQUAL_INT(PROF_WRITE_RC,
                          writeNode(&gp, "/dev/graph/main/prof", "x"));
    TEST_ASSERT_EQUAL_INT(-EISDIR, writeNode(&gp, "/dev/graph/main", "x"));
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          writeNode(&gp, "/dev/graph/main/ctl", "nope"));
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          writeNode(&gp, "/dev/graph/main/ctl", "blank"));
}

TEST(graph_tree, LayerListWriteErrorsKeepTheStagedList) {
    uint8_t bad[16] = {0};
    TEST_ASSERT_EQUAL_INT(
        -EINVAL,
        writeBytes(&gp, "/dev/graph/main/layers/0/list", bad, sizeof(bad)));
    static uint8_t big[1025];
    TEST_ASSERT_EQUAL_INT(
        -ENOSPC,
        writeBytes(&gp, "/dev/graph/main/layers/0/list", big, sizeof(big)));
    drawRect(&gp, 0, 4, 4, 8, 8, RED);
    TEST_ASSERT_EQUAL_INT(
        -EINVAL,
        writeBytes(&gp, "/dev/graph/main/layers/0/list", bad, sizeof(bad)));
    TEST_ASSERT_GREATER_THAN(0,
                             writeNode(&gp, "/dev/graph/main/ctl", "commit"));
    TEST_ASSERT_TRUE(waitPixel("main", 6, 6, RED));
}

TEST(graph_tree, TransformOpacityAndClipNodes) {
    char out[160];
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/layers/0/xform", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("0.0000 0.0000 0.0000 0.0000 0.0000 1.0000 "
                             "0.0000 0.0000 0.0000 0\n",
                             out);
    TEST_ASSERT_EQUAL_INT(20, writeNode(&gp, "/dev/graph/main/layers/0/xform",
                                        "1 2 3 4 5 2 0 0 0 0\n"));
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/layers/0/xform", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("1.0000 2.0000 3.0000 4.0000 5.0000 2.0000 "
                             "0.0000 0.0000 0.0000 0\n",
                             out);
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/layers/0/xform", "1 2 3"));
    TEST_ASSERT_EQUAL_INT(
        2, writeNode(&gp, "/dev/graph/main/layers/1/opacity", "50"));
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/layers/1/opacity", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("50\n", out);
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/layers/1/opacity", "101"));
    TEST_ASSERT_EQUAL_INT(
        8, writeNode(&gp, "/dev/graph/main/layers/0/clip", "1 2 3 4\n"));
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/layers/0/clip", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("1 2 3 4\n", out);
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/layers/0/clip", "0 0 65 1"));
}

TEST(graph_tree, ImageNodes) {
    char out[32];
    TEST_ASSERT_EQUAL_INT(
        4, writeNode(&gp, "/dev/graph/main/images/0/size", "8 8\n"));
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/images/0/size", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("8 8\n", out);
    TEST_ASSERT_EQUAL_INT(
        -ENOSPC, writeNode(&gp, "/dev/graph/main/images/1/size", "40 30"));
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/images/1/size", "0 3"));
    int fd = VfsOpen(gp.vfs, "/dev/graph/main/images/0/data", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);
    uint8_t px[128];
    memset(px, 0x77, sizeof(px));
    TEST_ASSERT_EQUAL_INT(128, VfsPwrite(gp.vfs, fd, px, sizeof(px), 0));
    TEST_ASSERT_EQUAL_INT(0, VfsPwrite(gp.vfs, fd, px, 4, 128));
    uint8_t back[8];
    TEST_ASSERT_EQUAL_INT(8, VfsPread(gp.vfs, fd, back, sizeof(back), 120));
    TEST_ASSERT_EQUAL_UINT8(0x77, back[7]);
    TEST_ASSERT_EQUAL_INT(0, VfsPread(gp.vfs, fd, back, sizeof(back), 128));
    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, VfsStat(gp.vfs, fd, &st));
    TEST_ASSERT_EQUAL_UINT64(128, st.size);
    VfsClose(gp.vfs, fd);
    TEST_ASSERT_EQUAL_INT(
        3, writeNode(&gp, "/dev/graph/main/images/0/size", "0 0"));
    fd = VfsOpen(gp.vfs, "/dev/graph/main/images/0/data", VFS_O_RDONLY);
    TEST_ASSERT_EQUAL_INT(0, VfsRead(gp.vfs, fd, back, sizeof(back)));
    VfsClose(gp.vfs, fd);
}

TEST(graph_tree, GridNodes) {
    char out[128];
    TEST_ASSERT_EQUAL_INT(
        5, writeNode(&gp, "/dev/graph/main/grids/0/size", "4 2 0"));
    TEST_ASSERT_EQUAL_INT(
        -ENOSPC, writeNode(&gp, "/dev/graph/main/grids/0/size", "9 9 0"));
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/grids/0/size", "4 2 2"));
    uint8_t cell[4];
    GraphBldCell(cell, 'A', 15, 1, 0);
    int fd = VfsOpen(gp.vfs, "/dev/graph/main/grids/0/cells", VFS_O_RDWR);
    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(4, VfsPwrite(gp.vfs, fd, cell, 4, 8));
    uint8_t back[4];
    TEST_ASSERT_EQUAL_INT(4, VfsPread(gp.vfs, fd, back, 4, 8));
    TEST_ASSERT_EQUAL_MEMORY(cell, back, 4);
    VfsClose(gp.vfs, fd);
    TEST_ASSERT_EQUAL_INT(
        8, writeNode(&gp, "/dev/graph/main/grids/0/ctl", "scroll 1"));
    fd = VfsOpen(gp.vfs, "/dev/graph/main/grids/0/cells", VFS_O_RDONLY);
    TEST_ASSERT_EQUAL_INT(4, VfsPread(gp.vfs, fd, back, 4, 8));
    VfsClose(gp.vfs, fd);
    TEST_ASSERT_EQUAL_UINT8(0, back[0]);
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/grids/0/ctl", "scroll x"));
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/grids/0/ctl", "flush"));
    char pal[16 * 5 + 1];
    for (int i = 0; i < 16; i++)
        memcpy(pal + 5 * i, "07e0\n", 5);
    TEST_ASSERT_EQUAL_INT(
        80, writeBytes(&gp, "/dev/graph/main/grids/0/palette", pal, 80));
    TEST_ASSERT_EQUAL_INT(
        80, readNode(&gp, "/dev/graph/main/grids/0/palette", out, sizeof(out)));
    TEST_ASSERT_EQUAL_INT(
        -EINVAL, writeNode(&gp, "/dev/graph/main/grids/0/palette", "zzzz\n"));
}

/***************************************/
TEST_GROUP(graph_render);
/***************************************/

TEST_SETUP(graph_render) {
    registerScreens(NULL);
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
}
TEST_TEAR_DOWN(graph_render) { teardown(); }

TEST(graph_render, CommitShowsTheListInTheScreenPixels) {
    drawRect(&gp, 0, 8, 8, 16, 16, RED);
    TEST_ASSERT_EQUAL_INT(0, pixelOf("main", 10, 10) == RED);
    TEST_ASSERT_EQUAL_INT(6, writeNode(&gp, "/dev/graph/main/ctl", "commit"));
    TEST_ASSERT_TRUE(waitPixel("main", 10, 10, RED));
    TEST_ASSERT_EQUAL_HEX16(0, pixelOf("main", 2, 2));
}

TEST(graph_render, StatsCountFramesWithDamage) {
    drawRect(&gp, 0, 8, 8, 16, 16, RED);
    writeNode(&gp, "/dev/graph/main/ctl", "commit");
    TEST_ASSERT_TRUE(waitPixel("main", 10, 10, RED));
    char out[128];
    unsigned frames = 0;
    for (int i = 0; i < WAIT_MS / 5 && frames == 0; i++) {
        readNode(&gp, "/dev/graph/main/stats", out, sizeof(out));
        TEST_ASSERT_EQUAL_INT(1, sscanf(out, "frames %u", &frames));
        msleep(5);
    }
    TEST_ASSERT_GREATER_OR_EQUAL(1, frames);
}

#ifdef CONFIG_WANTED_GRAPH_PROF
static unsigned long long profRows(const char *line) {
    unsigned long long rows = 0;
    const char *r = strstr(line, " rows ");
    if (r != NULL)
        (void)sscanf(r, " rows %llu", &rows);
    return rows;
}

/* A frame between two reads of one open does not tear its line. */
TEST(graph_render, ProfServesOneSnapshotPerOpen) {
    char a[512];
    char c[512];
    char b[512];
    drawRect(&gp, 0, 8, 8, 16, 16, RED);
    writeNode(&gp, "/dev/graph/main/ctl", "commit");
    TEST_ASSERT_TRUE(waitPixel("main", 10, 10, RED));
    msleep(50);

    int fd = VfsOpen(gp.vfs, "/dev/graph/main/prof", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL(0, fd);
    int got = VfsRead(gp.vfs, fd, a, 10);
    TEST_ASSERT_EQUAL_INT(10, got);
    TEST_ASSERT_GREATER_THAN(
        0, readNode(&gp, "/dev/graph/main/prof", c, sizeof(c)));

    drawRect(&gp, 0, 40, 30, 8, 8, RED);
    writeNode(&gp, "/dev/graph/main/ctl", "commit");
    TEST_ASSERT_TRUE(waitPixel("main", 42, 32, RED));
    b[0] = '\0';
    for (int i = 0; i < WAIT_MS / 5 && profRows(b) <= profRows(c); i++) {
        readNode(&gp, "/dev/graph/main/prof", b, sizeof(b));
        msleep(5);
    }
    TEST_ASSERT_GREATER_THAN(profRows(c), profRows(b));

    int n;
    while ((n = VfsRead(gp.vfs, fd, a + got, sizeof(a) - 1 - (size_t)got)) > 0)
        got += n;
    VfsClose(gp.vfs, fd);
    a[got] = '\0';
    TEST_ASSERT_EQUAL_STRING(c, a);
}
#endif

TEST(graph_render, BlankStopsFramesAndCommitReturnsAtOnce) {
    TEST_ASSERT_EQUAL_INT(8, writeNode(&gp, "/dev/graph/main/ctl", "blank on"));
    drawRect(&gp, 0, 8, 8, 16, 16, RED);
    TEST_ASSERT_EQUAL_INT(6, writeNode(&gp, "/dev/graph/main/ctl", "commit"));
    msleep(60);
    TEST_ASSERT_EQUAL_HEX16(0, pixelOf("main", 10, 10));
    TEST_ASSERT_EQUAL_INT(9,
                          writeNode(&gp, "/dev/graph/main/ctl", "blank off"));
    TEST_ASSERT_TRUE(waitPixel("main", 10, 10, RED));
}

TEST(graph_render, TransformMovesTheLayer) {
    drawRect(&gp, 0, 0, 0, 8, 8, RED);
    TEST_ASSERT_GREATER_THAN(0, writeNode(&gp, "/dev/graph/main/layers/0/xform",
                                          "20 20 0 0 0 1 0 0 0 0"));
    writeNode(&gp, "/dev/graph/main/ctl", "commit");
    TEST_ASSERT_TRUE(waitPixel("main", 22, 22, RED));
    TEST_ASSERT_EQUAL_HEX16(0, pixelOf("main", 2, 2));
}

/***************************************/
TEST_GROUP(graph_observe);
/***************************************/

TEST_SETUP(graph_observe) {
    registerScreens(NULL);
    TEST_ASSERT_TRUE(attachFb(&watcher, "screens=main,observe"));
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
}
TEST_TEAR_DOWN(graph_observe) { teardown(); }

#define DAMAGE_REC 8

TEST(graph_observe, AnObserverGetsOneRecordPerRenderedFrame) {
    drawRect(&gp, 0, 8, 8, 16, 16, RED);
    writeNode(&gp, "/dev/graph/main/ctl", "commit");
    int fd = VfsOpen(watcher.vfs, "/dev/fb/main/damage",
                     VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_TRUE(fd >= 0);
    uint8_t rec[DAMAGE_REC * 8];
    int n = 0;
    uint16_t lastY = 0;
    uint16_t lastH = 0;
    for (int i = 0; i < WAIT_MS / 5 && lastY + lastH < 24; i++) {
        n = VfsRead(watcher.vfs, fd, rec, sizeof(rec));
        for (int r = 0; r < n / DAMAGE_REC; r++) {
            lastY = (uint16_t)(rec[r * DAMAGE_REC + 2] |
                               (rec[r * DAMAGE_REC + 3] << 8));
            lastH = (uint16_t)(rec[r * DAMAGE_REC + 6] |
                               (rec[r * DAMAGE_REC + 7] << 8));
        }
        if (n <= 0)
            msleep(5);
    }
    VfsClose(watcher.vfs, fd);
    TEST_ASSERT_GREATER_OR_EQUAL(24, lastY + lastH);
    /* The observer's copy shows the frame. */
    fd = VfsOpen(watcher.vfs, "/dev/fb/main/data", VFS_O_RDONLY);
    uint8_t px[2];
    TEST_ASSERT_EQUAL_INT(2,
                          VfsPread(watcher.vfs, fd, px, 2, (10 * W + 10) * 2));
    VfsClose(watcher.vfs, fd);
    TEST_ASSERT_EQUAL_UINT8(RED & 0xFF, px[0]);
    TEST_ASSERT_EQUAL_UINT8(RED >> 8, px[1]);
}

TEST(graph_observe, AFrameWithNoDamageReportsNothing) {
    int fd = VfsOpen(watcher.vfs, "/dev/fb/main/damage",
                     VFS_O_RDONLY | VFS_O_NONBLOCK);
    uint8_t rec[DAMAGE_REC * 64];
    msleep(150); /* the first frame clears the screen */
    while (VfsRead(watcher.vfs, fd, rec, sizeof(rec)) > 0)
        ;
    msleep(150);
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsRead(watcher.vfs, fd, rec, sizeof(rec)));
    VfsClose(watcher.vfs, fd);
}

/***************************************/
TEST_GROUP(graph_sink);
/***************************************/

static int sinkSends;
static int sinkBlanks;
static int sinkStripAllocs;
static int sinkStripFrees;
static volatile int sinkHold;
static int sinkLastY;
static uint16_t sinkPixel;
static uint16_t sinkStripMem[2][OTHER_W * 16];

static int fakeSend(void *backing, int y0, int rows, const uint16_t *px) {
    (void)backing;
    while (sinkHold)
        msleep(1);
    sinkSends++;
    sinkLastY = y0;
    if (y0 <= 4 && y0 + rows > 4)
        sinkPixel = px[(4 - y0) * OTHER_W + 4];
    return 0;
}

static int fakeBlank(void *backing, bool on) {
    (void)backing;
    sinkBlanks += on ? 1 : 100;
    return 0;
}

static uint16_t *fakeStripAlloc(void *backing, size_t bytes) {
    (void)backing;
    TEST_ASSERT_EQUAL_UINT(OTHER_W * 16 * 2, bytes);
    return sinkStripMem[sinkStripAllocs++];
}

static void fakeStripFree(void *backing, uint16_t *strip) {
    (void)backing;
    (void)strip;
    sinkStripFrees++;
}

static const graph_sink_ops_t fakeOps = {
    fakeSend, NULL, NULL, fakeBlank, fakeStripAlloc, fakeStripFree};

TEST_SETUP(graph_sink) {
    registerScreens("panel");
    sinkSends = sinkBlanks = sinkStripAllocs = sinkStripFrees = 0;
    sinkHold = 0;
    sinkPixel = 0;
    graph_sink_cfg_t cfg = {30, -1, 0};
    TEST_ASSERT_EQUAL_INT(0, GraphSinkAttach("panel", &fakeOps, NULL, &cfg));
}
TEST_TEAR_DOWN(graph_sink) {
    sinkHold = 0;
    teardown();
}

#define PANEL_GRANT "screens=panel,layers=1,list=256"

TEST(graph_sink, AttachRules) {
    TEST_ASSERT_EQUAL_INT(-EEXIST,
                          GraphSinkAttach("panel", &fakeOps, NULL, NULL));
    TEST_ASSERT_EQUAL_INT(-ENOENT,
                          GraphSinkAttach("nope", &fakeOps, NULL, NULL));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphSinkAttach("main", NULL, NULL, NULL));
}

TEST(graph_sink, RowsReachTheSinkAndTheBoardAllocatesTheStrips) {
    TEST_ASSERT_TRUE(attachGraph(&gp, PANEL_GRANT));
    TEST_ASSERT_EQUAL_INT(2, sinkStripAllocs);
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    GraphBldRect(&b, RED, 0, 0, 0, GRAPH_BLD_Q(16), GRAPH_BLD_Q(16));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(
        (int)n,
        writeBytes(&gp, "/dev/graph/panel/layers/0/list", buf, (size_t)n));
    writeNode(&gp, "/dev/graph/panel/ctl", "commit");
    for (int i = 0; i < WAIT_MS / 5 && sinkPixel != RED; i++)
        msleep(5);
    TEST_ASSERT_EQUAL_HEX16(RED, sinkPixel);
    char out[64];
    readNode(&gp, "/dev/graph/panel/info", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("32 16 rgb565 30 1 0 0\n", out);
    detach(&gp);
    TEST_ASSERT_EQUAL_INT(2, sinkStripFrees);
}

TEST(graph_sink, BlankReachesTheSink) {
    TEST_ASSERT_TRUE(attachGraph(&gp, PANEL_GRANT));
    writeNode(&gp, "/dev/graph/panel/ctl", "blank on");
    writeNode(&gp, "/dev/graph/panel/ctl", "blank off");
    TEST_ASSERT_EQUAL_INT(101, sinkBlanks);
}

TEST(graph_sink, APixelessScreenRefusesFbGrantsAndAGrantWithoutASink) {
    TEST_ASSERT_NULL(VfsFbInit(NULL, "screens=panel"));
    TEST_ASSERT_NULL(VfsFbInit(NULL, "screens=panel,observe"));
    TEST_ASSERT_TRUE(attachGraph(&gp, PANEL_GRANT));
    TEST_ASSERT_NULL(VfsFbInit(NULL, "screens=panel,observe"));
    detach(&gp);
    GraphSinksReset();
    TEST_ASSERT_NULL(VfsGraphInit(NULL, PANEL_GRANT));
}

TEST(graph_sink, AnObserverAndASinkNeverShareAScreen) {
    TEST_ASSERT_TRUE(attachFb(&watcher, "screens=main,observe"));
    TEST_ASSERT_EQUAL_INT(-EBUSY,
                          GraphSinkAttach("main", &fakeOps, NULL, NULL));
    detach(&watcher);
    TEST_ASSERT_EQUAL_INT(0, GraphSinkAttach("main", &fakeOps, NULL, NULL));
    TEST_ASSERT_FALSE(attachFb(&watcher, "screens=main,observe"));
}

TEST(graph_sink, AStopInterruptsABlockedCommit) {
    TEST_ASSERT_TRUE(attachGraph(&gp, PANEL_GRANT));
    int wake = PlatformWakeCreate();
    TEST_ASSERT_TRUE(wake >= 0);
    gp.drv->SetWake(gp.drv->ctx, wake);
    /* Wait for the first frame to be in flight, held in the sink. */
    sinkHold = 1;
    for (int i = 0; i < WAIT_MS && sinkSends == 0; i++) {
        if (sinkSends == 0)
            msleep(1);
        if (i > 50)
            break;
    }
    sinkHold = 0;
    msleep(150);
    sinkHold = 1;
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    GraphBldRect(&b, RED, 0, 0, 0, GRAPH_BLD_Q(4), GRAPH_BLD_Q(4));
    long n = GraphBldEnd(&b);
    /* Rewrite the layer so the next frame has damage, then block it. */
    writeBytes(&gp, "/dev/graph/panel/layers/0/list", buf, (size_t)n);
    PlatformWakeRaise(wake);
    int rc = writeNode(&gp, "/dev/graph/panel/ctl", "commit");
    sinkHold = 0;
    TEST_ASSERT_TRUE(rc == -EINTR || rc == 6);
    PlatformWakeClose(wake);
}

/***************************************/
TEST_GROUP(graph_native);
/***************************************/

static volatile int released;

static void onReleased(void *arg) {
    (void)arg;
    released++;
}

static graph_claim_t claimOf(const char *screen) {
    graph_claim_t c = {screen, 2, 1024, 1, 1024, 1, 40, onReleased, NULL, NULL};
    return c;
}

static void clientRect(graph_client_t *c, int x, int y, int w, int h,
                       uint16_t colour) {
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 1, 1);
    GraphBldRect(&b, colour, 0, GRAPH_BLD_Q(x), GRAPH_BLD_Q(y), GRAPH_BLD_Q(w),
                 GRAPH_BLD_Q(h));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(0, GraphClientList(c, 0, buf, (size_t)n));
}

TEST_SETUP(graph_native) {
    registerScreens("aux");
    released = 0;
}
TEST_TEAR_DOWN(graph_native) { teardown(); }

TEST(graph_native, ClaimErrors) {
    int err = 0;
    graph_claim_t c = claimOf("nope");
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-ENOENT, err);
    c = claimOf("aux");
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-EINVAL, err);
    c = claimOf("main");
    c.layers = 0;
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-EINVAL, err);
    c = claimOf("main");
    c.listBytes = 8;
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-EINVAL, err);
    static const uint32_t tooSmall[] = {1024, 8};
    c = claimOf("main");
    c.listBytes = 0;
    c.layerBytes = tooSmall;
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-EINVAL, err);
    static const uint32_t tooBig[] = {1024, 65537};
    c = claimOf("main");
    c.listBytes = 0;
    c.layerBytes = tooBig;
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-EINVAL, err);
}

TEST(graph_native, EachLayerTakesTheListSizeTheClaimGivesIt) {
    static const uint32_t sizes[] = {64, 128};
    uint8_t buf[128];
    graph_bld_t b;
    int err = 0;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 1);
    for (int i = 0; i < 4; i++)
        GraphBldRect(&b, RED, 0, GRAPH_BLD_Q(i), GRAPH_BLD_Q(i), GRAPH_BLD_Q(4),
                     GRAPH_BLD_Q(4));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_GREATER_THAN(64, n);
    TEST_ASSERT_LESS_OR_EQUAL(128, n);
    graph_claim_t c = claimOf("main");
    c.listBytes = 0;
    c.layerBytes = sizes;
    graph_client_t *cl = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(cl);
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphClientList(cl, 0, buf, (size_t)n));
    TEST_ASSERT_EQUAL_INT(0, GraphClientList(cl, 1, buf, (size_t)n));
    GraphRelease(cl);
}

TEST(graph_native, ADrawsThroughTheSameNodesAsAGrant) {
    int err = 0;
    graph_claim_t c = claimOf("main");
    graph_client_t *cl = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(cl);
    clientRect(cl, 8, 8, 16, 16, RED);
    uint8_t bad[16] = {0};
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphClientList(cl, 0, bad, sizeof(bad)));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphClientXform(cl, 0, "1 2"));
    TEST_ASSERT_EQUAL_INT(0, GraphClientXform(cl, 0, "0 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphClientList(cl, 2, bad, sizeof(bad)));
    TEST_ASSERT_EQUAL_INT(0, GraphClientCommit(cl));
    TEST_ASSERT_TRUE(waitPixel("main", 10, 10, RED));
    GraphRelease(cl);
}

TEST(graph_native, AGrantTakesTheScreenOverAndTheClientIsNotified) {
    int err = 0;
    graph_claim_t c = claimOf("main");
    graph_client_t *cl = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(cl);
    TEST_ASSERT_NULL(
        GraphClaim(&c, &err)); /* a native claim on a held screen */
    TEST_ASSERT_EQUAL_INT(-EBUSY, err);
    clientRect(cl, 8, 8, 16, 16, RED);
    GraphClientCommit(cl);
    TEST_ASSERT_TRUE(waitPixel("main", 10, 10, RED));

    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
    TEST_ASSERT_EQUAL_INT(1, released);
    TEST_ASSERT_EQUAL_INT(-ENODEV, GraphClientCommit(cl));
    TEST_ASSERT_EQUAL_INT(-ENODEV,
                          GraphClientXform(cl, 0, "0 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_NULL(GraphClaim(&c, &err));
    TEST_ASSERT_EQUAL_INT(-EBUSY, err);
    detach(&gp);
    GraphRelease(cl);
    cl = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(cl);
    GraphRelease(cl);
    TEST_ASSERT_EQUAL_INT(1, released);
}

TEST(graph_native, AnFbWriterTakesTheScreenOverToo) {
    int err = 0;
    graph_claim_t c = claimOf("main");
    graph_client_t *cl = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(cl);
    TEST_ASSERT_TRUE(attachFb(&other, "screens=main"));
    TEST_ASSERT_EQUAL_INT(1, released);
    TEST_ASSERT_EQUAL_INT(-ENODEV, GraphClientBlank(cl, true));
    GraphRelease(cl);
}

static graph_client_t *selfRelease;

static void releaseInCallback(void *arg) {
    (void)arg;
    GraphRelease(selfRelease);
    selfRelease = NULL;
    released++;
}

TEST(graph_native, TheReleaseCallbackMayReleaseTheClient) {
    int err = 0;
    graph_claim_t c = claimOf("main");
    c.Released = releaseInCallback;
    selfRelease = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(selfRelease);
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
    TEST_ASSERT_EQUAL_INT(1, released);
    TEST_ASSERT_NULL(selfRelease);
}

static volatile bool racing;

static void *claimLoop(void *arg) {
    (void)arg;
    while (racing) {
        int err = 0;
        graph_claim_t c = claimOf("main");
        GraphRelease(GraphClaim(&c, &err));
    }
    return NULL;
}

TEST(graph_native, ClaimsAndReleasesRaceGrantTakeoversSafely) {
    pthread_t t;
    racing = true;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, claimLoop, NULL));
    for (int i = 0; i < 200; i++) {
        if (attachGraph(&gp, GRANT))
            detach(&gp);
    }
    racing = false;
    pthread_join(t, NULL);
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
}

TEST(graph_native, ReleaseFreesTheScreen) {
    int err = 0;
    graph_claim_t c = claimOf("main");
    GraphRelease(GraphClaim(&c, &err));
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
    TEST_ASSERT_EQUAL_INT(0, released);
}

TEST(graph_native, TheOwnerQueryFollowsTheScreen) {
    int err = 0;
    graph_claim_t c = claimOf("main");
    TEST_ASSERT_EQUAL_INT(FB_OWNER_NONE, FbScreenOwner("main"));
    TEST_ASSERT_EQUAL_INT(FB_OWNER_NONE, FbScreenOwner("nope"));
    TEST_ASSERT_EQUAL_INT(FB_OWNER_NONE, FbScreenOwner(NULL));
    graph_client_t *cl = GraphClaim(&c, &err);
    TEST_ASSERT_NOT_NULL(cl);
    TEST_ASSERT_EQUAL_INT(FB_OWNER_NATIVE, FbScreenOwner("main"));
    TEST_ASSERT_TRUE(attachGraph(&gp, GRANT));
    TEST_ASSERT_EQUAL_INT(FB_OWNER_GRAPH, FbScreenOwner("main"));
    detach(&gp);
    TEST_ASSERT_EQUAL_INT(FB_OWNER_NONE, FbScreenOwner("main"));
    GraphRelease(cl);
}

TEST_GROUP_RUNNER(graph_grant) {
    RUN_TEST_CASE(graph_grant, MalformedGrantsFailTheLaunch);
    RUN_TEST_CASE(graph_grant, TheLargestGrantListsItsLayersAndGrids);
    RUN_TEST_CASE(graph_grant, OutOfRangeLimitsFailTheLaunch);
    RUN_TEST_CASE(graph_grant, MoreSizesThanTheMostLayersFailTheLaunch);
    RUN_TEST_CASE(graph_grant, EachLayerTakesTheListSizeTheGrantGivesIt);
    RUN_TEST_CASE(graph_grant, ScreenNameRules);
    RUN_TEST_CASE(graph_grant, OnlyRgb565ScreensAreGranted);
    RUN_TEST_CASE(graph_grant, ASecondOwnerFailsItsLaunch);
}

TEST_GROUP_RUNNER(graph_tree) {
    RUN_TEST_CASE(graph_tree, DirectoriesListTheGrantedNodes);
    RUN_TEST_CASE(graph_tree, UngrantedNamesAndNumbersAreEnoent);
    RUN_TEST_CASE(graph_tree, InfoAndStatsFormats);
    RUN_TEST_CASE(graph_tree, ModesOfTheNodes);
    RUN_TEST_CASE(graph_tree, LayerListWriteErrorsKeepTheStagedList);
    RUN_TEST_CASE(graph_tree, TransformOpacityAndClipNodes);
    RUN_TEST_CASE(graph_tree, ImageNodes);
    RUN_TEST_CASE(graph_tree, GridNodes);
}

TEST_GROUP_RUNNER(graph_render) {
    RUN_TEST_CASE(graph_render, CommitShowsTheListInTheScreenPixels);
    RUN_TEST_CASE(graph_render, StatsCountFramesWithDamage);
#ifdef CONFIG_WANTED_GRAPH_PROF
    RUN_TEST_CASE(graph_render, ProfServesOneSnapshotPerOpen);
#endif
    RUN_TEST_CASE(graph_render, BlankStopsFramesAndCommitReturnsAtOnce);
    RUN_TEST_CASE(graph_render, TransformMovesTheLayer);
}

TEST_GROUP_RUNNER(graph_observe) {
    RUN_TEST_CASE(graph_observe, AnObserverGetsOneRecordPerRenderedFrame);
    RUN_TEST_CASE(graph_observe, AFrameWithNoDamageReportsNothing);
}

TEST_GROUP_RUNNER(graph_sink) {
    RUN_TEST_CASE(graph_sink, AttachRules);
    RUN_TEST_CASE(graph_sink, RowsReachTheSinkAndTheBoardAllocatesTheStrips);
    RUN_TEST_CASE(graph_sink, BlankReachesTheSink);
    RUN_TEST_CASE(graph_sink,
                  APixelessScreenRefusesFbGrantsAndAGrantWithoutASink);
    RUN_TEST_CASE(graph_sink, AnObserverAndASinkNeverShareAScreen);
    RUN_TEST_CASE(graph_sink, AStopInterruptsABlockedCommit);
}

TEST_GROUP_RUNNER(graph_native) {
    RUN_TEST_CASE(graph_native, ClaimErrors);
    RUN_TEST_CASE(graph_native, EachLayerTakesTheListSizeTheClaimGivesIt);
    RUN_TEST_CASE(graph_native, ADrawsThroughTheSameNodesAsAGrant);
    RUN_TEST_CASE(graph_native, AGrantTakesTheScreenOverAndTheClientIsNotified);
    RUN_TEST_CASE(graph_native, AnFbWriterTakesTheScreenOverToo);
    RUN_TEST_CASE(graph_native, TheReleaseCallbackMayReleaseTheClient);
    RUN_TEST_CASE(graph_native, ClaimsAndReleasesRaceGrantTakeoversSafely);
    RUN_TEST_CASE(graph_native, ReleaseFreesTheScreen);
    RUN_TEST_CASE(graph_native, TheOwnerQueryFollowsTheScreen);
}
