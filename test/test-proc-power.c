/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <power-source.h>
#include <vfs-procfs.h>
#include <vfs.h>
#include <wanted-vfs-api.h>

/* proc_power — how a reading becomes /proc/power's lines, and how the nodes
 * of a `battery` driver become a reading. */

TEST_GROUP(proc_power);

#define ALARM_NONE "wake_alarm_s:\tn/a\n"

typedef struct node_t {
    const char *path;
    const char *line; /* NULL makes the read fail */
} node_t;

struct vfs_driver_ctx_t {
    const node_t *nodes;
    size_t cnt;
    int open;
};

static int nodeOpen(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags) {
    TEST_ASSERT_FALSE(VFS_O_IS_WRITE(flags));
    for (size_t i = 0; i < d->cnt; i++) {
        if (strcmp(d->nodes[i].path, path) == 0) {
            d->open++;
            return (int)i;
        }
    }
    return -ENOENT;
}

static int nodeClose(vfs_driver_ctx_t d, int fd) {
    (void)fd;
    d->open--;
    return 0;
}

static int nodeRead(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte) {
    const char *line = d->nodes[fd].line;
    if (line == NULL)
        return -EIO;
    size_t n = strlen(line) < nbyte ? strlen(line) : nbyte;
    memcpy(buf, line, n);
    return (int)n;
}

static void expectBattery(power_supply_t supply, int level,
                          power_charge_t charging, const node_t *nodes,
                          size_t cnt) {
    struct vfs_driver_ctx_t d = {nodes, cnt, 0};
    vfs_driver_t drv = {
        .ctx = &d, .Open = nodeOpen, .Close = nodeClose, .Read = nodeRead};
    power_reading_t r;
    PowerReadBattery(&drv, &r);
    TEST_ASSERT_EQUAL_INT(supply, r.supply);
    TEST_ASSERT_EQUAL_INT(level, r.levelPct);
    TEST_ASSERT_EQUAL_INT(charging, r.charging);
    TEST_ASSERT_EQUAL_INT(0, d.open);
}

static power_reading_t reading;
static int readingRc;

static int fakeSource(void *ctx, power_reading_t *out) {
    TEST_ASSERT_EQUAL_PTR(&reading, ctx);
    *out = reading;
    return readingRc;
}

static void expectText(const char *want) {
    char buf[96] = {0};
    TEST_ASSERT_EQUAL_INT((int)strlen(want),
                          WantedProcReadPower(NULL, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING(want, buf);
}

TEST_SETUP(proc_power) {
    readingRc = 0;
    PowerSourceSet(fakeSource, &reading);
}

TEST_TEAR_DOWN(proc_power) { PowerSourceSet(NULL, NULL); }

TEST(proc_power, RendersTheBoardsSource) {
    reading = (power_reading_t){POWER_SUPPLY_BATTERY, 0, POWER_CHARGE_NO};
    expectText("source:\tbattery\nlevel_pct:\t0\ncharging:\tno\n" ALARM_NONE);
    reading = (power_reading_t){POWER_SUPPLY_GRID, 100, POWER_CHARGE_YES};
    expectText("source:\tgrid\nlevel_pct:\t100\ncharging:\tyes\n" ALARM_NONE);
    reading = (power_reading_t){POWER_SUPPLY_GRID, POWER_LEVEL_UNKNOWN,
                                POWER_CHARGE_UNKNOWN};
    expectText("source:\tgrid\nlevel_pct:\tn/a\ncharging:\tn/a\n" ALARM_NONE);
}

TEST(proc_power, FailedOrBadReadingIsNotAvailable) {
    reading = (power_reading_t){POWER_SUPPLY_GRID, 101, POWER_CHARGE_NO};
    expectText("source:\tgrid\nlevel_pct:\tn/a\ncharging:\tno\n" ALARM_NONE);
    reading = (power_reading_t){POWER_SUPPLY_BATTERY, 50, POWER_CHARGE_YES};
    readingRc = -EIO;
    expectText("source:\tn/a\nlevel_pct:\tn/a\ncharging:\tn/a\n" ALARM_NONE);
}

TEST(proc_power, StatusGivesTheSupply) {
    const node_t off[] = {{"main/status", "discharging\n"},
                          {"main/capacity", "63\n"}};
    expectBattery(POWER_SUPPLY_BATTERY, 63, POWER_CHARGE_NO, off, 2);
    const node_t chg[] = {{"main/status", "charging\n"},
                          {"main/capacity", "0\n"}};
    expectBattery(POWER_SUPPLY_GRID, 0, POWER_CHARGE_YES, chg, 2);
    const node_t full[] = {{"main/status", "idle\n"},
                           {"main/capacity", "100\n"}};
    expectBattery(POWER_SUPPLY_GRID, 100, POWER_CHARGE_NO, full, 2);
}

TEST(proc_power, OnlineWinsOverStatus) {
    const node_t off[] = {{"main/online", "0\n"}, {"main/status", "idle\n"}};
    expectBattery(POWER_SUPPLY_BATTERY, POWER_LEVEL_UNKNOWN, POWER_CHARGE_NO,
                  off, 2);
    const node_t on[] = {{"main/online", "1\n"},
                         {"main/status", "discharging\n"}};
    expectBattery(POWER_SUPPLY_GRID, POWER_LEVEL_UNKNOWN, POWER_CHARGE_NO, on,
                  2);
}

/* A charger that does not answer must not be guessed around from `status`. */
TEST(proc_power, UnreadableOnlineNamesNoSupply) {
    const node_t eio[] = {{"main/online", NULL},
                          {"main/status", "idle\n"},
                          {"main/capacity", "40\n"}};
    expectBattery(POWER_SUPPLY_UNKNOWN, 40, POWER_CHARGE_NO, eio, 3);
    const node_t empty[] = {{"main/online", ""}, {"main/status", "idle\n"}};
    expectBattery(POWER_SUPPLY_UNKNOWN, POWER_LEVEL_UNKNOWN, POWER_CHARGE_NO,
                  empty, 2);
}

/* A status that cannot be read or is not known leaves the other values. */
TEST(proc_power, UnreadableStatusLeavesTheRest) {
    const node_t eio[] = {{"main/online", "1\n"},
                          {"main/status", NULL},
                          {"main/capacity", "40\n"}};
    expectBattery(POWER_SUPPLY_GRID, 40, POWER_CHARGE_UNKNOWN, eio, 3);
    const node_t odd[] = {{"main/status", "resting\n"},
                          {"main/capacity", "40\n"}};
    expectBattery(POWER_SUPPLY_UNKNOWN, 40, POWER_CHARGE_UNKNOWN, odd, 2);
}

TEST(proc_power, BadLevelIsUnknown) {
    static const char *const bad[] = {NULL,   "",     "\n",  "101\n",
                                      "-1\n", "5x\n", " 5\n"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const node_t n[] = {{"main/status", "idle\n"},
                            {"main/capacity", bad[i]}};
        expectBattery(POWER_SUPPLY_GRID, POWER_LEVEL_UNKNOWN, POWER_CHARGE_NO,
                      n, 2);
    }
}

TEST(proc_power, NoNodesIsUnknown) {
    expectBattery(POWER_SUPPLY_UNKNOWN, POWER_LEVEL_UNKNOWN,
                  POWER_CHARGE_UNKNOWN, NULL, 0);
}

TEST(proc_power, ReadsThroughTheNamespace) {
    char buf[96] = {0};
    vfs_ctx_t vfs = VfsInit();
    ProcFs_Register(vfs, "power", WantedProcReadPower, false);
    VfsSetPrivileged(vfs, false);
    reading = (power_reading_t){POWER_SUPPLY_BATTERY, 42, POWER_CHARGE_NO};
    int fd = VfsOpen(vfs, "/proc/power", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_GREATER_THAN_INT(0, VfsRead(vfs, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING(
        "source:\tbattery\nlevel_pct:\t42\ncharging:\tno\n" ALARM_NONE, buf);
    TEST_ASSERT_EQUAL_INT(0, VfsRead(vfs, fd, buf, sizeof(buf)));
    VfsClose(vfs, fd);
    VfsDestroy(&vfs);
}

TEST(proc_power, ShortBufferGetsTheStart) {
    char small[8];
    memset(small, 0x7f, sizeof(small));
    reading = (power_reading_t){POWER_SUPPLY_GRID, 5, POWER_CHARGE_NO};
    TEST_ASSERT_EQUAL_INT(6, WantedProcReadPower(NULL, small, 6));
    TEST_ASSERT_EQUAL_MEMORY("source", small, 6);
    TEST_ASSERT_EQUAL_HEX8(0x7f, (unsigned char)small[6]);
    TEST_ASSERT_EQUAL_INT(-EINVAL, WantedProcReadPower(NULL, NULL, 6));
    TEST_ASSERT_EQUAL_INT(-EINVAL, WantedProcReadPower(NULL, small, 0));
}

TEST_GROUP_RUNNER(proc_power) {
    RUN_TEST_CASE(proc_power, RendersTheBoardsSource);
    RUN_TEST_CASE(proc_power, FailedOrBadReadingIsNotAvailable);
    RUN_TEST_CASE(proc_power, StatusGivesTheSupply);
    RUN_TEST_CASE(proc_power, OnlineWinsOverStatus);
    RUN_TEST_CASE(proc_power, UnreadableOnlineNamesNoSupply);
    RUN_TEST_CASE(proc_power, UnreadableStatusLeavesTheRest);
    RUN_TEST_CASE(proc_power, BadLevelIsUnknown);
    RUN_TEST_CASE(proc_power, NoNodesIsUnknown);
    RUN_TEST_CASE(proc_power, ReadsThroughTheNamespace);
    RUN_TEST_CASE(proc_power, ShortBufferGetsTheStart);
}
