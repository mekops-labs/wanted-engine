/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <graph/graph-font.h>
#include <graph/graph-list.h>
#include <graph/graph-raster.h>

#include "../sdk/graph/graph.h"

/* Rasterizer: golden images per primitive, font, alignment, anti-alias
 * setting and opacity; strip-wise rendering against one full pass; font
 * coverage. Set GRAPH_GOLDEN_UPDATE=1 to rewrite the images. */

#define W 80
#define H 48
#define LIST_MAX 8192
#define ODD_STRIP 5
#define GOLDEN_DIR WANTED_FIXTURE_DIR "/graph/"

static uint8_t listBuf[LIST_MAX];
static uint16_t shot[W * H];
static uint16_t shotStrips[W * H];
static uint16_t accRow[W];
static uint16_t imgPix[16 * 8];
static uint8_t cellBuf[10 * 4 * 4];
static uint16_t palette[16];
static graph_img_t images[2];
static graph_gridv_t grids[2];
static graph_res_t res = {images, grids};
static graph_bld_t bld;

#define BG 0x0000
#define RED 0xF800
#define GREEN 0x07E0
#define BLUE 0x001F
#define WHITE 0xFFFF
#define YELLOW 0xFFE0

static graph_paint_t basePaint(void) {
    graph_paint_t p = {{1, 0, 0, 1, 0, 0}, 0, 0, W, H, 32, false};
    return p;
}

static void begin(unsigned flags) {
    GraphBldBegin(&bld, listBuf, sizeof(listBuf), flags, 2, 2);
}

static size_t finish(void) {
    long n = GraphBldEnd(&bld);
    TEST_ASSERT_GREATER_THAN(0, n);
    graph_list_limits_t lim = {LIST_MAX, 2, 2};
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(listBuf, (size_t)n, &lim));
    return (size_t)n;
}

/* Render a list into `out` in strips of `rows`. */
static void renderStrips(const graph_paint_t *p, size_t len, int rows,
                         uint16_t *out) {
    static uint16_t strip[W * H];
    for (int y = 0; y < H; y += rows) {
        graph_strip_t s = {strip, W, y, y + rows > H ? H : y + rows, accRow};
        GraphRasterClear(&s, BG);
        GraphRasterList(&s, p, &res, listBuf, len);
        memcpy(out + (size_t)y * W, strip,
               (size_t)(s.y1 - s.y0) * W * sizeof(uint16_t));
    }
}

/* Render `p` once whole and once in odd strips and compare with the golden. */
/* The same, drawing only the records binned to each strip. */
static void renderBinned(const graph_paint_t *p, size_t len, uint16_t *out) {
    static graph_bin_t bins[LIST_MAX / 16 + 1];
    static uint16_t strip[W * H];
    size_t n = GraphRasterBin(p, &res, listBuf, len, bins, LIST_MAX / 16 + 1);
    for (int y = 0; y < H; y += ODD_STRIP) {
        int y1 = y + ODD_STRIP > H ? H : y + ODD_STRIP;
        graph_strip_t s = {strip, W, y, y1, accRow};
        GraphRasterClear(&s, BG);
        GraphRasterBinned(&s, p, &res, listBuf, bins, n);
        memcpy(out + (size_t)y * W, strip, (size_t)(y1 - y) * W * 2);
    }
}

static void checkGolden(const char *name, const graph_paint_t *p, size_t len) {
    char path[512];
    snprintf(path, sizeof(path), "%s%s.rgb565", GOLDEN_DIR, name);
    renderStrips(p, len, H, shot);
    renderStrips(p, len, ODD_STRIP, shotStrips);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(shot, shotStrips, sizeof(shot),
                                     "strip-wise differs from a full pass");
    renderBinned(p, len, shotStrips);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(shot, shotStrips, sizeof(shot),
                                     "binned differs from a full pass");
    if (getenv("GRAPH_GOLDEN_UPDATE") != NULL) {
        FILE *f = fopen(path, "wb");
        TEST_ASSERT_NOT_NULL(f);
        fwrite(shot, sizeof(shot), 1, f);
        fclose(f);
        return;
    }
    uint16_t want[W * H];
    FILE *f = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL_MESSAGE(f, path);
    TEST_ASSERT_EQUAL_UINT(1, fread(want, sizeof(want), 1, f));
    fclose(f);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(want, shot, sizeof(shot), name);
}

static void golden(const char *name, size_t len) {
    graph_paint_t p = basePaint();
    checkGolden(name, &p, len);
}

static void setupResources(void) {
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 16; x++)
            imgPix[y * 16 + x] = (uint16_t)(((x ^ y) & 1) ? GREEN : BLUE);
    images[0] = (graph_img_t){imgPix, 16, 8};
    images[1] = (graph_img_t){NULL, 0, 0};
    for (int i = 0; i < 16; i++)
        palette[i] = (uint16_t)(i * 0x1111);
    memset(cellBuf, 0, sizeof(cellBuf));
    static const char row0[] = "Hello!";
    for (int i = 0; row0[i] != '\0'; i++)
        GraphBldCell(cellBuf + 4 * i, (uint16_t)row0[i], 15, 1, 0);
    GraphBldCell(cellBuf + 4 * 10 + 0, 'I', 0, 15, GRAPH_BLD_CELL_INVERSE);
    GraphBldCell(cellBuf + 4 * 10 + 4, 'U', 14, 2, GRAPH_BLD_CELL_UNDERLINE);
    GraphBldCell(cellBuf + 4 * 10 + 8, 0x2500, 10, 0, 0);
    GraphBldCell(cellBuf + 4 * 10 + 12, 0x4E2D, 12, 0, 0);
    grids[0] = (graph_gridv_t){cellBuf, NULL, palette, 10, 4, 0};
    grids[1] = (graph_gridv_t){NULL, NULL, palette, 0, 0, 0};
}

TEST_GROUP(graph_raster);
TEST_SETUP(graph_raster) { setupResources(); }
TEST_TEAR_DOWN(graph_raster) {}

static const graph_pt_t hexa[6] = {
    {GRAPH_BLD_Q(10), GRAPH_BLD_Q(2)},  {GRAPH_BLD_Q(22), GRAPH_BLD_Q(2)},
    {GRAPH_BLD_Q(30), GRAPH_BLD_Q(14)}, {GRAPH_BLD_Q(22), GRAPH_BLD_Q(26)},
    {GRAPH_BLD_Q(10), GRAPH_BLD_Q(26)}, {GRAPH_BLD_Q(2), GRAPH_BLD_Q(14)}};

static const graph_pt_t zig[4] = {{GRAPH_BLD_Q(4), GRAPH_BLD_Q(40)},
                                  {GRAPH_BLD_Q(30), GRAPH_BLD_Q(8)},
                                  {GRAPH_BLD_Q(50), GRAPH_BLD_Q(40)},
                                  {GRAPH_BLD_Q(74), GRAPH_BLD_Q(6)}};

TEST(graph_raster, RectangleAndRoundedRectangle) {
    begin(0);
    GraphBldRect(&bld, RED, 0, GRAPH_BLD_Q(2), GRAPH_BLD_Q(2), GRAPH_BLD_Q(30),
                 GRAPH_BLD_Q(20));
    GraphBldRect(&bld, GREEN, 8, GRAPH_BLD_Q(40), GRAPH_BLD_Q(2),
                 GRAPH_BLD_Q(36), GRAPH_BLD_Q(30));
    GraphBldRect(&bld, BLUE, 3, GRAPH_BLD_Q(5.5), GRAPH_BLD_Q(25.5),
                 GRAPH_BLD_Q(20), GRAPH_BLD_Q(10));
    golden("rect", finish());
}

TEST(graph_raster, PolygonTrianglesAndPolylines) {
    begin(0);
    GraphBldPolygon(&bld, YELLOW, hexa, 6);
    golden("polygon", finish());

    begin(0);
    graph_pt_t t[6] = {
        {GRAPH_BLD_Q(4), GRAPH_BLD_Q(4)},   {GRAPH_BLD_Q(40), GRAPH_BLD_Q(6)},
        {GRAPH_BLD_Q(10), GRAPH_BLD_Q(40)}, {GRAPH_BLD_Q(50), GRAPH_BLD_Q(30)},
        {GRAPH_BLD_Q(76), GRAPH_BLD_Q(30)}, {GRAPH_BLD_Q(66), GRAPH_BLD_Q(46)}};
    GraphBldTriangles(&bld, RED, t, 2);
    golden("triangles", finish());

    begin(0);
    GraphBldPolyline(&bld, WHITE, 1, 0, zig, 4);
    golden("polyline1", finish());
    begin(0);
    GraphBldPolyline(&bld, WHITE, 2, 0, zig, 4);
    golden("polyline2", finish());
    begin(0);
    GraphBldPolyline(&bld, WHITE, 5, 0, zig, 4);
    golden("polyline5", finish());
    begin(0);
    GraphBldPolyline(&bld, GREEN, 3, 1, hexa, 6);
    golden("polyline_closed", finish());
}

TEST(graph_raster, AntiAliasedVectors) {
    begin(GRAPH_BLD_AA);
    GraphBldPolygon(&bld, YELLOW, hexa, 6);
    GraphBldPolyline(&bld, WHITE, 3, 0, zig, 4);
    GraphBldRect(&bld, GREEN, 6, GRAPH_BLD_Q(40), GRAPH_BLD_Q(4),
                 GRAPH_BLD_Q(30), GRAPH_BLD_Q(14));
    golden("antialias", finish());
}

TEST(graph_raster, TextEveryFontAndAlignment) {
    begin(0);
    GraphBldText(&bld, WHITE, 0, 0, GRAPH_BLD_Q(1), GRAPH_BLD_Q(1), "Font0 abc",
                 9);
    GraphBldText(&bld, RED, 1, 0, GRAPH_BLD_Q(1), GRAPH_BLD_Q(14), "Font1 abc",
                 9);
    GraphBldText(&bld, GREEN, 2, 0, GRAPH_BLD_Q(1), GRAPH_BLD_Q(31),
                 "Font2 mmm iii", 13);
    GraphBldText(&bld, YELLOW, 3, 0, GRAPH_BLD_Q(46), GRAPH_BLD_Q(0), "12:3",
                 4);
    golden("text_fonts", finish());

    begin(0);
    GraphBldText(&bld, WHITE, 1, GRAPH_BLD_LEFT, GRAPH_BLD_Q(40),
                 GRAPH_BLD_Q(2), "left", 4);
    GraphBldText(&bld, WHITE, 1, GRAPH_BLD_CENTRE, GRAPH_BLD_Q(40),
                 GRAPH_BLD_Q(18), "centre", 6);
    GraphBldText(&bld, WHITE, 1, GRAPH_BLD_RIGHT, GRAPH_BLD_Q(40),
                 GRAPH_BLD_Q(34), "right", 5);
    GraphBldRect(&bld, RED, 0, GRAPH_BLD_Q(40), GRAPH_BLD_Q(0), GRAPH_BLD_Q(1),
                 GRAPH_BLD_Q(48));
    golden("text_align", finish());

    begin(0);
    /* "é" (Latin-1), "ą" (Latin Extended-A), a box line, an uncovered point,
     * and an invalid byte. */
    static const char s[] = "\xC3\xA9\xC4\x85\xE2\x94\x80\xE4\xB8\xAD\xFF";
    GraphBldText(&bld, WHITE, 1, 0, GRAPH_BLD_Q(2), GRAPH_BLD_Q(4), s,
                 sizeof(s) - 1);
    GraphBldText(&bld, WHITE, 0, 0, GRAPH_BLD_Q(2), GRAPH_BLD_Q(30), s,
                 sizeof(s) - 1);
    golden("text_utf8", finish());
}

TEST(graph_raster, ImagesAndGrids) {
    begin(0);
    GraphBldImage(&bld, 0, GRAPH_BLD_Q(4), GRAPH_BLD_Q(4));
    GraphBldImage(&bld, 0, GRAPH_BLD_Q(70), GRAPH_BLD_Q(40));
    GraphBldImage(&bld, 0, GRAPH_BLD_Q(-8), GRAPH_BLD_Q(20));
    GraphBldImage(&bld, 1, GRAPH_BLD_Q(30), GRAPH_BLD_Q(4));
    golden("image", finish());

    begin(0);
    GraphBldGrid(&bld, 0, GRAPH_BLD_Q(2), GRAPH_BLD_Q(2));
    GraphBldGrid(&bld, 1, GRAPH_BLD_Q(2), GRAPH_BLD_Q(2));
    golden("grid", finish());
}

TEST(graph_raster, OpacityBlendsPerPrimitive) {
    begin(0);
    GraphBldRect(&bld, RED, 0, GRAPH_BLD_Q(4), GRAPH_BLD_Q(4), GRAPH_BLD_Q(40),
                 GRAPH_BLD_Q(30));
    size_t n = finish();
    for (int pct = 0; pct <= 100; pct += 25) {
        graph_paint_t p = basePaint();
        p.alpha = GraphAlpha32((uint8_t)pct);
        char name[32];
        snprintf(name, sizeof(name), "opacity_%d", pct);
        checkGolden(name, &p, n);
    }
}

TEST(graph_raster, OverlappingPrimitivesCompoundAtHalfOpacity) {
    begin(0);
    GraphBldRect(&bld, WHITE, 0, GRAPH_BLD_Q(4), GRAPH_BLD_Q(4),
                 GRAPH_BLD_Q(30), GRAPH_BLD_Q(30));
    GraphBldRect(&bld, WHITE, 0, GRAPH_BLD_Q(20), GRAPH_BLD_Q(10),
                 GRAPH_BLD_Q(30), GRAPH_BLD_Q(30));
    size_t n = finish();
    graph_paint_t p = basePaint();
    p.alpha = GraphAlpha32(50);
    checkGolden("opacity_overlap", &p, n);
    /* Alone 50 %, overlapped 75 %: green channel of white over black. */
    int g1 = (shot[8 * W + 8] >> 5) & 0x3F;
    int g2 = (shot[20 * W + 28] >> 5) & 0x3F;
    TEST_ASSERT_INT_WITHIN(2, 32, g1);
    TEST_ASSERT_INT_WITHIN(3, 48, g2);
}

TEST(graph_raster, AntiAliasTimesOpacity) {
    begin(GRAPH_BLD_AA);
    GraphBldPolygon(&bld, WHITE, hexa, 6);
    size_t n = finish();
    graph_paint_t p = basePaint();
    p.aa = true;
    p.alpha = GraphAlpha32(50);
    checkGolden("antialias_opacity", &p, n);
}

TEST(graph_raster, ClipRectangleLimitsEveryPrimitiveKind) {
    begin(0);
    GraphBldRect(&bld, RED, 0, 0, 0, GRAPH_BLD_Q(80), GRAPH_BLD_Q(48));
    GraphBldPolygon(&bld, GREEN, hexa, 6);
    GraphBldPolyline(&bld, WHITE, 3, 0, zig, 4);
    GraphBldText(&bld, YELLOW, 1, 0, GRAPH_BLD_Q(4), GRAPH_BLD_Q(20), "clipped",
                 7);
    GraphBldImage(&bld, 0, GRAPH_BLD_Q(10), GRAPH_BLD_Q(30));
    GraphBldGrid(&bld, 0, GRAPH_BLD_Q(30), GRAPH_BLD_Q(10));
    size_t n = finish();
    graph_paint_t p = basePaint();
    p.cx0 = 13;
    p.cy0 = 7;
    p.cx1 = 51;
    p.cy1 = 35;
    checkGolden("clip", &p, n);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            bool inside = x >= 13 && x < 51 && y >= 7 && y < 35;
            if (!inside)
                TEST_ASSERT_EQUAL_HEX16(BG, shot[y * W + x]);
        }
    }
}

TEST(graph_raster, TransformRotatesAndZoomsGeometryButNotText) {
    begin(0);
    GraphBldRect(&bld, RED, 2, GRAPH_BLD_Q(-10), GRAPH_BLD_Q(-6),
                 GRAPH_BLD_Q(20), GRAPH_BLD_Q(12));
    GraphBldText(&bld, WHITE, 1, GRAPH_BLD_CENTRE, GRAPH_BLD_Q(0),
                 GRAPH_BLD_Q(-8), "up", 2);
    size_t n = finish();
    /* 30 degrees clockwise, zoom 1.5, placed at (40, 24). */
    float c = 0.8660254f * 1.5f;
    float s = 0.5f * 1.5f;
    graph_paint_t p = basePaint();
    p.m = (graph_mat_t){c, s, -s, c, 40, 24};
    checkGolden("transform", &p, n);
}

TEST(graph_raster, BoundsCoverWhatIsDrawn) {
    begin(0);
    GraphBldRect(&bld, RED, 0, GRAPH_BLD_Q(10), GRAPH_BLD_Q(5), GRAPH_BLD_Q(20),
                 GRAPH_BLD_Q(8));
    GraphBldText(&bld, WHITE, 0, 0, GRAPH_BLD_Q(40), GRAPH_BLD_Q(30), "ab", 2);
    size_t n = finish();
    graph_paint_t p = basePaint();
    int x0, y0, x1, y1;
    TEST_ASSERT_TRUE(
        GraphRasterBounds(&p, &res, listBuf, n, &x0, &y0, &x1, &y1));
    renderStrips(&p, n, H, shot);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            if (shot[y * W + x] != BG)
                TEST_ASSERT_TRUE(x >= x0 && x < x1 && y >= y0 && y < y1);
    p.cx1 = 5;
    TEST_ASSERT_FALSE(
        GraphRasterBounds(&p, &res, listBuf, n, &x0, &y0, &x1, &y1));
}

TEST(graph_raster, FontCoverage) {
    static const struct {
        uint32_t lo, hi;
    } ranges[] = {{0x20, 0x7E}, {0xA0, 0xFF}, {0x100, 0x17F}, {0x2500, 0x257F}};
    for (int id = 0; id < 3; id++) {
        const graph_font_t *f = &graphFonts[id];
        for (size_t r = 0; r < sizeof(ranges) / sizeof(ranges[0]); r++) {
            for (uint32_t cp = ranges[r].lo; cp <= ranges[r].hi; cp++) {
                uint16_t g = GraphFontGlyph(f, cp);
                TEST_ASSERT_NOT_EQUAL_MESSAGE(f->placeholder, g, "uncovered");
                TEST_ASSERT_EQUAL_UINT16(cp, f->cps[g]);
            }
        }
    }
    const graph_font_t *d = &graphFonts[3];
    for (const char *c = "0123456789.,:-+/ %"; *c != '\0'; c++)
        TEST_ASSERT_NOT_EQUAL(d->placeholder, GraphFontGlyph(d, (uint32_t)*c));
    TEST_ASSERT_EQUAL_UINT16(d->placeholder, GraphFontGlyph(d, 'a'));
    TEST_ASSERT_EQUAL_UINT8(6, graphFonts[0].width);
    TEST_ASSERT_EQUAL_UINT8(12, graphFonts[0].height);
    TEST_ASSERT_EQUAL_UINT8(8, graphFonts[1].width);
    TEST_ASSERT_EQUAL_UINT8(16, graphFonts[1].height);
}

TEST(graph_raster, ProportionalFontAdvancesVary) {
    const graph_font_t *f = &graphFonts[2];
    uint8_t i = GraphFontAdvance(f, GraphFontGlyph(f, 'i'));
    uint8_t m = GraphFontAdvance(f, GraphFontGlyph(f, 'm'));
    TEST_ASSERT_LESS_THAN_UINT8(m, i);
    TEST_ASSERT_EQUAL_UINT8(4, GraphFontAdvance(f, GraphFontGlyph(f, ' ')));
}

TEST(graph_raster, Utf8Decoding) {
    uint32_t cp;
    TEST_ASSERT_EQUAL_UINT(1, GraphUtf8Next((const uint8_t *)"a", 1, &cp));
    TEST_ASSERT_EQUAL_UINT32('a', cp);
    TEST_ASSERT_EQUAL_UINT(2,
                           GraphUtf8Next((const uint8_t *)"\xC3\xA9", 2, &cp));
    TEST_ASSERT_EQUAL_UINT32(0xE9, cp);
    TEST_ASSERT_EQUAL_UINT(
        3, GraphUtf8Next((const uint8_t *)"\xE2\x94\x80", 3, &cp));
    TEST_ASSERT_EQUAL_UINT32(0x2500, cp);
    /* Overlong, truncated, stray continuation, surrogate, too large. */
    TEST_ASSERT_EQUAL_UINT(1,
                           GraphUtf8Next((const uint8_t *)"\xC0\x80", 2, &cp));
    TEST_ASSERT_EQUAL_UINT32(0xFFFD, cp);
    TEST_ASSERT_EQUAL_UINT(1,
                           GraphUtf8Next((const uint8_t *)"\xE2\x94", 2, &cp));
    TEST_ASSERT_EQUAL_UINT(1, GraphUtf8Next((const uint8_t *)"\x80", 1, &cp));
    TEST_ASSERT_EQUAL_UINT(
        1, GraphUtf8Next((const uint8_t *)"\xED\xA0\x80", 3, &cp));
    TEST_ASSERT_EQUAL_UINT(
        1, GraphUtf8Next((const uint8_t *)"\xF4\x90\x80\x80", 4, &cp));
}

TEST_GROUP_RUNNER(graph_raster) {
    RUN_TEST_CASE(graph_raster, RectangleAndRoundedRectangle);
    RUN_TEST_CASE(graph_raster, PolygonTrianglesAndPolylines);
    RUN_TEST_CASE(graph_raster, AntiAliasedVectors);
    RUN_TEST_CASE(graph_raster, TextEveryFontAndAlignment);
    RUN_TEST_CASE(graph_raster, ImagesAndGrids);
    RUN_TEST_CASE(graph_raster, OpacityBlendsPerPrimitive);
    RUN_TEST_CASE(graph_raster, OverlappingPrimitivesCompoundAtHalfOpacity);
    RUN_TEST_CASE(graph_raster, AntiAliasTimesOpacity);
    RUN_TEST_CASE(graph_raster, ClipRectangleLimitsEveryPrimitiveKind);
    RUN_TEST_CASE(graph_raster, TransformRotatesAndZoomsGeometryButNotText);
    RUN_TEST_CASE(graph_raster, BoundsCoverWhatIsDrawn);
    RUN_TEST_CASE(graph_raster, FontCoverage);
    RUN_TEST_CASE(graph_raster, ProportionalFontAdvancesVary);
    RUN_TEST_CASE(graph_raster, Utf8Decoding);
}
