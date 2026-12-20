/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <math.h>
#include <string.h>

#include <graph/graph-core.h>
#include <graph/graph-internal.h>
#include <graph/graph-xform.h>

#include "../sdk/graph/graph.h"

/* The graph core against a fake clock: staging and commit, layer motion,
 * images, grids, and damage. */

#define W 64
#define H 48
#define STRIP 8
#define LISTB 2048
#define IMG_BYTES 1024
#define CELLS 40
#define FRAME_US 16667ULL
#define RED 0xF800
#define GREEN 0x07E0

static graph_t *g;
static uint16_t screen[W * H];
static int sends;
static int sentRows;
static int doneFirst;
static int doneLast;
static uint64_t clockUs;

static int sinkSend(void *ctx, int y0, int rows, const uint16_t *px) {
    (void)ctx;
    memcpy(screen + (size_t)y0 * W, px, (size_t)rows * W * sizeof(uint16_t));
    sends++;
    sentRows += rows;
    return 0;
}

static void sinkDone(void *ctx, int y0, int y1) {
    (void)ctx;
    doneFirst = y0;
    doneLast = y1;
}

static const graph_sink_t sink = {sinkSend, NULL, sinkDone, NULL};

static int frame(void) {
    sends = 0;
    sentRows = 0;
    int rc = GraphFrame(g, clockUs, &sink);
    TEST_ASSERT_GREATER_OR_EQUAL(0, rc);
    clockUs += FRAME_US;
    return rc;
}

static void setupGraph(void) {
    graph_cfg_t cfg = {W,         H,     4,     2,    2,           LISTB,
                       IMG_BYTES, CELLS, STRIP, 2000, {NULL, NULL}};
    g = GraphNew(&cfg);
    TEST_ASSERT_NOT_NULL(g);
    memset(screen, 0xAA, sizeof(screen));
    clockUs = 1000000;
    frame(); /* the empty first frame clears the screen */
}

TEST_GROUP(graph_core);
TEST_SETUP(graph_core) { setupGraph(); }
TEST_TEAR_DOWN(graph_core) {
    GraphFree(g);
    g = NULL;
}

/* Stage a list of one rectangle on `layer`. */
static void stageRect(unsigned layer, int x, int y, int w, int h,
                      uint16_t colour) {
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    GraphBldRect(&b, colour, 0, GRAPH_BLD_Q(x), GRAPH_BLD_Q(y), GRAPH_BLD_Q(w),
                 GRAPH_BLD_Q(h));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(0, GraphLayerList(g, layer, buf, (size_t)n));
}

static void setXform(unsigned layer, const char *text) {
    TEST_ASSERT_EQUAL_INT(0, GraphLayerXformSet(g, layer, text, strlen(text)));
}

static void commit(void) { GraphCommit(g, clockUs); }

TEST(graph_core, FirstFrameClearsTheScreen) {
    for (size_t i = 0; i < W * H; i++)
        TEST_ASSERT_EQUAL_HEX16(0, screen[i]);
}

TEST(graph_core, StagedChangesStayInvisibleUntilCommit) {
    stageRect(0, 4, 4, 8, 8, RED);
    TEST_ASSERT_EQUAL_INT(0, frame());
    TEST_ASSERT_EQUAL_HEX16(0, screen[6 * W + 6]);
    commit();
    TEST_ASSERT_GREATER_THAN(0, frame());
    TEST_ASSERT_EQUAL_HEX16(RED, screen[6 * W + 6]);
}

TEST(graph_core, CommitShowsEveryLayerChangeTogether) {
    stageRect(0, 0, 0, 8, 8, RED);
    stageRect(1, 20, 20, 8, 8, GREEN);
    setXform(0, "10 0 0 0 0 1 0 0 0 0");
    commit();
    frame();
    TEST_ASSERT_EQUAL_HEX16(RED, screen[2 * W + 12]);
    TEST_ASSERT_EQUAL_HEX16(GREEN, screen[22 * W + 22]);
}

TEST(graph_core, ACommitDuringARenderWaitsForTheNextFrame) {
    stageRect(0, 0, 0, 8, 8, RED);
    commit();
    frame();
    /* A frame is prepared, then a new commit lands before it renders. */
    stageRect(0, 0, 0, 8, 8, GREEN);
    stageRect(1, 30, 30, 8, 8, GREEN);
    sends = 0;
    GraphFramePrepare(g, clockUs);
    commit();
    GraphFrameRender(g, &sink);
    GraphFrameEnd(g);
    TEST_ASSERT_EQUAL_HEX16(RED, screen[2 * W + 2]);
    TEST_ASSERT_EQUAL_HEX16(0, screen[32 * W + 32]);
    clockUs += FRAME_US;
    frame();
    TEST_ASSERT_EQUAL_HEX16(GREEN, screen[2 * W + 2]);
    TEST_ASSERT_EQUAL_HEX16(GREEN, screen[32 * W + 32]);
}

TEST(graph_core, CommitNumbersFollowTheApplication) {
    uint32_t n = GraphCommit(g, clockUs);
    TEST_ASSERT_EQUAL_UINT32(1, n);
    TEST_ASSERT_EQUAL_UINT32(0, GraphCommitApplied(g));
    frame();
    TEST_ASSERT_EQUAL_UINT32(1, GraphCommitApplied(g));
}

TEST(graph_core, InvalidListLeavesTheStagedListUnchanged) {
    stageRect(0, 4, 4, 8, 8, RED);
    uint8_t bad[16] = {0};
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerList(g, 0, bad, sizeof(bad)));
    static uint8_t big[LISTB + 8];
    memset(big, 0, sizeof(big));
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphLayerList(g, 0, big, sizeof(big)));
    commit();
    frame();
    TEST_ASSERT_EQUAL_HEX16(RED, screen[6 * W + 6]);
}

/* ── Transform text ──────────────────────────────────────────────────────── */

static int xf(const char *t) {
    graph_xf_t x;
    return GraphXfParse(&x, t, strlen(t));
}

TEST(graph_core, XformFormatAndRanges) {
    TEST_ASSERT_EQUAL_INT(0, xf("0 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(0, xf("0 0 0 0 0 1 0 0 0 0\n"));
    TEST_ASSERT_EQUAL_INT(0, xf("4000000 -4000000 -4000000 4000000 3600 64 "
                                "100000 -100000 -3600 10000"));
    TEST_ASSERT_EQUAL_INT(0, xf("-0.0001 1.5 0.25 3999999 -3600.0 0.01 0 0 "
                                "3600 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("4000000.0001 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 3601 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 0.0099 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 0 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 64.0001 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 100000.0001 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 0 0 3600.0001 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 0 0 0 10001"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 0 0 0 1.5"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 0 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0  0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf(" 0 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0 0 0 0 0 1 0 0 0 0 "));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("0.00001 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("12345678 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("1. 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf(".5 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("+1 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf("1e3 0 0 0 0 1 0 0 0 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, xf(""));
}

TEST(graph_core, XformWriteFailureKeepsTheStagedValueAndReadsBack) {
    setXform(0, "1.5 2 3.25 4 370 2 5 6 7 100");
    char out[160];
    size_t n = GraphLayerXformGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("1.5000 2.0000 3.2500 4.0000 10.0000 2.0000 "
                             "5.0000 6.0000 7.0000 100\n",
                             out);
    const char *bad = "1 2 3";
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerXformSet(g, 0, bad, strlen(bad)));
    n = GraphLayerXformGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("1.5000 2.0000 3.2500 4.0000 10.0000 2.0000 "
                             "5.0000 6.0000 7.0000 100\n",
                             out);
    setXform(0, "0 0 0 0 -90 1 0 0 0 0");
    n = GraphLayerXformGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("0.0000 0.0000 0.0000 0.0000 270.0000 1.0000 "
                             "0.0000 0.0000 0.0000 0\n",
                             out);
}

TEST(graph_core, OpacityAndClipText) {
    char out[64];
    TEST_ASSERT_EQUAL_INT(0, GraphLayerOpacitySet(g, 0, "42\n", 3));
    size_t n = GraphLayerOpacityGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("42\n", out);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerOpacitySet(g, 0, "101", 3));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerOpacitySet(g, 0, "-1", 2));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerOpacitySet(g, 0, "5.5", 3));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerOpacitySet(g, 0, "", 0));
    n = GraphLayerOpacityGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("42\n", out);

    TEST_ASSERT_EQUAL_INT(0, GraphLayerClipSet(g, 0, "1 2 30 40", 9));
    n = GraphLayerClipGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("1 2 30 40\n", out);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerClipSet(g, 0, "0 0 65 10", 9));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerClipSet(g, 0, "0 0 10 49", 9));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerClipSet(g, 0, "-1 0 10 10", 10));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphLayerClipSet(g, 0, "0 0 10", 6));
    TEST_ASSERT_EQUAL_INT(0, GraphLayerClipSet(g, 0, "64 48 0 0", 9));
    TEST_ASSERT_EQUAL_INT(0, GraphLayerClipSet(g, 0, "0 0 64 48", 9));
}

/* ── Motion ──────────────────────────────────────────────────────────────── */

static void mapOf(const graph_pose_t *p, double x, double y, double *ox,
                  double *oy) {
    float m[6];
    GraphPoseMatrix(p, m);
    *ox = m[0] * x + m[2] * y + m[4];
    *oy = m[1] * x + m[3] * y + m[5];
}

TEST(graph_core, MovingAndTurningLayerKeepsQAtA) {
    graph_xf_t x;
    GraphXfParse(&x, "30 20 100 50 10 2 12 -7 45 0", 28);
    for (double dt = 0.0; dt < 2.0; dt += 0.1) {
        graph_pose_t p;
        GraphXfPose(&x, dt, &p);
        double sx, sy;
        mapOf(&p, p.px, p.py, &sx, &sy);
        TEST_ASSERT_FLOAT_WITHIN((float)(0.01), (float)(30.0), (float)(sx));
        TEST_ASSERT_FLOAT_WITHIN((float)(0.01), (float)(20.0), (float)(sy));
    }
}

/* The screen x of the first lit pixel on row `y`, or -1. */
static int firstX(int y) {
    for (int x = 0; x < W; x++) {
        if (screen[y * W + x] != 0)
            return x;
    }
    return -1;
}

TEST(graph_core, VelocityMovesALayerEveryFrameThenHolds) {
    stageRect(0, 0, 10, 4, 4, RED);
    setXform(0,
             "0 0 0 0 0 1 -20 0 0 0"); /* q moves left: content moves right */
    commit();
    frame();
    int x0 = firstX(11);
    TEST_ASSERT_EQUAL_INT(0, x0);
    uint64_t t0 = clockUs - FRAME_US;
    int last = x0;
    for (int i = 0; i < 20; i++) {
        frame();
        int x = firstX(11);
        TEST_ASSERT_GREATER_OR_EQUAL(last, x);
        last = x;
    }
    /* Run past the extrapolation limit (2 s): the layer stops at 40 px. */
    clockUs = t0 + 5000000ULL;
    frame();
    int held = firstX(11);
    clockUs += 3000000ULL;
    int rc = frame();
    TEST_ASSERT_EQUAL_INT(0, rc);
    TEST_ASSERT_EQUAL_INT(held, firstX(11));
    TEST_ASSERT_INT_WITHIN(1, 40, held);
}

TEST(graph_core, EaseJoinsTheExtrapolatedPathWithoutAJump) {
    graph_layer_t *l;
    stageRect(0, 0, 0, 4, 4, RED);
    setXform(0, "0 0 0 0 0 1 0 0 0 0");
    commit();
    frame();
    uint64_t t0 = clockUs;
    setXform(0, "50 0 0 0 0 1 100 0 0 1000");
    GraphCommit(g, t0);
    frame();
    l = &g->layers[0];
    graph_pose_t before;
    graph_pose_t after;
    graph_pose_t at;
    GraphLayerPose(g, l, t0 + 999000, &before);
    GraphLayerPose(g, l, t0 + 1001000, &after);
    GraphLayerPose(g, l, t0 + 500000, &at);
    /* Half way: a is half way along the ease. */
    TEST_ASSERT_FLOAT_WITHIN((float)(0.5), (float)(25.0), (float)(at.ax));
    /* The pose is continuous across the end of the ease. */
    TEST_ASSERT_FLOAT_WITHIN((float)(0.3), (float)(before.px),
                             (float)(after.px - 0.2));
    TEST_ASSERT_FLOAT_WITHIN((float)(0.01), (float)(50.0), (float)(after.ax));
    TEST_ASSERT_FLOAT_WITHIN((float)(0.5), (float)(100.0 * 1.001),
                             (float)(after.px));
}

TEST(graph_core, RotationEasesTheShortWayAndZoomGeometrically) {
    graph_pose_t from = {0, 0, 0, 0, 350.0, 1.0};
    graph_pose_t to = {0, 0, 0, 0, 10.0, 4.0};
    graph_pose_t mid;
    GraphPoseEase(&from, &to, 0.5, &mid);
    double r = fmod(mid.rot + 360.0, 360.0);
    TEST_ASSERT_FLOAT_WITHIN((float)(0.5), (float)(0.0),
                             (float)(r > 180.0 ? r - 360.0 : r));
    TEST_ASSERT_FLOAT_WITHIN((float)(0.01), (float)(2.0), (float)(mid.zoom));
    /* Exactly 180 degrees goes clockwise. */
    from.rot = 0.0;
    to.rot = 180.0;
    to.zoom = 1.0;
    GraphPoseEase(&from, &to, 0.5, &mid);
    TEST_ASSERT_FLOAT_WITHIN((float)(0.01), (float)(90.0), (float)(mid.rot));
    from.rot = 180.0;
    to.rot = 0.0;
    GraphPoseEase(&from, &to, 0.5, &mid);
    TEST_ASSERT_FLOAT_WITHIN((float)(0.01), (float)(270.0),
                             (float)(fmod(mid.rot + 360.0, 360.0)));
    /* An ease curve starts and ends flat. */
    from.rot = 0;
    to.rot = 90;
    graph_pose_t q;
    GraphPoseEase(&from, &to, 0.05, &q);
    TEST_ASSERT_TRUE(q.rot < 2.0);
    GraphPoseEase(&from, &to, 0.95, &q);
    TEST_ASSERT_TRUE(q.rot > 88.0);
}

TEST(graph_core, AnUnrotatedPoseMapsWithoutTurning) {
    graph_pose_t p = {30.0, 20.0, 100.0, 50.0, 0.0, 2.0};
    float m[6];
    GraphPoseMatrix(&p, m);
    TEST_ASSERT_TRUE(m[0] == 2.0f && m[3] == 2.0f);
    TEST_ASSERT_TRUE(m[1] == 0.0f && m[2] == 0.0f);
    TEST_ASSERT_TRUE(m[4] == -170.0f && m[5] == -80.0f);
}

TEST(graph_core, AnEaseWithEqualEndsKeepsRotationAndZoomExact) {
    graph_pose_t from = {0, 0, 0, 0, 37.5, 1.25};
    graph_pose_t to = {50, 0, 0, 0, 37.5, 1.25};
    graph_pose_t mid;
    GraphPoseEase(&from, &to, 0.3, &mid);
    TEST_ASSERT_TRUE(mid.rot == 37.5);
    TEST_ASSERT_TRUE(mid.zoom == 1.25);
    TEST_ASSERT_TRUE(mid.ax > 0.0 && mid.ax < 50.0);
}

TEST(graph_core, ASettledScreenSkipsItsLayers) {
    stageRect(0, 0, 10, 4, 4, RED);
    commit();
    frame();
    frame();
    uint32_t quiet = g->quietFrames;
    int sent = sends;
    TEST_ASSERT_EQUAL_INT(0, frame());
    TEST_ASSERT_EQUAL_UINT32(quiet + 1, g->quietFrames);
    TEST_ASSERT_EQUAL_INT(sent, sends);
    TEST_ASSERT_EQUAL_INT(0, firstX(11));
}

TEST(graph_core, AMovingLayerIsNotSkippedUntilItsVelocityRunsOut) {
    stageRect(0, 0, 10, 4, 4, RED);
    setXform(0, "0 0 0 0 0 1 -20 0 0 0");
    commit();
    frame();
    uint64_t t0 = clockUs - FRAME_US;
    uint32_t quiet = g->quietFrames;
    for (int i = 0; i < 10; i++)
        frame();
    TEST_ASSERT_EQUAL_UINT32(quiet, g->quietFrames);
    clockUs = t0 + 5000000ULL;
    frame();
    TEST_ASSERT_EQUAL_UINT32(quiet, g->quietFrames);
    int held = firstX(11);
    frame();
    TEST_ASSERT_EQUAL_UINT32(quiet + 1, g->quietFrames);
    TEST_ASSERT_EQUAL_INT(held, firstX(11));
    TEST_ASSERT_INT_WITHIN(1, 40, held);
}

TEST(graph_core, AnEasingLayerIsNotSkippedUntilTheEaseEnds) {
    stageRect(0, 0, 10, 4, 4, RED);
    commit();
    frame();
    setXform(0, "20 0 0 0 0 1 0 0 0 1000");
    commit();
    frame();
    uint64_t t0 = clockUs - FRAME_US;
    uint32_t quiet = g->quietFrames;
    for (int i = 0; i < 20; i++)
        frame();
    TEST_ASSERT_EQUAL_UINT32(quiet, g->quietFrames);
    clockUs = t0 + 1500000ULL;
    frame();
    frame();
    TEST_ASSERT_EQUAL_UINT32(quiet + 1, g->quietFrames);
    TEST_ASSERT_EQUAL_INT(20, firstX(11));
}

TEST(graph_core, ACommitOrAnUnblankAfterSettlingIsDrawn) {
    stageRect(0, 0, 10, 4, 4, RED);
    commit();
    frame();
    frame();
    frame();
    uint32_t quiet = g->quietFrames;
    setXform(0, "10 0 0 0 0 1 0 0 0 0");
    commit();
    TEST_ASSERT_TRUE(frame() >= 0);
    TEST_ASSERT_EQUAL_UINT32(quiet, g->quietFrames);
    TEST_ASSERT_EQUAL_INT(10, firstX(11));
    frame();
    frame();
    int sent = sends;
    GraphBlank(g, true, clockUs);
    GraphBlank(g, false, clockUs);
    frame();
    TEST_ASSERT_TRUE(sends > sent);
}

/* ── Damage ──────────────────────────────────────────────────────────────── */

static uint64_t ticks;
static uint64_t tickClock(void) { return ++ticks; }

TEST(graph_core, AClockTimesEachPartOfAFrame) {
    graph_cfg_t cfg = {W,
                       H,
                       4,
                       2,
                       2,
                       LISTB,
                       IMG_BYTES,
                       CELLS,
                       STRIP,
                       2000,
                       {NULL, NULL},
                       NULL,
                       tickClock};
    graph_prof_t p;
    GraphFree(g);
    g = GraphNew(&cfg);
    TEST_ASSERT_NOT_NULL(g);
    GraphProfile(g, &p);
    TEST_ASSERT_TRUE(p.rows == 0 && p.sendUs == 0);
    stageRect(2, 0, 0, 8, 8, RED);
    commit();
    frame();
    GraphProfile(g, &p);
    TEST_ASSERT_TRUE(p.rows == H);
    TEST_ASSERT_TRUE(p.applyUs > 0 && p.prepareUs > 0 && p.binUs > 0);
    TEST_ASSERT_TRUE(p.clearUs > 0 && p.sendUs > 0);
    TEST_ASSERT_TRUE(p.layerUs[2] > 0);
    TEST_ASSERT_TRUE(p.layerUs[0] == 0 && p.layerUs[3] == 0);
    frame();
    graph_prof_t q;
    GraphProfile(g, &q);
    TEST_ASSERT_TRUE(q.rows == H && q.layerUs[2] == p.layerUs[2]);
}

TEST(graph_core, AFrameWithNoChangeSendsNothing) {
    stageRect(0, 4, 4, 8, 8, RED);
    commit();
    frame();
    TEST_ASSERT_EQUAL_INT(0, frame());
    TEST_ASSERT_EQUAL_INT(0, sends);
    GraphCommit(g, clockUs);
    TEST_ASSERT_EQUAL_INT(0, frame());
}

TEST(graph_core, AMovedLayerDamagesItsOldAndNewRows) {
    stageRect(0, 4, 4, 8, 8, RED);
    commit();
    frame();
    stageRect(0, 4, 30, 8, 8, RED);
    commit();
    int rows = frame();
    TEST_ASSERT_GREATER_OR_EQUAL(16, rows);
    TEST_ASSERT_EQUAL_INT(4, doneFirst);
    TEST_ASSERT_EQUAL_INT(38, doneLast);
    TEST_ASSERT_EQUAL_HEX16(0, screen[6 * W + 6]);
    TEST_ASSERT_EQUAL_HEX16(RED, screen[32 * W + 6]);
}

TEST(graph_core, OpacityAndClipChangesDamageTheirRows) {
    stageRect(0, 4, 4, 8, 8, RED);
    commit();
    frame();
    TEST_ASSERT_EQUAL_INT(0, GraphLayerOpacitySet(g, 0, "0", 1));
    commit();
    TEST_ASSERT_GREATER_THAN(0, frame());
    TEST_ASSERT_EQUAL_HEX16(0, screen[6 * W + 6]);
    TEST_ASSERT_EQUAL_INT(0, GraphLayerOpacitySet(g, 0, "100", 3));
    TEST_ASSERT_EQUAL_INT(0, GraphLayerClipSet(g, 0, "0 0 64 8", 8));
    commit();
    frame();
    TEST_ASSERT_EQUAL_HEX16(RED, screen[5 * W + 6]);
    TEST_ASSERT_EQUAL_HEX16(0, screen[9 * W + 6]);
    TEST_ASSERT_EQUAL_INT(0, GraphLayerClipSet(g, 0, "0 0 64 0", 8));
    commit();
    frame();
    TEST_ASSERT_EQUAL_HEX16(0, screen[5 * W + 6]);
}

TEST(graph_core, BlankOffDamagesTheWholeScreen) {
    stageRect(0, 4, 4, 8, 8, RED);
    commit();
    frame();
    GraphBlank(g, true, clockUs);
    TEST_ASSERT_TRUE(GraphBlanked(g));
    TEST_ASSERT_EQUAL_INT(0, frame());
    GraphBlank(g, false, clockUs);
    TEST_ASSERT_EQUAL_INT(H, frame());
}

TEST(graph_core, CommitWhileBlankedAppliesAtOnce) {
    GraphBlank(g, true, clockUs);
    stageRect(0, 4, 4, 8, 8, RED);
    GraphCommit(g, clockUs);
    TEST_ASSERT_EQUAL_UINT32(1, GraphCommitApplied(g));
    GraphBlank(g, false, clockUs);
    frame();
    TEST_ASSERT_EQUAL_HEX16(RED, screen[6 * W + 6]);
}

TEST(graph_core, ACommitWhileBlankedAndBusyAppliesWhenTheFrameEnds) {
    stageRect(0, 4, 4, 8, 8, RED);
    GraphFramePrepare(g, clockUs);
    GraphBlank(g, true, clockUs);
    commit();
    TEST_ASSERT_EQUAL_UINT32(0, GraphCommitApplied(g));
    GraphFrameEnd(g);
    TEST_ASSERT_EQUAL_UINT32(1, GraphCommitApplied(g));
}

TEST(graph_core, BlankAppliesACommitNoFrameTookYet) {
    stageRect(0, 4, 4, 8, 8, RED);
    commit();
    TEST_ASSERT_EQUAL_UINT32(0, GraphCommitApplied(g));
    GraphBlank(g, true, clockUs);
    TEST_ASSERT_EQUAL_UINT32(1, GraphCommitApplied(g));
}

static int failingSend(void *ctx, int y0, int rows, const uint16_t *px) {
    (void)ctx;
    (void)y0;
    (void)rows;
    (void)px;
    return -EIO;
}

TEST(graph_core, AFailedSendRedrawsTheWholeScreenNextFrame) {
    const graph_sink_t bad = {failingSend, NULL, NULL, NULL};
    stageRect(0, 4, 4, 8, 8, RED);
    commit();
    TEST_ASSERT_EQUAL_INT(-EIO, GraphFrame(g, clockUs, &bad));
    clockUs += FRAME_US;
    TEST_ASSERT_EQUAL_INT(H, frame());
    TEST_ASSERT_EQUAL_HEX16(RED, screen[6 * W + 6]);
    TEST_ASSERT_EQUAL_INT(0, frame());
}

/* ── Images ──────────────────────────────────────────────────────────────── */

static int imgSize(unsigned id, const char *t) {
    return GraphImageSizeSet(g, id, t, strlen(t));
}

TEST(graph_core, ImageSizeAccountingAndErrors) {
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "16 16")); /* 512 bytes */
    TEST_ASSERT_EQUAL_INT(0, imgSize(1, "16 16")); /* the pool is full */
    TEST_ASSERT_EQUAL_INT(-ENOSPC, imgSize(0, "17 16"));
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "8 8"));
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "16 16"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, imgSize(0, "0 4"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, imgSize(0, "4 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, imgSize(0, "4097 1"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, imgSize(0, "4"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, imgSize(0, "4  4"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, imgSize(0, "a b"));
    char out[32];
    size_t n = GraphImageSizeGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("16 16\n", out);
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "0 0"));
    TEST_ASSERT_EQUAL_UINT(0, GraphImageBytes(g, 0));
    TEST_ASSERT_EQUAL_INT(0, imgSize(1, "16 32"));
}

TEST(graph_core, ANewImageSizeClearsAndNeighboursKeepTheirData) {
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "4 4"));
    TEST_ASSERT_EQUAL_INT(0, imgSize(1, "4 4"));
    uint8_t pix[32];
    memset(pix, 0x5A, sizeof(pix));
    TEST_ASSERT_EQUAL_UINT(32, GraphImageWrite(g, 1, 0, pix, sizeof(pix)));
    TEST_ASSERT_EQUAL_UINT(32, GraphImageWrite(g, 0, 0, pix, sizeof(pix)));
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "8 8")); /* grows, image 1 moves */
    uint8_t back[32];
    TEST_ASSERT_EQUAL_UINT(32, GraphImageRead(g, 1, 0, back, sizeof(back)));
    TEST_ASSERT_EQUAL_MEMORY(pix, back, 32);
    TEST_ASSERT_EQUAL_UINT(32, GraphImageRead(g, 0, 0, back, sizeof(back)));
    for (int i = 0; i < 32; i++)
        TEST_ASSERT_EQUAL_UINT8(0, back[i]);
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "2 2")); /* shrinks, image 1 moves */
    TEST_ASSERT_EQUAL_UINT(32, GraphImageRead(g, 1, 0, back, sizeof(back)));
    TEST_ASSERT_EQUAL_MEMORY(pix, back, 32);
}

TEST(graph_core, ImageDataAccessFollowsTheEndOfTheImage) {
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "2 2")); /* 8 bytes */
    uint8_t in[16];
    memset(in, 1, sizeof(in));
    TEST_ASSERT_EQUAL_UINT(8, GraphImageWrite(g, 0, 0, in, 16));
    TEST_ASSERT_EQUAL_UINT(4, GraphImageWrite(g, 0, 4, in, 16));
    TEST_ASSERT_EQUAL_UINT(0, GraphImageWrite(g, 0, 8, in, 16));
    TEST_ASSERT_EQUAL_UINT(0, GraphImageWrite(g, 0, 100, in, 16));
    TEST_ASSERT_EQUAL_UINT(0, GraphImageRead(g, 0, 8, in, 4));
    TEST_ASSERT_EQUAL_UINT(0, GraphImageWrite(g, 1, 0, in, 4));
}

TEST(graph_core, ImageSizeWaitsWhileAFrameRenders) {
    GraphFramePrepare(g, clockUs);
    TEST_ASSERT_EQUAL_INT(-EAGAIN, imgSize(0, "4 4"));
    GraphFrameEnd(g);
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "4 4"));
}

TEST(graph_core, AnImageWriteDamagesItsRowsWithoutACommit) {
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "8 8"));
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    GraphBldImage(&b, 0, GRAPH_BLD_Q(10), GRAPH_BLD_Q(20));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(0, GraphLayerList(g, 0, buf, (size_t)n));
    commit();
    frame();
    TEST_ASSERT_EQUAL_INT(0, frame());
    uint16_t px[64];
    for (int i = 0; i < 64; i++)
        px[i] = RED;
    TEST_ASSERT_EQUAL_UINT(128, GraphImageWrite(g, 0, 0, (uint8_t *)px, 128));
    int rows = frame();
    TEST_ASSERT_EQUAL_INT(8, rows);
    TEST_ASSERT_EQUAL_INT(20, doneFirst);
    TEST_ASSERT_EQUAL_HEX16(RED, screen[22 * W + 12]);
    /* A size change damages the rows of the old and the new size. */
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "8 4"));
    rows = frame();
    TEST_ASSERT_EQUAL_INT(8, rows);
}

TEST(graph_core, AFullScreenImageNeedsNoClearingAndASmallerOneDoes) {
    static uint16_t dirty[2][W * STRIP];
    GraphFree(g);
    graph_cfg_t cfg = {W,
                       H,
                       2,
                       2,
                       0,
                       LISTB,
                       IMG_BYTES * 8,
                       0,
                       STRIP,
                       2000,
                       {dirty[0], dirty[1]}};
    g = GraphNew(&cfg);
    TEST_ASSERT_NOT_NULL(g);
    clockUs = 1000000;
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "64 48"));
    uint8_t row[W * 2];
    for (int i = 0; i < W; i++) {
        row[2 * i] = 0x34;
        row[2 * i + 1] = 0x12;
    }
    for (int y = 0; y < H; y++)
        GraphImageWrite(g, 0, (size_t)y * W * 2, row, sizeof(row));
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 0);
    GraphBldImage(&b, 0, 0, 0);
    long n = GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(0, GraphLayerList(g, 0, buf, (size_t)n));
    commit();
    memset(dirty, 0xAA, sizeof(dirty));
    frame();
    for (size_t i = 0; i < W * H; i++)
        TEST_ASSERT_EQUAL_HEX16(0x1234, screen[i]);
    /* An image that stops short leaves the rest to the cleared strip. */
    TEST_ASSERT_EQUAL_INT(0, imgSize(0, "64 40"));
    for (int y = 0; y < 40; y++)
        GraphImageWrite(g, 0, (size_t)y * W * 2, row, sizeof(row));
    memset(dirty, 0xAA, sizeof(dirty));
    GraphBlank(g, true, clockUs);
    GraphBlank(g, false, clockUs);
    frame();
    TEST_ASSERT_EQUAL_HEX16(0x1234, screen[10 * W + 10]);
    TEST_ASSERT_EQUAL_HEX16(0, screen[44 * W + 10]);
}

/* ── Grids ───────────────────────────────────────────────────────────────── */

static int gridSize(unsigned id, const char *t) {
    return GraphGridSizeSet(g, id, t, strlen(t));
}

static void stageGridLayer(int gx, int gy) {
    uint8_t buf[64];
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    GraphBldGrid(&b, 0, GRAPH_BLD_Q(gx), GRAPH_BLD_Q(gy));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(0, GraphLayerList(g, 0, buf, (size_t)n));
}

TEST(graph_core, GridSizePoolAndErrors) {
    TEST_ASSERT_EQUAL_INT(0, gridSize(0, "8 4 0")); /* 32 of 40 cells */
    TEST_ASSERT_EQUAL_INT(-ENOSPC, gridSize(1, "9 1 0"));
    TEST_ASSERT_EQUAL_INT(0, gridSize(1, "8 1 1"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, gridSize(1, "4 1 2")); /* proportional */
    TEST_ASSERT_EQUAL_INT(-EINVAL, gridSize(1, "4 1 4")); /* no such font */
    TEST_ASSERT_EQUAL_INT(-EINVAL, gridSize(1, "0 1 0"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, gridSize(1, "4 1"));
    char out[32];
    size_t n = GraphGridSizeGet(g, 0, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("8 4 0\n", out);
    TEST_ASSERT_EQUAL_UINT(128, GraphGridCellBytes(g, 0));
}

TEST(graph_core, GridCellAddressingAndAClearOnResize) {
    TEST_ASSERT_EQUAL_INT(0, gridSize(0, "4 2 0"));
    TEST_ASSERT_EQUAL_INT(0, gridSize(1, "2 2 0"));
    uint8_t cell[4];
    GraphBldCell(cell, 'Q', 3, 5, GRAPH_BLD_CELL_UNDERLINE);
    /* Cell (c=1, r=1) of grid 0 is at 4 * (1 * 4 + 1). */
    TEST_ASSERT_EQUAL_UINT(4, GraphGridCellsWrite(g, 0, 4 * 5, cell, 4));
    uint8_t back[4];
    TEST_ASSERT_EQUAL_UINT(4, GraphGridCellsRead(g, 0, 4 * 5, back, 4));
    TEST_ASSERT_EQUAL_MEMORY(cell, back, 4);
    TEST_ASSERT_EQUAL_UINT(0, GraphGridCellsWrite(g, 0, 32, cell, 4));
    TEST_ASSERT_EQUAL_UINT(2, GraphGridCellsWrite(g, 0, 30, cell, 4));
    /* Growing grid 0 moves grid 1's staged cells with it. */
    GraphBldCell(cell, 'Z', 1, 1, 0);
    GraphGridCellsWrite(g, 1, 0, cell, 4);
    TEST_ASSERT_EQUAL_INT(0, gridSize(0, "8 2 0"));
    TEST_ASSERT_EQUAL_UINT(4, GraphGridCellsRead(g, 1, 0, back, 4));
    TEST_ASSERT_EQUAL_MEMORY(cell, back, 4);
    TEST_ASSERT_EQUAL_UINT(4, GraphGridCellsRead(g, 0, 4 * 5, back, 4));
    TEST_ASSERT_EQUAL_UINT8(0, back[0]);
}

TEST(graph_core, GridPaletteParsesSixteenHexLines) {
    char text[16 * 5 + 1];
    for (int i = 0; i < 16; i++)
        memcpy(text + i * 5, "f800\n", 5);
    text[80] = '\0';
    TEST_ASSERT_EQUAL_INT(0, GraphGridPaletteSet(g, 0, text, 80));
    char out[96];
    size_t n = GraphGridPaletteGet(g, 0, out, sizeof(out));
    TEST_ASSERT_EQUAL_UINT(80, n);
    TEST_ASSERT_EQUAL_MEMORY(text, out, 80);
    TEST_ASSERT_EQUAL_INT(
        0, GraphGridPaletteSet(g, 0, text, 79)); /* no final newline */
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphGridPaletteSet(g, 0, text, 75));
    text[3] = 'g';
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphGridPaletteSet(g, 0, text, 80));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphGridPaletteSet(g, 0, "f800\n", 5));
}

TEST(graph_core, GridCellUpdateShowsAtomicallyAndDamagesOneRow) {
    TEST_ASSERT_EQUAL_INT(0, gridSize(0, "4 3 0"));
    stageGridLayer(2, 2);
    commit();
    frame();
    uint8_t cell[4];
    GraphBldCell(cell, 'W', 15, 4, 0);
    /* Staged writes to two rows are invisible until the commit. */
    GraphGridCellsWrite(g, 0, 4 * 0, cell, 4);
    GraphGridCellsWrite(g, 0, 4 * 4, cell, 4);
    TEST_ASSERT_EQUAL_INT(0, frame());
    commit();
    int rows = frame();
    TEST_ASSERT_EQUAL_INT(2 * 12, rows);
    /* Only one row changes next time. */
    GraphBldCell(cell, 'X', 15, 4, 0);
    GraphGridCellsWrite(g, 0, 4 * 5, cell, 4);
    commit();
    rows = frame();
    TEST_ASSERT_EQUAL_INT(12, rows);
    TEST_ASSERT_EQUAL_INT(2 + 12, doneFirst);
    /* Rewriting the same cell changes nothing. */
    GraphGridCellsWrite(g, 0, 4 * 5, cell, 4);
    commit();
    TEST_ASSERT_EQUAL_INT(0, frame());
}

TEST(graph_core, CommittedCellsRenderTheirGlyphs) {
    TEST_ASSERT_EQUAL_INT(0, gridSize(0, "4 2 0"));
    stageGridLayer(0, 0);
    uint8_t cell[4];
    GraphBldCell(cell, 'W', 15, 4, 0);
    GraphGridCellsWrite(g, 0, 0, cell, 4);
    commit();
    frame();
    /* Palette 4 is the background and 15 the foreground of the cell. */
    int fg = 0;
    int bg = 0;
    for (int y = 0; y < 12; y++) {
        for (int x = 0; x < 6; x++) {
            fg += screen[y * W + x] == 0xFFFF;
            bg += screen[y * W + x] == 0x0015;
        }
    }
    TEST_ASSERT_GREATER_THAN(8, fg);
    TEST_ASSERT_GREATER_THAN(8, bg);
    TEST_ASSERT_EQUAL_INT(72, fg + bg);
    /* A cell past the glyph table draws the placeholder, not stale pixels. */
    GraphBldCell(cell, 0x4E2D, 15, 4, 0);
    GraphGridCellsWrite(g, 0, 0, cell, 4);
    commit();
    frame();
    fg = 0;
    for (int y = 0; y < 12; y++)
        for (int x = 0; x < 6; x++)
            fg += screen[y * W + x] == 0xFFFF;
    TEST_ASSERT_GREATER_THAN(8, fg);
}

TEST(graph_core, GridScrollMovesRowsUp) {
    TEST_ASSERT_EQUAL_INT(0, gridSize(0, "2 3 0"));
    uint8_t cells[24];
    for (int i = 0; i < 6; i++)
        GraphBldCell(cells + 4 * i, (uint16_t)('a' + i), 15, 0, 0);
    GraphGridCellsWrite(g, 0, 0, cells, 24);
    TEST_ASSERT_EQUAL_INT(0, GraphGridScroll(g, 0, 1));
    uint8_t back[24];
    GraphGridCellsRead(g, 0, 0, back, 24);
    TEST_ASSERT_EQUAL_MEMORY(cells + 8, back, 16);
    for (int i = 16; i < 24; i++)
        TEST_ASSERT_EQUAL_UINT8(0, back[i]);
    TEST_ASSERT_EQUAL_INT(0, GraphGridScroll(g, 0, -2));
    GraphGridCellsRead(g, 0, 0, back, 24);
    for (int i = 0; i < 16; i++)
        TEST_ASSERT_EQUAL_UINT8(0, back[i]);
    TEST_ASSERT_EQUAL_MEMORY(cells + 8, back + 16, 8);
    TEST_ASSERT_EQUAL_INT(0, GraphGridScroll(g, 0, 9));
    GraphGridCellsRead(g, 0, 0, back, 24);
    for (int i = 0; i < 24; i++)
        TEST_ASSERT_EQUAL_UINT8(0, back[i]);
}

TEST(graph_core, InfoLine) {
    char out[64];
    size_t n = GraphInfoLine(g, 60, out, sizeof(out));
    out[n] = '\0';
    TEST_ASSERT_EQUAL_STRING("64 48 rgb565 60 4 2 2\n", out);
}

TEST_GROUP_RUNNER(graph_core) {
    RUN_TEST_CASE(graph_core, FirstFrameClearsTheScreen);
    RUN_TEST_CASE(graph_core, AClockTimesEachPartOfAFrame);
    RUN_TEST_CASE(graph_core, StagedChangesStayInvisibleUntilCommit);
    RUN_TEST_CASE(graph_core, CommitShowsEveryLayerChangeTogether);
    RUN_TEST_CASE(graph_core, ACommitDuringARenderWaitsForTheNextFrame);
    RUN_TEST_CASE(graph_core, CommitNumbersFollowTheApplication);
    RUN_TEST_CASE(graph_core, InvalidListLeavesTheStagedListUnchanged);
    RUN_TEST_CASE(graph_core, XformFormatAndRanges);
    RUN_TEST_CASE(graph_core, XformWriteFailureKeepsTheStagedValueAndReadsBack);
    RUN_TEST_CASE(graph_core, OpacityAndClipText);
    RUN_TEST_CASE(graph_core, MovingAndTurningLayerKeepsQAtA);
    RUN_TEST_CASE(graph_core, VelocityMovesALayerEveryFrameThenHolds);
    RUN_TEST_CASE(graph_core, EaseJoinsTheExtrapolatedPathWithoutAJump);
    RUN_TEST_CASE(graph_core, RotationEasesTheShortWayAndZoomGeometrically);
    RUN_TEST_CASE(graph_core, AnUnrotatedPoseMapsWithoutTurning);
    RUN_TEST_CASE(graph_core, AnEaseWithEqualEndsKeepsRotationAndZoomExact);
    RUN_TEST_CASE(graph_core, ASettledScreenSkipsItsLayers);
    RUN_TEST_CASE(graph_core, AMovingLayerIsNotSkippedUntilItsVelocityRunsOut);
    RUN_TEST_CASE(graph_core, AnEasingLayerIsNotSkippedUntilTheEaseEnds);
    RUN_TEST_CASE(graph_core, ACommitOrAnUnblankAfterSettlingIsDrawn);
    RUN_TEST_CASE(graph_core, AFrameWithNoChangeSendsNothing);
    RUN_TEST_CASE(graph_core, AMovedLayerDamagesItsOldAndNewRows);
    RUN_TEST_CASE(graph_core, OpacityAndClipChangesDamageTheirRows);
    RUN_TEST_CASE(graph_core, BlankOffDamagesTheWholeScreen);
    RUN_TEST_CASE(graph_core, CommitWhileBlankedAppliesAtOnce);
    RUN_TEST_CASE(graph_core,
                  ACommitWhileBlankedAndBusyAppliesWhenTheFrameEnds);
    RUN_TEST_CASE(graph_core, BlankAppliesACommitNoFrameTookYet);
    RUN_TEST_CASE(graph_core, AFailedSendRedrawsTheWholeScreenNextFrame);
    RUN_TEST_CASE(graph_core, ImageSizeAccountingAndErrors);
    RUN_TEST_CASE(graph_core, ANewImageSizeClearsAndNeighboursKeepTheirData);
    RUN_TEST_CASE(graph_core, ImageDataAccessFollowsTheEndOfTheImage);
    RUN_TEST_CASE(graph_core,
                  AFullScreenImageNeedsNoClearingAndASmallerOneDoes);
    RUN_TEST_CASE(graph_core, ImageSizeWaitsWhileAFrameRenders);
    RUN_TEST_CASE(graph_core, AnImageWriteDamagesItsRowsWithoutACommit);
    RUN_TEST_CASE(graph_core, GridSizePoolAndErrors);
    RUN_TEST_CASE(graph_core, GridCellAddressingAndAClearOnResize);
    RUN_TEST_CASE(graph_core, GridPaletteParsesSixteenHexLines);
    RUN_TEST_CASE(graph_core, GridCellUpdateShowsAtomicallyAndDamagesOneRow);
    RUN_TEST_CASE(graph_core, CommittedCellsRenderTheirGlyphs);
    RUN_TEST_CASE(graph_core, GridScrollMovesRowsUp);
    RUN_TEST_CASE(graph_core, InfoLine);
}
