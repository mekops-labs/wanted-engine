/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <pthread.h>
#include <string.h>

#include "dummy-fs.h"
#include <platform.h>
#include <wanted-api.h>
#include <wapp-ram.h>

/* wapp_ram -- the runtime's blocks counted for the wapp whose thread takes
 * them, and the memory figures built from them. */

TEST_GROUP(wapp_ram);

TEST_SETUP(wapp_ram) { WappRamBind(1); }

TEST_TEAR_DOWN(wapp_ram) {
    DummyExtramRefuse(0, 0);
    WappRamUnbind(1);
}

TEST(wapp_ram, CountsWhatTheThreadHolds) {
    void *a = WappRamMalloc(1000);
    void *b = WappRamMalloc(50000);
    TEST_ASSERT_EQUAL_size_t(PlatformExtramSize(a) + PlatformExtramSize(b),
                             WappRamHeld(1));
    TEST_ASSERT_TRUE(WappRamHeld(1) >= 51000);
    WappRamFree(b);
    TEST_ASSERT_EQUAL_size_t(PlatformExtramSize(a), WappRamHeld(1));
    WappRamFree(a);
    WappRamFree(NULL);
    TEST_ASSERT_EQUAL_size_t(0, WappRamHeld(1));
}

TEST(wapp_ram, FollowsAResize) {
    void *p = WappRamRealloc(NULL, 100);
    TEST_ASSERT_EQUAL_size_t(PlatformExtramSize(p), WappRamHeld(1));
    p = WappRamRealloc(p, 90000);
    TEST_ASSERT_EQUAL_size_t(PlatformExtramSize(p), WappRamHeld(1));
    p = WappRamRealloc(p, 10);
    TEST_ASSERT_EQUAL_size_t(PlatformExtramSize(p), WappRamHeld(1));
    WappRamFree(p);
    TEST_ASSERT_EQUAL_size_t(0, WappRamHeld(1));
}

TEST(wapp_ram, IgnoresARefusedBlock) {
    DummyExtramRefuse(4096, 4096);
    TEST_ASSERT_NULL(WappRamMalloc(4096));
    TEST_ASSERT_EQUAL_size_t(0, WappRamHeld(1));
}

/* A block of another thread, bound to slot 2 where `arg` says so. */
static void *otherThread(void *arg) {
    if (arg != NULL)
        WappRamBind(2);
    void *p = WappRamMalloc(7000);
    size_t held = WappRamHeld(2);
    WappRamFree(p);
    WappRamUnbind(2);
    return (void *)held;
}

static size_t heldByOther(void *bind) {
    pthread_t t;
    void *held = NULL;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, otherThread, bind));
    pthread_join(t, &held);
    return (size_t)held;
}

TEST(wapp_ram, KeepsThreadsApart) {
    int yes = 1;
    void *mine = WappRamMalloc(100);
    size_t before = WappRamHeld(1);
    TEST_ASSERT_TRUE(heldByOther(&yes) >= 7000);
    TEST_ASSERT_EQUAL_size_t(0, heldByOther(NULL));
    TEST_ASSERT_EQUAL_size_t(before, WappRamHeld(1));
    WappRamFree(mine);
}

TEST(wapp_ram, AnUnboundSlotHoldsNothing) {
    void *p = WappRamMalloc(100);
    WappRamUnbind(1);
    TEST_ASSERT_EQUAL_size_t(0, WappRamHeld(1));
    WappRamBind(1);
    /* From before the bind, so it takes nothing off. */
    WappRamFree(p);
    TEST_ASSERT_EQUAL_size_t(0, WappRamHeld(1));
    TEST_ASSERT_EQUAL_size_t(0, WappRamHeld(CONFIG_WANTED_MAX_WAPPS));
    WappRamBind(CONFIG_WANTED_MAX_WAPPS);
}

TEST(wapp_ram, StatsAddTheStackAndTheRuntime) {
    wapp_data_t ctx;
    wapp_state_t st;
    memset(&ctx, 0, sizeof(ctx));
    ctx.id = 1;
    void *p = WappRamMalloc(2000);
    WantedWappMemStats(&ctx, true, &st);
    TEST_ASSERT_EQUAL_size_t(PlatformWorkerStackSize() + WappRamHeld(1),
                             st.ram_bytes);
    TEST_ASSERT_EQUAL_size_t(0, st.mem_bytes_max);
    WantedWappMemStats(&ctx, false, &st);
    TEST_ASSERT_EQUAL_size_t(0, st.ram_bytes);
    WantedWappMemStats(NULL, true, &st);
    TEST_ASSERT_EQUAL_size_t(0, st.ram_bytes);
    WappRamFree(p);
}

/* A wapp whose teardown has begun still reads RUNNING, over a freed runtime. */
TEST(wapp_ram, StatsLeaveAnEndingWappAlone) {
    wapp_data_t ctx;
    wapp_state_t st;
    uint8_t freed[64];
    memset(freed, 0xa5, sizeof(freed));
    memset(&ctx, 0, sizeof(ctx));
    ctx.id = 1;
    ctx.ending = true;
    ctx.wamr = (struct wamrData_t *)freed;
    WantedWappMemStats(&ctx, true, &st);
    TEST_ASSERT_EQUAL_size_t(0, st.mem_bytes_cur);
    TEST_ASSERT_EQUAL_size_t(0, st.mem_bytes_max);
}

TEST_GROUP_RUNNER(wapp_ram) {
    RUN_TEST_CASE(wapp_ram, CountsWhatTheThreadHolds);
    RUN_TEST_CASE(wapp_ram, FollowsAResize);
    RUN_TEST_CASE(wapp_ram, IgnoresARefusedBlock);
    RUN_TEST_CASE(wapp_ram, KeepsThreadsApart);
    RUN_TEST_CASE(wapp_ram, AnUnboundSlotHoldsNothing);
    RUN_TEST_CASE(wapp_ram, StatsAddTheStackAndTheRuntime);
    RUN_TEST_CASE(wapp_ram, StatsLeaveAnEndingWappAlone);
}
