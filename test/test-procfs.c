/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <string.h>

#include "test-utils.h"

#include <stdio.h>

#include <platform.h>
#include <registry.h>
#include <vfs-procfs.h>
#include <vfs-tarfs.h>
#include <vfs.h>
#include <vfs/vfs-internal.h>
#include <wanted-api.h>
#include <wanted-vfs-api.h>

static vfs_ctx_t vfs;

static int _ReadInfo(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    const char data[] = "info-data";
    size_t n = sizeof(data) - 1;
    if (n > bufLen)
        n = bufLen;
    memcpy(buf, data, n);
    return (int)n;
}

static int _ReadPriv(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    const char data[] = "secret";
    size_t n = sizeof(data) - 1;
    if (n > bufLen)
        n = bufLen;
    memcpy(buf, data, n);
    return (int)n;
}

/***************************************/
TEST_GROUP(procfs_register);
/***************************************/

TEST_SETUP(procfs_register) { vfs = VfsInit(); }

TEST_TEAR_DOWN(procfs_register) { VfsDestroy(&vfs); }

TEST(procfs_register, RejectsInvalidArgs) {
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          ProcFs_Register(NULL, "x", _ReadInfo, false));
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          ProcFs_Register(vfs, NULL, _ReadInfo, false));
    TEST_ASSERT_EQUAL_INT(-EINVAL, ProcFs_Register(vfs, "", _ReadInfo, false));
    TEST_ASSERT_EQUAL_INT(-EINVAL, ProcFs_Register(vfs, "x", NULL, false));
}

TEST(procfs_register, RejectsNameTooLong) {
    char long_name[MAX_ENTRY_NAME_LEN + 2];
    memset(long_name, 'a', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    TEST_ASSERT_EQUAL_INT(-ENAMETOOLONG,
                          ProcFs_Register(vfs, long_name, _ReadInfo, false));
}

TEST(procfs_register, RejectsDuplicate) {
    TEST_ASSERT_EQUAL_INT(0, ProcFs_Register(vfs, "info", _ReadInfo, false));
    TEST_ASSERT_EQUAL_INT(-EEXIST,
                          ProcFs_Register(vfs, "info", _ReadInfo, false));
}

TEST(procfs_register, RejectsTableFull) {
    int r = 0;
    char name[4] = "a00";
    for (int i = 0; i <= VFS_PROCFS_MAX_ENTRIES; i++) {
        name[1] = '0' + i / 10;
        name[2] = '0' + i % 10;
        r = ProcFs_Register(vfs, name, _ReadInfo, false);
    }
    TEST_ASSERT_EQUAL_INT(-ENOSPC, r);
}

TEST_GROUP_RUNNER(procfs_register) {
    RUN_TEST_CASE(procfs_register, RejectsInvalidArgs);
    RUN_TEST_CASE(procfs_register, RejectsNameTooLong);
    RUN_TEST_CASE(procfs_register, RejectsDuplicate);
    RUN_TEST_CASE(procfs_register, RejectsTableFull);
}

/***************************************/
TEST_GROUP(procfs_open);
/***************************************/

TEST_SETUP(procfs_open) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "info", _ReadInfo, false);
    ProcFs_Register(vfs, "secret", _ReadPriv, true);
}

TEST_TEAR_DOWN(procfs_open) { VfsDestroy(&vfs); }

TEST(procfs_open, OpenRootSucceeds) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, NULL, VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_INT(0, out_err);
    ProcFs_Close(vfs, h);

    h = ProcFs_Open(vfs, "", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);
    ProcFs_Close(vfs, h);
}

TEST(procfs_open, OpenKnownEntry) {
    int out_err = -1;
    void *h = ProcFs_Open(vfs, "info", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_INT(0, out_err);
    ProcFs_Close(vfs, h);
}

TEST(procfs_open, OpenUnknownEntryReturnsEnoent) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, "no-such-entry", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NULL(h);
    TEST_ASSERT_EQUAL_INT(-ENOENT, out_err);
}

TEST(procfs_open, PrivilegedEntryBlockedWithoutPrivilege) {
    vfs->privileged = false;
    int out_err = 0;
    void *h = ProcFs_Open(vfs, "secret", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NULL(h);
    TEST_ASSERT_EQUAL_INT(-EACCES, out_err);
}

TEST(procfs_open, PrivilegedEntryAllowedWithPrivilege) {
    VfsSetPrivileged(vfs, true);
    int out_err = -1;
    void *h = ProcFs_Open(vfs, "secret", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_INT(0, out_err);
    ProcFs_Close(vfs, h);
}

TEST_GROUP_RUNNER(procfs_open) {
    RUN_TEST_CASE(procfs_open, OpenRootSucceeds);
    RUN_TEST_CASE(procfs_open, OpenKnownEntry);
    RUN_TEST_CASE(procfs_open, OpenUnknownEntryReturnsEnoent);
    RUN_TEST_CASE(procfs_open, PrivilegedEntryBlockedWithoutPrivilege);
    RUN_TEST_CASE(procfs_open, PrivilegedEntryAllowedWithPrivilege);
}

/***************************************/
TEST_GROUP(procfs_read);
/***************************************/

TEST_SETUP(procfs_read) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "info", _ReadInfo, false);
}

TEST_TEAR_DOWN(procfs_read) { VfsDestroy(&vfs); }

TEST(procfs_read, ReturnsDataOnFirstRead) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, "info", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    char buf[32] = {0};
    int n = ProcFs_Read(vfs, h, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_STRING("info-data", buf);

    /* Second read: EOF. */
    n = ProcFs_Read(vfs, h, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(0, n);

    ProcFs_Close(vfs, h);
}

TEST(procfs_read, RootHandleReturnsEisdir) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, NULL, VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    char buf[8];
    int n = ProcFs_Read(vfs, h, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(-EISDIR, n);

    ProcFs_Close(vfs, h);
}

TEST_GROUP_RUNNER(procfs_read) {
    RUN_TEST_CASE(procfs_read, ReturnsDataOnFirstRead);
    RUN_TEST_CASE(procfs_read, RootHandleReturnsEisdir);
}

/***************************************/
TEST_GROUP(procfs_stat);
/***************************************/

TEST_SETUP(procfs_stat) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "info", _ReadInfo, false);
}

TEST_TEAR_DOWN(procfs_stat) { VfsDestroy(&vfs); }

TEST(procfs_stat, RootIsDirectory) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, NULL, VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, ProcFs_Stat(vfs, h, &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_FILETYPE_DIRECTORY, st.filetype);

    ProcFs_Close(vfs, h);
}

TEST(procfs_stat, EntryIsRegularFile) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, "info", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, ProcFs_Stat(vfs, h, &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_FILETYPE_REGULAR_FILE, st.filetype);

    ProcFs_Close(vfs, h);
}

TEST_GROUP_RUNNER(procfs_stat) {
    RUN_TEST_CASE(procfs_stat, RootIsDirectory);
    RUN_TEST_CASE(procfs_stat, EntryIsRegularFile);
}

/***************************************/
TEST_GROUP(procfs_readdir);
/***************************************/

TEST_SETUP(procfs_readdir) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "info", _ReadInfo, false);
    ProcFs_Register(vfs, "status", _ReadInfo, false);
    ProcFs_Register(vfs, "secret", _ReadPriv, true);
}

TEST_TEAR_DOWN(procfs_readdir) { VfsDestroy(&vfs); }

TEST(procfs_readdir, UnprivilegedListOmitsPrivileged) {
    vfs->privileged = false;
    int out_err = 0;
    void *h = ProcFs_Open(vfs, NULL, VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    uint8_t buf[256];
    uint64_t cookie = 0;
    size_t used = 0;
    TEST_ASSERT_EQUAL_INT(
        0, ProcFs_ReadDir(vfs, h, buf, sizeof(buf), &cookie, &used));
    TEST_ASSERT_TRUE(used > 0);

    /* Only "info" and "status" should appear — "secret" is privileged. */
    TEST_ASSERT_FALSE(HasBytes(buf, used, "secret", 6));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "info", 4));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "status", 6));

    ProcFs_Close(vfs, h);
}

TEST(procfs_readdir, PrivilegedListIncludesAll) {
    VfsSetPrivileged(vfs, true);
    int out_err = 0;
    void *h = ProcFs_Open(vfs, NULL, VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    uint8_t buf[256];
    uint64_t cookie = 0;
    size_t used = 0;
    TEST_ASSERT_EQUAL_INT(
        0, ProcFs_ReadDir(vfs, h, buf, sizeof(buf), &cookie, &used));

    TEST_ASSERT_TRUE(HasBytes(buf, used, "secret", 6));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "info", 4));

    ProcFs_Close(vfs, h);
}

TEST(procfs_readdir, NonRootHandleReturnsEbadf) {
    int out_err = 0;
    void *h = ProcFs_Open(vfs, "info", VFS_O_RDONLY, &out_err);
    TEST_ASSERT_NOT_NULL(h);

    uint8_t buf[64];
    uint64_t cookie = 0;
    size_t used = 0;
    TEST_ASSERT_EQUAL_INT(
        -EBADF, ProcFs_ReadDir(vfs, h, buf, sizeof(buf), &cookie, &used));

    ProcFs_Close(vfs, h);
}

TEST_GROUP_RUNNER(procfs_readdir) {
    RUN_TEST_CASE(procfs_readdir, UnprivilegedListOmitsPrivileged);
    RUN_TEST_CASE(procfs_readdir, PrivilegedListIncludesAll);
    RUN_TEST_CASE(procfs_readdir, NonRootHandleReturnsEbadf);
}

/***************************************/
TEST_GROUP(procfs_via_vfs);
/***************************************/

TEST_SETUP(procfs_via_vfs) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "info", _ReadInfo, false);
    ProcFs_Register(vfs, "secret", _ReadPriv, true);
}

TEST_TEAR_DOWN(procfs_via_vfs) { VfsDestroy(&vfs); }

TEST(procfs_via_vfs, OpenAndReadEntry) {
    int fd = VfsOpen(vfs, "/proc/info", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);

    char buf[32] = {0};
    int n = VfsRead(vfs, fd, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_STRING("info-data", buf);

    TEST_ASSERT_EQUAL_INT(0, VfsClose(vfs, fd));
}

TEST(procfs_via_vfs, StatEntryIsRegularFile) {
    int fd = VfsOpen(vfs, "/proc/info", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);

    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, VfsStat(vfs, fd, &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_FILETYPE_REGULAR_FILE, st.filetype);

    VfsClose(vfs, fd);
}

TEST(procfs_via_vfs, UnprivilegedCannotOpenSecretEntry) {
    vfs->privileged = false;
    int fd = VfsOpen(vfs, "/proc/secret", VFS_O_RDONLY);
    TEST_ASSERT_EQUAL_INT(-EACCES, fd);
}

TEST(procfs_via_vfs, PrivilegedCanOpenSecretEntry) {
    VfsSetPrivileged(vfs, true);
    int fd = VfsOpen(vfs, "/proc/secret", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    VfsClose(vfs, fd);
}

TEST(procfs_via_vfs, MissingEntryReturnsEnoent) {
    int fd = VfsOpen(vfs, "/proc/no-such", VFS_O_RDONLY);
    TEST_ASSERT_EQUAL_INT(-ENOENT, fd);
}

TEST_GROUP_RUNNER(procfs_via_vfs) {
    RUN_TEST_CASE(procfs_via_vfs, OpenAndReadEntry);
    RUN_TEST_CASE(procfs_via_vfs, StatEntryIsRegularFile);
    RUN_TEST_CASE(procfs_via_vfs, UnprivilegedCannotOpenSecretEntry);
    RUN_TEST_CASE(procfs_via_vfs, PrivilegedCanOpenSecretEntry);
    RUN_TEST_CASE(procfs_via_vfs, MissingEntryReturnsEnoent);
}

/***************************************/
TEST_GROUP(procfs_clock_quality);
/***************************************/

TEST_SETUP(procfs_clock_quality) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "clock_quality", WantedProcReadClockQuality, false);
    WantedSetClockQuality(WANTED_CLOCK_UNCALIBRATED);
}

TEST_TEAR_DOWN(procfs_clock_quality) {
    VfsDestroy(&vfs);
    WantedSetClockQuality(WANTED_CLOCK_UNCALIBRATED);
}

/* Reads the node into `out` and returns its length. */
static int readQuality(char *out, size_t cap) {
    int fd = VfsOpen(vfs, "/proc/clock_quality", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    int n = VfsRead(vfs, fd, out, cap - 1);
    VfsClose(vfs, fd);
    TEST_ASSERT_TRUE(n >= 0);
    out[n] = '\0';
    return n;
}

TEST(procfs_clock_quality, DefaultIsUncalibrated) {
    char text[32];
    int n = readQuality(text, sizeof(text));
    TEST_ASSERT_EQUAL_STRING("clock_quality:\t3\n", text);
    TEST_ASSERT_EQUAL_INT((int)strlen("clock_quality:\t3\n"), n);
}

TEST(procfs_clock_quality, ReflectsCalibrationUpdate) {
    char text[32];
    WantedSetClockQuality(WANTED_CLOCK_SNTP_CALIBRATED);
    readQuality(text, sizeof(text));
    TEST_ASSERT_EQUAL_STRING("clock_quality:\t1\n", text);

    /* Re-open and re-read to observe the new value. */
    WantedSetClockQuality(WANTED_CLOCK_SIMPLE_CALIBRATION);
    readQuality(text, sizeof(text));
    TEST_ASSERT_EQUAL_STRING("clock_quality:\t2\n", text);

    WantedSetClockQuality(WANTED_CLOCK_HARDWARE_RTC);
    readQuality(text, sizeof(text));
    TEST_ASSERT_EQUAL_STRING("clock_quality:\t0\n", text);
}

TEST(procfs_clock_quality, IsTextLikeTheOtherNodes) {
    char text[32];
    readQuality(text, sizeof(text));
    for (size_t i = 0; text[i] != '\0'; i++)
        TEST_ASSERT_TRUE(text[i] == '\t' || text[i] == '\n' ||
                         (text[i] >= ' ' && text[i] < 0x7f));
}

TEST(procfs_clock_quality, ShortBufferGetsTheStartOfTheLine) {
    char text[8];
    WantedSetClockQuality(WANTED_CLOCK_SNTP_CALIBRATED);
    int n = WantedProcReadClockQuality(NULL, text, sizeof(text));
    TEST_ASSERT_EQUAL_INT((int)sizeof(text), n);
    TEST_ASSERT_EQUAL_MEMORY("clock_qu", text, sizeof(text));
}

TEST(procfs_clock_quality, RejectsNullAndEmptyBuffers) {
    char text[4];
    TEST_ASSERT_EQUAL_INT(-EINVAL, WantedProcReadClockQuality(NULL, NULL, 8));
    TEST_ASSERT_EQUAL_INT(-EINVAL, WantedProcReadClockQuality(NULL, text, 0));
}

TEST(procfs_clock_quality, RejectsOutOfRangeWrite) {
    WantedSetClockQuality(WANTED_CLOCK_HARDWARE_RTC);
    WantedSetClockQuality(99); /* must be ignored */
    TEST_ASSERT_EQUAL_UINT8(WANTED_CLOCK_HARDWARE_RTC, WantedGetClockQuality());
}

TEST_GROUP_RUNNER(procfs_clock_quality) {
    RUN_TEST_CASE(procfs_clock_quality, DefaultIsUncalibrated);
    RUN_TEST_CASE(procfs_clock_quality, ReflectsCalibrationUpdate);
    RUN_TEST_CASE(procfs_clock_quality, IsTextLikeTheOtherNodes);
    RUN_TEST_CASE(procfs_clock_quality, ShortBufferGetsTheStartOfTheLine);
    RUN_TEST_CASE(procfs_clock_quality, RejectsNullAndEmptyBuffers);
    RUN_TEST_CASE(procfs_clock_quality, RejectsOutOfRangeWrite);
}

/***************************************/
TEST_GROUP(procfs_dir);
/***************************************/

/* A minimal directory entry exercising the generic ProcFS hierarchy: a single
 * child directory "alpha" holding one leaf "x". */
static int _DirStat(vfs_ctx_t c, const char *sub, vfs_filetype_t *type) {
    (void)c;
    if (strcmp(sub, "") == 0 || strcmp(sub, "alpha") == 0) {
        *type = VFS_FILETYPE_DIRECTORY;
        return 0;
    }
    if (strcmp(sub, "alpha/x") == 0) {
        *type = VFS_FILETYPE_REGULAR_FILE;
        return 0;
    }
    return -ENOENT;
}

static int _DirRead(vfs_ctx_t c, const char *sub, void *buf, size_t bufLen) {
    (void)c;
    if (strcmp(sub, "alpha/x") != 0)
        return -EISDIR;
    const char data[] = "alpha-x";
    size_t n = sizeof(data) - 1;
    if (n > bufLen)
        n = bufLen;
    memcpy(buf, data, n);
    return (int)n;
}

static int _DirReadDir(vfs_ctx_t c, const char *sub, void *buf, size_t bufLen,
                       uint64_t *cookie, size_t *bufUsed) {
    (void)c;
    vfs_dir_entry_t root[] = {{"alpha", VFS_FILETYPE_DIRECTORY}};
    vfs_dir_entry_t alpha[] = {{"x", VFS_FILETYPE_REGULAR_FILE}};
    if (strcmp(sub, "") == 0)
        return VfsFlatDirReadDir(root, 1, buf, bufLen, cookie, bufUsed);
    if (strcmp(sub, "alpha") == 0)
        return VfsFlatDirReadDir(alpha, 1, buf, bufLen, cookie, bufUsed);
    return -ENOTDIR;
}

static const proc_dir_ops_t _dirOps = {_DirStat, _DirRead, _DirReadDir};

TEST_SETUP(procfs_dir) {
    vfs = VfsInit();
    ProcFs_Register(vfs, "info", _ReadInfo, false);
    ProcFs_RegisterDir(vfs, "things", &_dirOps, false);
}

TEST_TEAR_DOWN(procfs_dir) { VfsDestroy(&vfs); }

TEST(procfs_dir, RegisterRejectsIncompleteOps) {
    TEST_ASSERT_EQUAL_INT(-EINVAL, ProcFs_RegisterDir(vfs, "d", NULL, false));
    const proc_dir_ops_t partial = {_DirStat, NULL, _DirReadDir};
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          ProcFs_RegisterDir(vfs, "d", &partial, false));
}

TEST(procfs_dir, DirEntryRootIsDirectory) {
    int fd = VfsOpen(vfs, "/proc/things", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, VfsStat(vfs, fd, &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_FILETYPE_DIRECTORY, st.filetype);
    VfsClose(vfs, fd);
}

TEST(procfs_dir, SubdirIsDirectory) {
    int fd = VfsOpen(vfs, "/proc/things/alpha", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    vfs_stat_t st;
    TEST_ASSERT_EQUAL_INT(0, VfsStat(vfs, fd, &st));
    TEST_ASSERT_EQUAL_UINT8(VFS_FILETYPE_DIRECTORY, st.filetype);
    VfsClose(vfs, fd);
}

TEST(procfs_dir, LeafOpensAndReads) {
    int fd = VfsOpen(vfs, "/proc/things/alpha/x", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    char buf[32] = {0};
    int n = VfsRead(vfs, fd, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_STRING("alpha-x", buf);
    /* second read EOF */
    TEST_ASSERT_EQUAL_INT(0, VfsRead(vfs, fd, buf, sizeof(buf)));
    VfsClose(vfs, fd);
}

TEST(procfs_dir, UnknownChildReturnsEnoent) {
    TEST_ASSERT_EQUAL_INT(-ENOENT,
                          VfsOpen(vfs, "/proc/things/gamma", VFS_O_RDONLY));
    TEST_ASSERT_EQUAL_INT(-ENOENT,
                          VfsOpen(vfs, "/proc/things/alpha/z", VFS_O_RDONLY));
}

TEST(procfs_dir, FlatEntryRejectsSubpath) {
    /* A flat file entry has no children — a trailing segment is ENOENT. */
    TEST_ASSERT_EQUAL_INT(-ENOENT, VfsOpen(vfs, "/proc/info/x", VFS_O_RDONLY));
}

TEST(procfs_dir, RootReadDirListsChildren) {
    int fd = VfsOpen(vfs, "/proc/things", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    uint8_t buf[128];
    size_t used = 0;
    uint64_t cookie = 0;
    TEST_ASSERT_EQUAL_INT(
        0, VfsReadDir(vfs, fd, buf, sizeof(buf), &cookie, &used));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "alpha", 5));
    VfsClose(vfs, fd);
}

TEST(procfs_dir, SubdirReadDirListsLeaves) {
    int fd = VfsOpen(vfs, "/proc/things/alpha", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    uint8_t buf[128];
    size_t used = 0;
    uint64_t cookie = 0;
    TEST_ASSERT_EQUAL_INT(
        0, VfsReadDir(vfs, fd, buf, sizeof(buf), &cookie, &used));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "x", 1));
    VfsClose(vfs, fd);
}

TEST(procfs_dir, RootListingMarksDirEntry) {
    /* The /proc root advertises a registered directory entry as a directory. */
    int fd = VfsOpen(vfs, "/proc", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    uint8_t buf[256];
    size_t used = 0;
    uint64_t cookie = 0;
    TEST_ASSERT_EQUAL_INT(
        0, VfsReadDir(vfs, fd, buf, sizeof(buf), &cookie, &used));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "things", 6));
    TEST_ASSERT_TRUE(HasBytes(buf, used, "info", 4));
    VfsClose(vfs, fd);
}

TEST_GROUP_RUNNER(procfs_dir) {
    RUN_TEST_CASE(procfs_dir, RegisterRejectsIncompleteOps);
    RUN_TEST_CASE(procfs_dir, DirEntryRootIsDirectory);
    RUN_TEST_CASE(procfs_dir, SubdirIsDirectory);
    RUN_TEST_CASE(procfs_dir, LeafOpensAndReads);
    RUN_TEST_CASE(procfs_dir, UnknownChildReturnsEnoent);
    RUN_TEST_CASE(procfs_dir, FlatEntryRejectsSubpath);
    RUN_TEST_CASE(procfs_dir, RootReadDirListsChildren);
    RUN_TEST_CASE(procfs_dir, SubdirReadDirListsLeaves);
    RUN_TEST_CASE(procfs_dir, RootListingMarksDirEntry);
}

/***************************************/
TEST_GROUP(procfs_wanted_info);
/***************************************/

/* Every ceiling a supervisor checks a launch config against is reported here.
 * A missing line reads as "unknown" on that side, which is indistinguishable
 * from an older engine, so absence is silent and has to be caught here. */
static const char *const _kCeilingKeys[] = {
    "max_wapps:\t",   "max_wapp_name:\t", "max_path:\t",
    "max_drivers:\t", "max_options:\t",   "max_layers:\t",
    "max_args:\t",    "max_envs:\t",      "wasm_max_pages:\t",
};

static vfs_ctx_t info_vfs;
static char info_buf[1024];

static size_t _ReadWantedInfo(void) {
    int fd = VfsOpen(info_vfs, "/proc/wanted", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    memset(info_buf, 0, sizeof(info_buf));
    int n = VfsRead(info_vfs, fd, info_buf, sizeof(info_buf) - 1);
    VfsClose(info_vfs, fd);
    TEST_ASSERT_GREATER_THAN_INT(0, n);
    return (size_t)n;
}

TEST_SETUP(procfs_wanted_info) {
    info_vfs = VfsInit();
    ProcFs_Register(info_vfs, "wanted", WantedProcReadInfo, false);
}

TEST_TEAR_DOWN(procfs_wanted_info) { VfsDestroy(&info_vfs); }

TEST(procfs_wanted_info, ReportsEveryCeiling) {
    _ReadWantedInfo();
    for (size_t i = 0; i < sizeof(_kCeilingKeys) / sizeof(_kCeilingKeys[0]);
         i++) {
        TEST_ASSERT_NOT_NULL_MESSAGE(strstr(info_buf, _kCeilingKeys[i]),
                                     _kCeilingKeys[i]);
    }
}

/* The values are what the build configured, not a copy that can drift: a
 * supervisor sizes its own bounds from them. */
TEST(procfs_wanted_info, CeilingValuesAreTheConfiguredOnes) {
    char expect[64];
    _ReadWantedInfo();

    snprintf(expect, sizeof(expect), "max_layers:\t%d\n", TARFS_MAX_LAYERS);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
    snprintf(expect, sizeof(expect), "max_args:\t%d\n", WAPP_MAX_ARGS);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
    snprintf(expect, sizeof(expect), "max_envs:\t%d\n", WAPP_MAX_ENVS);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
    snprintf(expect, sizeof(expect), "max_wapps:\t%d\n",
             CONFIG_WANTED_MAX_WAPPS);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
#ifdef CONFIG_WANTED_VFS_WBUS
    snprintf(expect, sizeof(expect), "wbus_payload:\t%d\n",
             CONFIG_WANTED_WBUS_PAYLOAD_MAX);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
#endif
}

TEST(procfs_wanted_info, ReportsHowManyImagesTheRegistryHolds) {
    char expect[32];
    _ReadWantedInfo();

    snprintf(expect, sizeof(expect), "reg_slots:\t%d\n", REGISTRY_MAX_ENTRIES);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
}

/* The layer ceiling is a build knob, and the reported value has to follow it
 * rather than a constant that was right when it was written. */
TEST(procfs_wanted_info, LayerCeilingFollowsTheBuildKnob) {
    TEST_ASSERT_EQUAL_INT(CONFIG_WANTED_MAX_LAYERS, TARFS_MAX_LAYERS);
}

/* Identity comes first: a reader that cannot tell which engine it is talking
 * to cannot judge any of the numbers below it. */
TEST(procfs_wanted_info, ReportsIdentityAndAbi) {
    _ReadWantedInfo();
    TEST_ASSERT_NOT_NULL(strstr(info_buf, "platform:\t"));
    TEST_ASSERT_NOT_NULL(strstr(info_buf, "version:\t"));
    TEST_ASSERT_NOT_NULL(strstr(info_buf, "supervisor_abi:\t"));
}

/* The unit's hardware identity, reported verbatim: a caller may derive a
 * secret from it, so a value that drifts from the platform's is not usable. */
TEST(procfs_wanted_info, ReportsThePlatformSerial) {
    char serial[PLATFORM_SERIAL_MAX_LEN + 1];
    char expect[PLATFORM_SERIAL_MAX_LEN + 16];

    TEST_ASSERT_GREATER_THAN_INT(0,
                                 PlatformSerialNumber(serial, sizeof(serial)));
    _ReadWantedInfo();
    snprintf(expect, sizeof(expect), "serial:\t%s\n", serial);
    TEST_ASSERT_NOT_NULL(strstr(info_buf, expect));
}

/* Runtime state is not identity, and this node reports identity and the
 * compile-time ceilings only. */
TEST(procfs_wanted_info, CarriesNoUptime) {
    _ReadWantedInfo();
    TEST_ASSERT_NULL(strstr(info_buf, "uptime"));
}

/* A platform with no source reports absence, never a fabricated value, and
 * never a blank a reader could mistake for one. */
TEST(procfs_wanted_info, SerialRejectsABufferItCannotFill) {
    char one[1];
    TEST_ASSERT_EQUAL_INT(-ENOSPC, PlatformSerialNumber(one, sizeof(one)));
    TEST_ASSERT_EQUAL_INT(-EINVAL, PlatformSerialNumber(NULL, 64));
}

/* A build that names no firmware reports no firmware lines. */
TEST(procfs_wanted_info, UnnamedFirmwareHasNoLines) {
    _ReadWantedInfo();
    TEST_ASSERT_NULL(strstr(info_buf, "firmware_"));
}

TEST(procfs_wanted_info, NamedFirmwareHasBothLines) {
    char buf[128] = "";
    int w = WantedProcAppendFirmware(buf, sizeof(buf), 0, "tender",
                                     "0.1.0.dev.g44a4b55");
    TEST_ASSERT_EQUAL_STRING(
        "firmware_board:\ttender\nfirmware_variant:\t0.1.0.dev.g44a4b55\n",
        buf);
    TEST_ASSERT_EQUAL_INT((int)strlen(buf), w);
}

TEST(procfs_wanted_info, EmptyFirmwareFieldHasNoLine) {
    char buf[128] = "";
    int w = WantedProcAppendFirmware(buf, sizeof(buf), 0, "tender", "");
    TEST_ASSERT_EQUAL_STRING("firmware_board:\ttender\n", buf);
    TEST_ASSERT_EQUAL_INT((int)strlen(buf), w);
    TEST_ASSERT_EQUAL_INT(
        5, WantedProcAppendFirmware(buf, sizeof(buf), 5, NULL, NULL));
}

/* A line that does not fit is not counted, and nothing passes the end. */
TEST(procfs_wanted_info, FirmwareLineThatDoesNotFitIsNotCounted) {
    char buf[24];
    memset(buf, 0x7f, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(
        0, WantedProcAppendFirmware(buf, 20, 0, "tender", "0.1.0"));
    TEST_ASSERT_EQUAL_HEX8(0x7f, (unsigned char)buf[20]);
}

/* A short buffer truncates; it must not run past the caller's end. */
TEST(procfs_wanted_info, ShortReadDoesNotOverrun) {
    char small[32];
    memset(small, 0x7f, sizeof(small));
    int n = WantedProcReadInfo(info_vfs, small, 16);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, n);
    TEST_ASSERT_LESS_OR_EQUAL_INT(16, n);
    TEST_ASSERT_EQUAL_HEX8(0x7f, (unsigned char)small[16]);
}

TEST_GROUP_RUNNER(procfs_wanted_info) {
    RUN_TEST_CASE(procfs_wanted_info, ReportsEveryCeiling);
    RUN_TEST_CASE(procfs_wanted_info, CeilingValuesAreTheConfiguredOnes);
    RUN_TEST_CASE(procfs_wanted_info, ReportsHowManyImagesTheRegistryHolds);
    RUN_TEST_CASE(procfs_wanted_info, LayerCeilingFollowsTheBuildKnob);
    RUN_TEST_CASE(procfs_wanted_info, ReportsIdentityAndAbi);
    RUN_TEST_CASE(procfs_wanted_info, ReportsThePlatformSerial);
    RUN_TEST_CASE(procfs_wanted_info, CarriesNoUptime);
    RUN_TEST_CASE(procfs_wanted_info, SerialRejectsABufferItCannotFill);
    RUN_TEST_CASE(procfs_wanted_info, UnnamedFirmwareHasNoLines);
    RUN_TEST_CASE(procfs_wanted_info, NamedFirmwareHasBothLines);
    RUN_TEST_CASE(procfs_wanted_info, EmptyFirmwareFieldHasNoLine);
    RUN_TEST_CASE(procfs_wanted_info, FirmwareLineThatDoesNotFitIsNotCounted);
    RUN_TEST_CASE(procfs_wanted_info, ShortReadDoesNotOverrun);
}

/***************************************/
TEST_GROUP(procfs_uptime);
/***************************************/

static vfs_ctx_t uptime_vfs;

TEST_SETUP(procfs_uptime) {
    uptime_vfs = VfsInit();
    ProcFs_Register(uptime_vfs, "uptime", WantedProcReadUptime, false);
}

TEST_TEAR_DOWN(procfs_uptime) { VfsDestroy(&uptime_vfs); }

/* The counter captured log lines are stamped from, on its own node so a reader
 * polling it does not re-render the whole identity report to get one number. */
TEST(procfs_uptime, ReportsTheCounter) {
    char buf[64];
    int fd = VfsOpen(uptime_vfs, "/proc/uptime", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    memset(buf, 0, sizeof(buf));
    int n = VfsRead(uptime_vfs, fd, buf, sizeof(buf) - 1);
    VfsClose(uptime_vfs, fd);
    TEST_ASSERT_GREATER_THAN_INT(0, n);
    TEST_ASSERT_NOT_NULL(strstr(buf, "uptime_ms:\t"));
}

/* Any wapp may read it, the same way it may read /proc/wanted. */
TEST(procfs_uptime, IsUnprivileged) {
    VfsSetPrivileged(uptime_vfs, false);
    int fd = VfsOpen(uptime_vfs, "/proc/uptime", VFS_O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    VfsClose(uptime_vfs, fd);
}

/* A short buffer truncates; it must not run past the caller's end. */
TEST(procfs_uptime, ShortReadDoesNotOverrun) {
    char small[32];
    memset(small, 0x7f, sizeof(small));
    int n = WantedProcReadUptime(uptime_vfs, small, 8);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, n);
    TEST_ASSERT_LESS_OR_EQUAL_INT(8, n);
    TEST_ASSERT_EQUAL_HEX8(0x7f, (unsigned char)small[8]);
}

TEST_GROUP_RUNNER(procfs_uptime) {
    RUN_TEST_CASE(procfs_uptime, ReportsTheCounter);
    RUN_TEST_CASE(procfs_uptime, IsUnprivileged);
    RUN_TEST_CASE(procfs_uptime, ShortReadDoesNotOverrun);
}
