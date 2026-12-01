/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <cpu-sample.h>
#include <platform.h>

#define MS 1000000LL
#define US_PER_MS 1000U

static plat_cpu_clock_t clk;

TEST_GROUP(cpu_sample);

/* A clock is taken on its own thread, so it starts on a core. */
TEST_SETUP(cpu_sample) {
    clk = (plat_cpu_clock_t){0};
    clk.valid = true;
    clk.running = true;
}

TEST_TEAR_DOWN(cpu_sample) {}

TEST(cpu_sample, AThreadOnACoreWithAStillCounterRanTheWholeInterval) {
    TEST_ASSERT_EQUAL_INT64(500 * MS,
                            PlatformCpuSample(&clk, 500 * MS, 0, true));
    TEST_ASSERT_EQUAL_INT64(1500 * MS,
                            PlatformCpuSample(&clk, 1500 * MS, 0, true));
}

TEST(cpu_sample, APreemptedThreadWithAStillCounterIsNotCharged) {
    PlatformCpuSample(&clk, 0, 0, false);
    TEST_ASSERT_EQUAL_INT64(0, PlatformCpuSample(&clk, 7000 * MS, 0, false));
}

TEST(cpu_sample, AThreadResumedSinceTheLastSampleIsNotChargedTheInterval) {
    PlatformCpuSample(&clk, 750 * MS, 0, false);
    TEST_ASSERT_EQUAL_INT64(0, PlatformCpuSample(&clk, 1500 * MS, 0, true));
    TEST_ASSERT_EQUAL_INT64(750 * MS,
                            PlatformCpuSample(&clk, 2250 * MS, 0, true));
}

TEST(cpu_sample, AThreadThatEndedASliceIsChargedTheSlice) {
    PlatformCpuSample(&clk, 0, 0, false);
    TEST_ASSERT_EQUAL_INT64(
        40 * MS, PlatformCpuSample(&clk, 1000 * MS, 40 * US_PER_MS, false));
}

TEST(cpu_sample, ASliceAlreadyPartlyChargedIsChargedOnlyTheRest) {
    PlatformCpuSample(&clk, 750 * MS, 0, true);
    TEST_ASSERT_EQUAL_INT64(
        900 * MS, PlatformCpuSample(&clk, 1500 * MS, 900 * US_PER_MS, false));
}

TEST(cpu_sample, ARunningThreadWithASliceEndedIsChargedTheSlicesOnly) {
    PlatformCpuSample(&clk, 0, 0, true);
    TEST_ASSERT_EQUAL_INT64(
        30 * MS, PlatformCpuSample(&clk, 1000 * MS, 30 * US_PER_MS, true));
}

TEST(cpu_sample, ASliceRunningAcrossASampleIsChargedInFullWhenItEnds) {
    /* Preempted at 75 ms and 1425 ms: the 1350 ms slice between them counts
     * in full, though only 750 ms of wall time passed since the last sample. */
    TEST_ASSERT_EQUAL_INT64(
        75 * MS, PlatformCpuSample(&clk, 750 * MS, 75 * US_PER_MS, true));
    TEST_ASSERT_EQUAL_INT64(
        1425 * MS, PlatformCpuSample(&clk, 1500 * MS, 1425 * US_PER_MS, true));
}

TEST(cpu_sample, ACounterThatWrapsIsReadAsASmallStep) {
    clk.counter = 0xFFFFFFF0U;
    TEST_ASSERT_EQUAL_INT64(1 * MS,
                            PlatformCpuSample(&clk, 100 * MS, 0x3D8U, false));
}

TEST(cpu_sample, ALoopThatNeverYieldsIsChargedItsWholeRun) {
    int64_t cpu = 0;

    for (int i = 1; i <= 8; i++)
        cpu = PlatformCpuSample(&clk, i * 750 * MS, 0, true);
    TEST_ASSERT_EQUAL_INT64(6000 * MS, cpu);
}

TEST(cpu_sample, TwoSamplesAtOneInstantChargeNothing) {
    PlatformCpuSample(&clk, 100 * MS, 0, true);
    TEST_ASSERT_EQUAL_INT64(100 * MS,
                            PlatformCpuSample(&clk, 100 * MS, 0, true));
}

TEST_GROUP_RUNNER(cpu_sample) {
    RUN_TEST_CASE(cpu_sample,
                  AThreadOnACoreWithAStillCounterRanTheWholeInterval);
    RUN_TEST_CASE(cpu_sample, APreemptedThreadWithAStillCounterIsNotCharged);
    RUN_TEST_CASE(cpu_sample,
                  AThreadResumedSinceTheLastSampleIsNotChargedTheInterval);
    RUN_TEST_CASE(cpu_sample, AThreadThatEndedASliceIsChargedTheSlice);
    RUN_TEST_CASE(cpu_sample, ASliceAlreadyPartlyChargedIsChargedOnlyTheRest);
    RUN_TEST_CASE(cpu_sample,
                  ARunningThreadWithASliceEndedIsChargedTheSlicesOnly);
    RUN_TEST_CASE(cpu_sample,
                  ASliceRunningAcrossASampleIsChargedInFullWhenItEnds);
    RUN_TEST_CASE(cpu_sample, ACounterThatWrapsIsReadAsASmallStep);
    RUN_TEST_CASE(cpu_sample, ALoopThatNeverYieldsIsChargedItsWholeRun);
    RUN_TEST_CASE(cpu_sample, TwoSamplesAtOneInstantChargeNothing);
}
