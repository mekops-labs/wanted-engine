/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <string.h>

#include "dummy-fs.h"
#include <wanted-vfs-api.h>

/* proc_memory — how the platform's RAM figures become /proc/memory's lines. */

static char text[512];

static const platform_ram_t NONE = {0, 0};

static void render(platform_ram_t internal, platform_ram_t external) {
    memset(text, 0, sizeof(text));
    DummyRamSet(internal, external);
    int n = WantedProcReadMemory(NULL, text, sizeof(text));
    TEST_ASSERT_EQUAL_INT((int)strlen(text), n);
}

/* The text from the first RAM line on. */
static const char *tail(void) {
    const char *pages = strstr(text, "wasm_pages_free:");
    TEST_ASSERT_NOT_NULL(pages);
    return strchr(pages, '\n') + 1;
}

TEST_GROUP(proc_memory);

TEST_SETUP(proc_memory) { DummyWappStateReset(); }

TEST_TEAR_DOWN(proc_memory) { DummyRamSet(NONE, NONE); }

TEST(proc_memory, SplitsTheRamInTheLastLines) {
    platform_ram_t internal = {.free_b = 96000, .total_b = 520000};
    platform_ram_t external = {.free_b = 0, .total_b = 8388608};
    render(internal, external);
    TEST_ASSERT_EQUAL_STRING("internal_free:\t96000 B\n"
                             "internal_total:\t520000 B\n"
                             "external_free:\t0 B\n"
                             "external_total:\t8388608 B\n",
                             tail());
}

TEST(proc_memory, LeavesOutAKindThatIsNotReported) {
    platform_ram_t internal = {.free_b = 96000, .total_b = 520000};
    render(internal, NONE);
    TEST_ASSERT_EQUAL_STRING("internal_free:\t96000 B\n"
                             "internal_total:\t520000 B\n",
                             tail());
    render(NONE, NONE);
    TEST_ASSERT_EQUAL_STRING("", tail());
}

TEST(proc_memory, ShortBufferKeepsTheFirstLines) {
    platform_ram_t ram = {.free_b = 1, .total_b = 2};
    DummyRamSet(ram, ram);
    char small[140] = {0};
    int n = WantedProcReadMemory(NULL, small, sizeof(small));
    TEST_ASSERT_EQUAL_INT(sizeof(small), n);
    TEST_ASSERT_NOT_NULL(strstr(small, "wasm_pages_free:\t"));
}

TEST_GROUP_RUNNER(proc_memory) {
    RUN_TEST_CASE(proc_memory, SplitsTheRamInTheLastLines);
    RUN_TEST_CASE(proc_memory, LeavesOutAKindThatIsNotReported);
    RUN_TEST_CASE(proc_memory, ShortBufferKeepsTheFirstLines);
}
