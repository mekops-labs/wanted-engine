/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <string.h>
#include <time.h>

#include <platform.h>
#include <wanted-api.h>
#include <wapp-burst.h>
#include <wasi/wasi-internal.h>

#ifdef CONFIG_WANTED_EXEC_WATCHDOG

#define BUDGET_NS (3000LL * 1000000LL)
#define MS_NS 1000000LL
#define PAUSE_NS (CONFIG_WANTED_SUPERVISOR_RUN_MS * MS_NS)

static int64_t fake;
static unsigned endedCalls;
static unsigned endedBefore;
static wapp_data_t *endedCtx;
static int64_t endedRan;

static int64_t fakeNow(void) { return fake; }

static char endedName[16];
static int64_t shortestSeen;

static void recordEnd(wapp_data_t *ctx, const char *name, int64_t ranNs) {
    strncpy(endedName, name, sizeof(endedName) - 1);
    endedName[sizeof(endedName) - 1] = '\0';
    endedCalls++;
    endedCtx = ctx;
    endedRan = ranNs;
}

static wapp_data_t ctx0;
static wapp_data_t ctx1;
static wapp_t wapp0;

TEST_GROUP(wapp_burst);

TEST_SETUP(wapp_burst) {
    WappBurstInit();
    WappBurstSetClock(fakeNow);
    fake = 1000 * MS_NS;
    endedCalls = 0;
    endedBefore = WappBurstEnded(0);
    endedCtx = NULL;
    endedRan = 0;
    ctx0.id = 0;
    ctx1.id = 1;
    wapp0.cfg.burstMs = 0;
    ctx0.wapp = &wapp0;
}

TEST_TEAR_DOWN(wapp_burst) {
    WappBurstUnbind(&ctx0);
    WappBurstUnbind(&ctx1);
    WappBurstSetClock(NULL);
}

TEST(wapp_burst, ARunPastTheBudgetIsEndedWithItsLength) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS + MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
    TEST_ASSERT_EQUAL_PTR(&ctx0, endedCtx);
    TEST_ASSERT_EQUAL_INT64(BUDGET_NS + MS_NS, endedRan);
    TEST_ASSERT_EQUAL_UINT(endedBefore + 1, WappBurstEnded(0));
}

TEST(wapp_burst, ARunInsideTheBudgetIsLeftAlone) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    TEST_ASSERT_EQUAL_UINT(0, endedCalls);
}

TEST(wapp_burst, AWaitThatBlocksResetsTheRun) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS - MS_NS;
    WappBurstWaitBegin();
    fake += 2 * MS_NS;
    WappBurstWaitEnd();
    fake += BUDGET_NS - MS_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    fake += 2 * MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, AWaitThatReturnsAtOnceDoesNotResetTheRun) {
    WappBurstBind(&ctx0, false);
    for (int i = 0; i < 100; i++) {
        fake += BUDGET_NS / 50;
        WappBurstWaitBegin();
        fake += MS_NS / 10;
        WappBurstWaitEnd();
    }
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, AWaitInProgressIsNeverEnded) {
    WappBurstBind(&ctx0, false);
    WappBurstWaitBegin();
    fake += 20 * BUDGET_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    WappBurstWaitEnd();
}

TEST(wapp_burst, NestedWaitsCountAsTheOutermost) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS;
    WappBurstWaitBegin();
    WappBurstWaitBegin();
    fake += 5 * MS_NS;
    WappBurstWaitEnd();
    fake += 5 * MS_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    WappBurstWaitEnd();
    fake += BUDGET_NS - MS_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, TheSupervisorIsNotWatched) {
    WappBurstBind(&ctx0, true);
    fake += 20 * BUDGET_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, TheSupervisorPausesAfterALongRun) {
    WappBurstBind(&ctx0, true);
    fake += PAUSE_NS - MS_NS;
    TEST_ASSERT_FALSE(WappBurstPause());
    fake += MS_NS;
    TEST_ASSERT_TRUE(WappBurstPause());
    /* The pause starts a new run. */
    TEST_ASSERT_FALSE(WappBurstPause());
    fake += PAUSE_NS;
    TEST_ASSERT_TRUE(WappBurstPause());
}

/* A null guest address ends each call before it needs an instance. */
TEST(wapp_burst, ACallThatNeedsNoContextPausesTheSupervisor) {
    static const char ns[] = "wasi_snapshot_preview1";
    int32_t (*yield)(void *) = WasiNative(ns, "sched_yield");
    int32_t (*res)(void *, int32_t, int32_t) = WasiNative(ns, "clock_res_get");
    int32_t (*rnd)(void *, int32_t, int32_t) = WasiNative(ns, "random_get");
    int32_t (*now)(void *, int32_t, int64_t, int32_t) =
        WasiNative(ns, "clock_time_get");

    WappBurstBind(&ctx0, true);
    for (int i = 0; i < 4; i++) {
        fake += PAUSE_NS;
        if (i == 0)
            yield(NULL);
        else if (i == 1)
            res(NULL, 0, 0);
        else if (i == 2)
            rnd(NULL, 0, 0);
        else
            now(NULL, 0, 0, 0);
        /* The call paused, so the run is new. */
        TEST_ASSERT_FALSE_MESSAGE(WappBurstPause(), "the call did not pause");
    }
}

TEST(wapp_burst, AWaitOfTheSupervisorSparesItThePause) {
    WappBurstBind(&ctx0, true);
    fake += PAUSE_NS - MS_NS;
    WappBurstWaitBegin();
    fake += 2 * MS_NS;
    WappBurstWaitEnd();
    fake += PAUSE_NS - MS_NS;
    TEST_ASSERT_FALSE(WappBurstPause());
}

TEST(wapp_burst, OnlyABoundSupervisorPauses) {
    fake += 2 * PAUSE_NS;
    TEST_ASSERT_FALSE(WappBurstPause());
    WappBurstBind(&ctx0, false);
    fake += 2 * PAUSE_NS;
    TEST_ASSERT_FALSE(WappBurstPause());
    WappBurstUnbind(&ctx0);
    WappBurstBind(&ctx0, true);
    WappBurstUnbind(&ctx0);
    fake += 2 * PAUSE_NS;
    TEST_ASSERT_FALSE(WappBurstPause());
}

TEST(wapp_burst, AnEndedRunIsNotEndedAgainUntilAnotherBudgetPasses) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS + MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
    fake += BUDGET_NS - MS_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    fake += 2 * MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
    TEST_ASSERT_EQUAL_UINT(endedBefore + 2, WappBurstEnded(0));
}

TEST(wapp_burst, OnlyTheWappOverTheBudgetIsEnded) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS;
    WappBurstBind(&ctx1, false);
    fake += MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
    TEST_ASSERT_EQUAL_PTR(&ctx0, endedCtx);
}

TEST(wapp_burst, AnUnboundWappIsNotScanned) {
    WappBurstBind(&ctx0, false);
    WappBurstUnbind(&ctx0);
    fake += 20 * BUDGET_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, AThreadWithoutAWappIgnoresWaits) {
    WappBurstUnbind(&ctx0);
    WappBurstWaitBegin();
    WappBurstWaitEnd();
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, ALaunchConfigBudgetReplacesTheDefault) {
    wapp0.cfg.burstMs = 500;
    WappBurstBind(&ctx0, false);
    fake += 500 * MS_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    fake += MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
    TEST_ASSERT_EQUAL_INT64(501 * MS_NS, endedRan);
}

TEST(wapp_burst, ALaunchConfigBudgetMayBeLongerThanTheDefault) {
    wapp0.cfg.burstMs = WAPP_BURST_CEILING_MS;
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS + MS_NS;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    fake += (int64_t)WAPP_BURST_CEILING_MS * MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, ABudgetAboveTheCeilingIsHeldToIt) {
    wapp0.cfg.burstMs = WAPP_BURST_CEILING_MS * 10;
    WappBurstBind(&ctx0, false);
    fake += ((int64_t)WAPP_BURST_CEILING_MS + 1) * MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

TEST(wapp_burst, TheDefaultAppliesWhenTheWappHasNoRecord) {
    ctx0.wapp = NULL;
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS + MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
}

/* Takes the table lock, so it deadlocks if called under it. */
static void lockingEnd(wapp_data_t *ctx, const char *name, int64_t ranNs) {
    recordEnd(ctx, name, ranNs);
    shortestSeen = WappBurstShortestNs(BUDGET_NS);
}

TEST(wapp_burst, TheEndRunsOutsideTheLockWithTheWappsName) {
    strcpy(wapp0.name, "spinner");
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS + MS_NS;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, lockingEnd));
    TEST_ASSERT_EQUAL_STRING("spinner", endedName);
    TEST_ASSERT_EQUAL_INT64(BUDGET_NS, shortestSeen);
}

TEST(wapp_burst, TheShortestBoundBudgetSetsTheScan) {
    TEST_ASSERT_EQUAL_INT64(BUDGET_NS, WappBurstShortestNs(BUDGET_NS));
    wapp0.cfg.burstMs = 300;
    WappBurstBind(&ctx0, false);
    TEST_ASSERT_EQUAL_INT64(300 * MS_NS, WappBurstShortestNs(BUDGET_NS));
    WappBurstUnbind(&ctx0);
    TEST_ASSERT_EQUAL_INT64(BUDGET_NS, WappBurstShortestNs(BUDGET_NS));
}

static int64_t wallNs(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

TEST(wapp_burst, TimeOffTheCpuIsNotChargedWhereThereIsACpuClock) {
    plat_cpu_clock_t c;

    PlatformThreadCpuClock(&c);
    if (PlatformThreadCpuNs(&c) < 0)
        TEST_IGNORE_MESSAGE("no thread CPU clock on this host");
    WappBurstSetClock(NULL);
    WappBurstBind(&ctx0, false);
    /* 60 ms asleep, outside any counted wait, against a 20 ms budget. */
    struct timespec nap = {0, 60 * MS_NS};
    nanosleep(&nap, NULL);
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(wallNs(), 20 * MS_NS, recordEnd));
    /* Charge at least 25 ms of CPU time against a 20 ms budget, bounded by wall
     * time so a stalled host never hangs the test. */
    int64_t cpuStart = PlatformThreadCpuNs(&c);
    int64_t deadline = wallNs() + 2000 * MS_NS;
    volatile unsigned spin = 0;
    while (PlatformThreadCpuNs(&c) - cpuStart < 25 * MS_NS &&
           wallNs() < deadline)
        spin++;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(wallNs(), 20 * MS_NS, recordEnd));
}

TEST(wapp_burst, ASubMillisecondWaitInProgressDoesNotHideAnOverBudgetRun) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS + MS_NS;
    WappBurstWaitBegin();
    fake += MS_NS / 2;
    TEST_ASSERT_EQUAL_UINT(1, WappBurstScan(fake, BUDGET_NS, recordEnd));
    WappBurstWaitEnd();
}

TEST(wapp_burst,
     AWaitEnteredInsideTheBudgetIsNotEndedDuringItsFirstMillisecond) {
    WappBurstBind(&ctx0, false);
    fake += BUDGET_NS - MS_NS / 4;
    WappBurstWaitBegin();
    fake += MS_NS / 2;
    TEST_ASSERT_EQUAL_UINT(0, WappBurstScan(fake, BUDGET_NS, recordEnd));
    WappBurstWaitEnd();
}

TEST(wapp_burst, PlatformCpuClockToleratesNull) {
    PlatformThreadCpuClock(NULL);
    TEST_ASSERT_EQUAL_INT64(-1, PlatformThreadCpuNs(NULL));
}

TEST_GROUP_RUNNER(wapp_burst) {
    RUN_TEST_CASE(wapp_burst, ARunPastTheBudgetIsEndedWithItsLength);
    RUN_TEST_CASE(wapp_burst, ARunInsideTheBudgetIsLeftAlone);
    RUN_TEST_CASE(wapp_burst, AWaitThatBlocksResetsTheRun);
    RUN_TEST_CASE(wapp_burst, AWaitThatReturnsAtOnceDoesNotResetTheRun);
    RUN_TEST_CASE(wapp_burst, AWaitInProgressIsNeverEnded);
    RUN_TEST_CASE(wapp_burst, NestedWaitsCountAsTheOutermost);
    RUN_TEST_CASE(wapp_burst, TheSupervisorIsNotWatched);
    RUN_TEST_CASE(wapp_burst, TheSupervisorPausesAfterALongRun);
    RUN_TEST_CASE(wapp_burst, ACallThatNeedsNoContextPausesTheSupervisor);
    RUN_TEST_CASE(wapp_burst, AWaitOfTheSupervisorSparesItThePause);
    RUN_TEST_CASE(wapp_burst, OnlyABoundSupervisorPauses);
    RUN_TEST_CASE(wapp_burst,
                  AnEndedRunIsNotEndedAgainUntilAnotherBudgetPasses);
    RUN_TEST_CASE(wapp_burst, OnlyTheWappOverTheBudgetIsEnded);
    RUN_TEST_CASE(wapp_burst, AnUnboundWappIsNotScanned);
    RUN_TEST_CASE(wapp_burst, AThreadWithoutAWappIgnoresWaits);
    RUN_TEST_CASE(wapp_burst, ALaunchConfigBudgetReplacesTheDefault);
    RUN_TEST_CASE(wapp_burst, ALaunchConfigBudgetMayBeLongerThanTheDefault);
    RUN_TEST_CASE(wapp_burst, ABudgetAboveTheCeilingIsHeldToIt);
    RUN_TEST_CASE(wapp_burst, TheDefaultAppliesWhenTheWappHasNoRecord);
    RUN_TEST_CASE(wapp_burst, TheEndRunsOutsideTheLockWithTheWappsName);
    RUN_TEST_CASE(wapp_burst, TheShortestBoundBudgetSetsTheScan);
    RUN_TEST_CASE(wapp_burst, TimeOffTheCpuIsNotChargedWhereThereIsACpuClock);
    RUN_TEST_CASE(wapp_burst,
                  ASubMillisecondWaitInProgressDoesNotHideAnOverBudgetRun);
    RUN_TEST_CASE(
        wapp_burst,
        AWaitEnteredInsideTheBudgetIsNotEndedDuringItsFirstMillisecond);
    RUN_TEST_CASE(wapp_burst, PlatformCpuClockToleratesNull);
}

#else

TEST_GROUP(wapp_burst);
TEST_SETUP(wapp_burst) {}
TEST_TEAR_DOWN(wapp_burst) {}
TEST_GROUP_RUNNER(wapp_burst) {}

#endif
