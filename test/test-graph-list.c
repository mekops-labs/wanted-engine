/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <graph/graph-list.h>

#include "../sdk/graph/graph.h"

/* Display list validation: every malformed header, record, count and ID, and
 * the client library's agreement with the engine. */

#define LIST_MAX 4096
#define FUZZ_ROUNDS 1000000U

static uint8_t buf[LIST_MAX];
static const graph_list_limits_t lim = {LIST_MAX, 2, 2};

static const graph_pt_t tri[3] = {{0, 0}, {160, 0}, {80, 160}};

TEST_GROUP(graph_list);
TEST_SETUP(graph_list) {}
TEST_TEAR_DOWN(graph_list) {}

static size_t emptyList(void) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    return (size_t)GraphBldEnd(&b);
}

TEST(graph_list, EmptyListIsValid) {
    size_t n = emptyList();
    TEST_ASSERT_EQUAL_UINT(8, n);
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    TEST_ASSERT_EQUAL_UINT16(0, GraphListCount(buf));
}

TEST(graph_list, EveryOpcodeEncodedByTheClientValidates) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), GRAPH_BLD_AA, 2, 2);
    TEST_ASSERT_EQUAL_INT(0, GraphBldPolyline(&b, 0xF800, 3, 1, tri, 3));
    TEST_ASSERT_EQUAL_INT(0, GraphBldPolygon(&b, 0x07E0, tri, 3));
    TEST_ASSERT_EQUAL_INT(0, GraphBldTriangles(&b, 0x001F, tri, 1));
    TEST_ASSERT_EQUAL_INT(0, GraphBldRect(&b, 0x1234, 4, 0, 0, 160, 80));
    TEST_ASSERT_EQUAL_INT(0, GraphBldText(&b, 0xFFFF, 2, 1, 0, 0, "abc", 3));
    TEST_ASSERT_EQUAL_INT(0, GraphBldText(&b, 0xFFFF, 0, 0, 0, 0, "", 0));
    TEST_ASSERT_EQUAL_INT(0, GraphBldImage(&b, 1, 0, 0));
    TEST_ASSERT_EQUAL_INT(0, GraphBldGrid(&b, 1, 0, 0));
    long n = GraphBldEnd(&b);
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, (size_t)n, &lim));
    TEST_ASSERT_EQUAL_UINT16(8, GraphListCount(buf));
    TEST_ASSERT_EQUAL_INT(1, GraphListAntiAlias(buf));
}

TEST(graph_list, NextWalksEveryRecordOnce) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    GraphBldRect(&b, 0, 0, 0, 0, 16, 16);
    GraphBldText(&b, 1, 1, 0, 0, 0, "hello", 5);
    GraphBldImage(&b, 0, 0, 0);
    size_t n = (size_t)GraphBldEnd(&b);
    size_t off = GRAPH_LIST_HDR;
    uint8_t ops[4] = {0};
    int seen = 0;
    const uint8_t *r;
    while ((r = GraphListNext(buf, n, &off)) != NULL && seen < 4)
        ops[seen++] = r[0];
    TEST_ASSERT_EQUAL_INT(3, seen);
    TEST_ASSERT_EQUAL_UINT8(GRAPH_OP_RECT, ops[0]);
    TEST_ASSERT_EQUAL_UINT8(GRAPH_OP_TEXT, ops[1]);
    TEST_ASSERT_EQUAL_UINT8(GRAPH_OP_IMAGE, ops[2]);
    TEST_ASSERT_EQUAL_UINT(n, off);
}

/* A valid list holding one record of each kind, for mutation. */
static size_t sampleList(void) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    GraphBldPolyline(&b, 1, 2, 0, tri, 3);
    GraphBldText(&b, 1, 1, 0, 0, 0, "hi", 2);
    return (size_t)GraphBldEnd(&b);
}

#define EXPECT_BAD(n)                                                          \
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphListValidate(buf, n, &lim))

TEST(graph_list, ShortOrNullInputIsEinval) {
    size_t n = sampleList();
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphListValidate(NULL, n, &lim));
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphListValidate(buf, n, NULL));
    for (size_t i = 0; i < GRAPH_LIST_HDR; i++)
        EXPECT_BAD(i);
}

TEST(graph_list, HeaderFieldsAreChecked) {
    size_t n = sampleList();
    uint8_t keep[8];
    memcpy(keep, buf, 8);
    for (int i = 0; i < 2; i++) { /* magic */
        buf[i] ^= 0x20;
        EXPECT_BAD(n);
        buf[i] = keep[i];
    }
    buf[2] = 2; /* version */
    EXPECT_BAD(n);
    buf[2] = 0;
    EXPECT_BAD(n);
    buf[2] = keep[2];
    buf[3] = 0x02; /* an undefined flag */
    EXPECT_BAD(n);
    buf[3] = 0x03;
    EXPECT_BAD(n);
    buf[3] = keep[3];
    buf[6] = 1; /* reserved */
    EXPECT_BAD(n);
    buf[6] = 0;
    buf[7] = 1;
    EXPECT_BAD(n);
    buf[7] = 0;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
}

TEST(graph_list, RecordCountMustMatchTheRecords) {
    size_t n = sampleList();
    buf[4] = 3;
    EXPECT_BAD(n);
    buf[4] = 1;
    EXPECT_BAD(n);
    buf[4] = 2;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    EXPECT_BAD(n - 4);
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
}

TEST(graph_list, TrailingBytesAreEinval) {
    size_t n = sampleList();
    buf[n] = 0;
    buf[n + 1] = 0;
    buf[n + 2] = 0;
    buf[n + 3] = 0;
    EXPECT_BAD(n + 4);
}

TEST(graph_list, RecordHeaderIsChecked) {
    size_t n = sampleList();
    uint8_t keep[4];
    memcpy(keep, buf + 8, 4);
    buf[8] = 0; /* opcode 0 */
    EXPECT_BAD(n);
    buf[8] = 8; /* opcode past the last */
    EXPECT_BAD(n);
    buf[8] = 0xFF;
    EXPECT_BAD(n);
    buf[8] = keep[0];
    buf[9] = 1; /* record flags */
    EXPECT_BAD(n);
    buf[9] = 0;
    buf[10] = keep[2] + 1; /* length not a multiple of 4 */
    EXPECT_BAD(n);
    buf[10] = keep[2] + 4; /* longer than the points */
    EXPECT_BAD(n);
    buf[10] = 0; /* shorter than a header */
    buf[11] = 0;
    EXPECT_BAD(n);
    buf[10] = 3;
    EXPECT_BAD(n);
    buf[10] = 0xFC; /* past the end of the list */
    buf[11] = 0xFF;
    EXPECT_BAD(n);
    memcpy(buf + 8, keep, 4);
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
}

TEST(graph_list, OversizedListIsEnospcEvenWhenMalformed) {
    size_t n = sampleList();
    graph_list_limits_t small = {n - 1, 2, 2};
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphListValidate(buf, n, &small));
    small.maxBytes = n;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &small));
    buf[0] = 0;
    small.maxBytes = n - 1;
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphListValidate(buf, n, &small));
}

/* One record of `op` with `n` bytes of zeroed body, appended to a header. */
static size_t rawRecord(uint8_t op, size_t n) {
    memset(buf, 0, 8 + n);
    buf[0] = 0x47;
    buf[1] = 0x4C;
    buf[2] = 1;
    buf[4] = 1;
    buf[8] = op;
    buf[10] = (uint8_t)(n & 0xFF);
    buf[11] = (uint8_t)(n >> 8);
    return 8 + n;
}

TEST(graph_list, PolylineLimits) {
    static graph_pt_t pts[GRAPH_POLYLINE_MAX_POINTS + 1];
    static uint8_t big[16384];
    memset(pts, 0, sizeof(pts));
    graph_bld_t b;
    for (int w = 0; w <= 9; w++) {
        GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
        int rc = GraphBldPolyline(&b, 1, w, 0, tri, 3);
        TEST_ASSERT_EQUAL_INT((w >= 1 && w <= 8) ? 0 : -EINVAL, rc);
    }
    graph_list_limits_t bigLim = {sizeof(big), 0, 0};
    GraphBldBegin(&b, big, sizeof(big), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(0, GraphBldPolyline(&b, 1, 1, 0, pts, 1024));
    TEST_ASSERT_EQUAL_INT(
        0, GraphListValidate(big, (size_t)GraphBldEnd(&b), &bigLim));
    GraphBldBegin(&b, big, sizeof(big), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldPolyline(&b, 1, 1, 0, pts, 1025));
    GraphBldBegin(&b, big, sizeof(big), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldPolyline(&b, 1, 1, 0, pts, 1));

    /* The engine rejects the same by hand-built bytes. */
    size_t n = sampleList();
    uint8_t *rec = buf + 8; /* the polyline */
    rec[6] = 0;
    EXPECT_BAD(n);
    rec[6] = 9;
    EXPECT_BAD(n);
    rec[6] = 2;
    rec[7] = 2; /* closed */
    EXPECT_BAD(n);
    rec[7] = 0;
    rec[11] = 1; /* pad */
    EXPECT_BAD(n);
    rec[11] = 0;
    rec[8] = 2; /* count 2 with 3 points of bytes */
    EXPECT_BAD(n);
    rec[8] = 1;
    EXPECT_BAD(n);
    rec[8] = 3;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
}

TEST(graph_list, PolygonAndTriangleCounts) {
    static graph_pt_t pts[3 * GRAPH_TRIANGLES_MAX + 3];
    memset(pts, 0, sizeof(pts));
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldPolygon(&b, 1, pts, 2));
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(0, GraphBldPolygon(&b, 1, pts, 64));
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldPolygon(&b, 1, pts, 65));
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldTriangles(&b, 1, pts, 0));

    size_t n = rawRecord(GRAPH_OP_POLYGON, 8 + 8 * 2);
    buf[12] = 2;
    EXPECT_BAD(n);
    n = rawRecord(GRAPH_OP_POLYGON, 8 + 8 * 65);
    buf[14] = 65;
    EXPECT_BAD(n);
    n = rawRecord(GRAPH_OP_TRIANGLES, 8 + 24);
    buf[14] = 0;
    EXPECT_BAD(n);
    buf[14] = 1;
    buf[15] = 0;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    buf[14] = 2; /* count does not fit the length */
    EXPECT_BAD(n);
}

TEST(graph_list, AShortPointRecordAtTheEndIsNotReadPast) {
    static const uint8_t ops[] = {GRAPH_OP_POLYLINE, GRAPH_OP_POLYGON,
                                  GRAPH_OP_TRIANGLES};
    for (size_t i = 0; i < sizeof(ops); i++) {
        /* An exact-size heap copy, so a sanitizer sees a read past it. */
        size_t n = rawRecord(ops[i], 4); /* the record header alone */
        uint8_t *exact = malloc(n);
        TEST_ASSERT_NOT_NULL(exact);
        memcpy(exact, buf, n);
        TEST_ASSERT_EQUAL_INT(-EINVAL, GraphListValidate(exact, n, &lim));
        free(exact);
    }
}

TEST(graph_list, RectangleBodyIsChecked) {
    size_t n = rawRecord(GRAPH_OP_RECT, 24);
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    buf[8 + 3] = 1; /* pad byte after the radius */
    EXPECT_BAD(n);
    buf[11] = 0;
    buf[8 + 16 + 3] = 0x80; /* negative width */
    EXPECT_BAD(n);
    buf[8 + 16 + 3] = 0;
    buf[8 + 20 + 3] = 0x80; /* negative height */
    EXPECT_BAD(n);
    n = rawRecord(GRAPH_OP_RECT, 20); /* too short */
    EXPECT_BAD(n);
    n = rawRecord(GRAPH_OP_RECT, 28); /* too long */
    EXPECT_BAD(n);
}

TEST(graph_list, TextFieldsAreChecked) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldText(&b, 1, 4, 0, 0, 0, "a", 1));
    GraphBldBegin(&b, buf, sizeof(buf), 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldText(&b, 1, 0, 3, 0, 0, "a", 1));

    size_t n = sampleList();
    uint8_t *rec = buf + 8 + 12 + 8 * 3; /* the text record */
    rec[6] = 4;                          /* font */
    EXPECT_BAD(n);
    rec[6] = 3;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    rec[7] = 3; /* align */
    EXPECT_BAD(n);
    rec[7] = 2;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    rec[18] = 1; /* pad */
    EXPECT_BAD(n);
    rec[18] = 0;
    rec[20 + 2] = 'x'; /* padding after the text must be zero */
    EXPECT_BAD(n);
    rec[20 + 2] = 0;
    rec[16] = 5; /* count longer than the record holds */
    EXPECT_BAD(n);
    rec[16] = 0; /* count 0 with 4 bytes of body */
    EXPECT_BAD(n);
}

TEST(graph_list, ImageAndGridIdsAreBoundByTheGrant) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldImage(&b, 2, 0, 0));
    GraphBldBegin(&b, buf, sizeof(buf), 0, 2, 2);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldGrid(&b, -1, 0, 0));

    size_t n = rawRecord(GRAPH_OP_IMAGE, 16);
    buf[12] = 1;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    buf[12] = 2;
    EXPECT_BAD(n);
    n = rawRecord(GRAPH_OP_GRID, 16);
    buf[12] = 1;
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(buf, n, &lim));
    buf[12] = 2;
    EXPECT_BAD(n);
    buf[12] = 0;
    buf[13] = 1; /* pad */
    EXPECT_BAD(n);
    graph_list_limits_t none = {LIST_MAX, 0, 0};
    buf[13] = 0;
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphListValidate(buf, n, &none));
}

TEST(graph_list, BuilderStopsAtTheFirstError) {
    graph_bld_t b;
    GraphBldBegin(&b, buf, 20, 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphBldRect(&b, 0, 0, 0, 0, 1, 1));
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphBldRect(&b, 0, 0, 0, 0, 1, 1));
    TEST_ASSERT_EQUAL_INT(-ENOSPC, GraphBldEnd(&b));
    GraphBldBegin(&b, buf, 4, 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldEnd(&b));
    GraphBldBegin(&b, buf, 64, 0x02, 0, 0);
    TEST_ASSERT_EQUAL_INT(-EINVAL, GraphBldEnd(&b));
}

/* xorshift32: deterministic, no libc state. */
static uint32_t rng = 0x2545F491U;
static uint32_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

TEST(graph_list, MutatedAndRandomListsNeverCrashTheValidator) {
    static uint8_t seed[LIST_MAX];
    graph_bld_t b;
    GraphBldBegin(&b, seed, sizeof(seed), GRAPH_BLD_AA, 2, 2);
    GraphBldPolyline(&b, 1, 2, 1, tri, 3);
    GraphBldPolygon(&b, 2, tri, 3);
    GraphBldTriangles(&b, 3, tri, 1);
    GraphBldRect(&b, 4, 3, 0, 0, 160, 80);
    GraphBldText(&b, 5, 2, 1, 0, 0, "héllo", 6);
    GraphBldImage(&b, 1, 0, 0);
    GraphBldGrid(&b, 0, 0, 0);
    size_t n = (size_t)GraphBldEnd(&b);
    TEST_ASSERT_EQUAL_INT(0, GraphListValidate(seed, n, &lim));

    unsigned accepted = 0;
    for (uint32_t i = 0; i < FUZZ_ROUNDS; i++) {
        size_t len = n;
        memcpy(buf, seed, n);
        uint32_t kind = next() % 4;
        if (kind == 0) { /* flip a few bytes */
            for (int k = 0; k < 1 + (int)(next() % 4); k++)
                buf[next() % n] = (uint8_t)next();
        } else if (kind == 1) { /* truncate */
            len = next() % (n + 1);
        } else if (kind == 2) { /* random bytes behind a valid header */
            len = 8 + next() % 128;
            for (size_t k = 8; k < len; k++)
                buf[k] = (uint8_t)next();
        } else { /* a random record count and length field */
            buf[4] = (uint8_t)next();
            buf[10] = (uint8_t)next();
            buf[11] = (uint8_t)(next() & 3);
        }
        int rc = GraphListValidate(buf, len, &lim);
        TEST_ASSERT_TRUE(rc == 0 || rc == -EINVAL || rc == -ENOSPC);
        if (rc == 0) {
            accepted++;
            /* An accepted list walks cleanly to its end. */
            size_t off = GRAPH_LIST_HDR;
            unsigned seen = 0;
            while (GraphListNext(buf, len, &off) != NULL)
                seen++;
            TEST_ASSERT_EQUAL_UINT(GraphListCount(buf), seen);
            TEST_ASSERT_EQUAL_UINT(len, off);
        }
    }
    TEST_ASSERT_GREATER_THAN_UINT(0, accepted);
}

TEST_GROUP_RUNNER(graph_list) {
    RUN_TEST_CASE(graph_list, EmptyListIsValid);
    RUN_TEST_CASE(graph_list, EveryOpcodeEncodedByTheClientValidates);
    RUN_TEST_CASE(graph_list, NextWalksEveryRecordOnce);
    RUN_TEST_CASE(graph_list, ShortOrNullInputIsEinval);
    RUN_TEST_CASE(graph_list, HeaderFieldsAreChecked);
    RUN_TEST_CASE(graph_list, RecordCountMustMatchTheRecords);
    RUN_TEST_CASE(graph_list, TrailingBytesAreEinval);
    RUN_TEST_CASE(graph_list, RecordHeaderIsChecked);
    RUN_TEST_CASE(graph_list, OversizedListIsEnospcEvenWhenMalformed);
    RUN_TEST_CASE(graph_list, PolylineLimits);
    RUN_TEST_CASE(graph_list, PolygonAndTriangleCounts);
    RUN_TEST_CASE(graph_list, AShortPointRecordAtTheEndIsNotReadPast);
    RUN_TEST_CASE(graph_list, RectangleBodyIsChecked);
    RUN_TEST_CASE(graph_list, TextFieldsAreChecked);
    RUN_TEST_CASE(graph_list, ImageAndGridIdsAreBoundByTheGrant);
    RUN_TEST_CASE(graph_list, BuilderStopsAtTheFirstError);
    RUN_TEST_CASE(graph_list, MutatedAndRandomListsNeverCrashTheValidator);
}
