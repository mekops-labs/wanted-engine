/* SPDX-License-Identifier: Apache-2.0 */

/* The real POSIX filesystem primitives on a scratch directory. The suite links
 * the dummy platform, so fs.c is compiled in under other symbol names. */

#define PlatformOpenStateDir RealOpenStateDir
#define PlatformFsRename RealFsRename
#define PlatformFsMkdir RealFsMkdir
#define PlatformFsRmdir RealFsRmdir
#define PlatformFsUnlink RealFsUnlink
#define PlatformStorageStats RealStorageStats
#define PlatformReadSmallFile RealReadSmallFile
#include "../platform/posix/fs.c"

#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>

#include "unity_fixture.h"

#include <vfs-posix.h>

#define SCRATCH_TEMPLATE "/tmp/wanted-fs-XXXXXX"

/* base/{in/{file,sub/},out/victim}; `in` is the mount. */
TEST_GROUP(posix_fs);

static char base[sizeof(SCRATCH_TEMPLATE)];
static int baseFd;
static int inFd;

static void touch(int dir, const char *path) {
    int fd = openat(dir, path, O_WRONLY | O_CREAT, 0644);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
}

static bool exists(int dir, const char *path) {
    struct stat st;
    return fstatat(dir, path, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

TEST_SETUP(posix_fs) {
    memcpy(base, SCRATCH_TEMPLATE, sizeof(base));
    TEST_ASSERT_NOT_NULL(mkdtemp(base));
    baseFd = open(base, O_RDONLY | O_DIRECTORY);
    TEST_ASSERT_TRUE(baseFd >= 0);
    TEST_ASSERT_EQUAL_INT(0, mkdirat(baseFd, "in", 0755));
    TEST_ASSERT_EQUAL_INT(0, mkdirat(baseFd, "in/sub", 0755));
    TEST_ASSERT_EQUAL_INT(0, mkdirat(baseFd, "out", 0755));
    TEST_ASSERT_EQUAL_INT(0, mkdirat(baseFd, "out/empty", 0755));
    touch(baseFd, "in/file");
    touch(baseFd, "out/victim");
    TEST_ASSERT_EQUAL_INT(0, symlinkat("../out", baseFd, "in/link"));
    inFd = openat(baseFd, "in", O_RDONLY | O_DIRECTORY);
    TEST_ASSERT_TRUE(inFd >= 0);
}

TEST_TEAR_DOWN(posix_fs) {
    static const char *const files[] = {"in/file",  "in/moved",   "in/sub/f",
                                        "in/link",  "out/victim", "out/file",
                                        "out/stray"};
    static const char *const dirs[] = {"in/sub/d", "in/sub",    "in/d", "in",
                                       "out/d",    "out/empty", "out"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        (void)unlinkat(baseFd, files[i], 0);
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
        (void)unlinkat(baseFd, dirs[i], AT_REMOVEDIR);
    close(inFd);
    close(baseFd);
    (void)rmdir(base);
}

TEST(posix_fs, PathStaysBeneath_CountsDepth) {
    TEST_ASSERT_TRUE(pathStaysBeneath("a"));
    TEST_ASSERT_TRUE(pathStaysBeneath("."));
    TEST_ASSERT_TRUE(pathStaysBeneath("a/.."));
    TEST_ASSERT_TRUE(pathStaysBeneath("a//b/../../c"));
    TEST_ASSERT_TRUE(pathStaysBeneath("..a/...")); /* names, not parents */
    TEST_ASSERT_FALSE(pathStaysBeneath(".."));
    TEST_ASSERT_FALSE(pathStaysBeneath("../in/file"));
    TEST_ASSERT_FALSE(pathStaysBeneath("./.."));
    TEST_ASSERT_FALSE(pathStaysBeneath("a/../../b"));
    TEST_ASSERT_FALSE(pathStaysBeneath("a/..//..//a"));
    TEST_ASSERT_FALSE(pathStaysBeneath("/etc"));
}

TEST(posix_fs, Unlink_RefusesEscape) {
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsUnlink(inFd, "../out/victim"));
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsUnlink(inFd, "sub/../../out/victim"));
    TEST_ASSERT_TRUE(exists(baseFd, "out/victim"));
}

TEST(posix_fs, Mkdir_RefusesEscape) {
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsMkdir(inFd, "../out/d"));
    TEST_ASSERT_FALSE(exists(baseFd, "out/d"));
}

TEST(posix_fs, Rmdir_RefusesEscape) {
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsRmdir(inFd, "../out/empty"));
    TEST_ASSERT_TRUE(exists(baseFd, "out/empty"));
}

TEST(posix_fs, Rename_RefusesEscapeOnEitherSide) {
    TEST_ASSERT_EQUAL_INT(-EXDEV,
                          RealFsRename(inFd, "file", inFd, "../out/file"));
    TEST_ASSERT_EQUAL_INT(-EXDEV,
                          RealFsRename(inFd, "../out/victim", inFd, "moved"));
    TEST_ASSERT_TRUE(exists(baseFd, "in/file"));
    TEST_ASSERT_TRUE(exists(baseFd, "out/victim"));
}

#ifdef __linux__
TEST(posix_fs, SymlinkedParent_RefusesEscape) {
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsUnlink(inFd, "link/victim"));
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsMkdir(inFd, "link/d"));
    TEST_ASSERT_EQUAL_INT(-EXDEV, RealFsRmdir(inFd, "link/empty"));
    TEST_ASSERT_EQUAL_INT(-EXDEV,
                          RealFsRename(inFd, "file", inFd, "link/file"));
    TEST_ASSERT_TRUE(exists(baseFd, "out/victim"));
    TEST_ASSERT_TRUE(exists(baseFd, "in/file"));
    /* The link itself is inside the mount. */
    TEST_ASSERT_EQUAL_INT(0, RealFsUnlink(inFd, "link"));
    TEST_ASSERT_TRUE(exists(baseFd, "out/victim"));
}
#endif

/* Changing a directory needs write and search permission, not read. */
TEST(posix_fs, UnreadableParent_StillWorks) {
    TEST_ASSERT_EQUAL_INT(0, fchmodat(baseFd, "in/sub", 0300, 0));
    int made = RealFsMkdir(inFd, "sub/d");
    int removed = RealFsRmdir(inFd, "sub/d");
    int moved = RealFsRename(inFd, "file", inFd, "sub/f");
    int unlinked = RealFsUnlink(inFd, "sub/f");
    TEST_ASSERT_EQUAL_INT(0, fchmodat(baseFd, "in/sub", 0755, 0));
    TEST_ASSERT_EQUAL_INT(0, made);
    TEST_ASSERT_EQUAL_INT(0, removed);
    TEST_ASSERT_EQUAL_INT(0, moved);
    TEST_ASSERT_EQUAL_INT(0, unlinked);
}

/* A rename anywhere on the host while a path goes through "..". */
TEST(posix_fs, ParentPath_WorksWhileFilesAreRenamed) {
    enum { RUNS = 20000 };
    int failed = 0;
    pid_t pid = fork();

    TEST_ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        for (;;) {
            (void)renameat(baseFd, "out/victim", baseFd, "out/stray");
            (void)renameat(baseFd, "out/stray", baseFd, "out/victim");
        }
    }
    for (int i = 0; i < RUNS && failed == 0; i++) {
        failed = RealFsMkdir(inFd, "sub/../d");
        if (failed == 0)
            failed = RealFsRmdir(inFd, "sub/../d");
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, NULL, 0);
    TEST_ASSERT_EQUAL_INT(0, failed);
}

TEST(posix_fs, PathsInside_StillWork) {
    TEST_ASSERT_EQUAL_INT(0, RealFsMkdir(inFd, "sub/d/"));
    TEST_ASSERT_EQUAL_INT(0, RealFsRmdir(inFd, "sub/d/"));
    TEST_ASSERT_EQUAL_INT(0, RealFsMkdir(inFd, "sub/../d"));
    TEST_ASSERT_TRUE(exists(baseFd, "in/d"));
    TEST_ASSERT_EQUAL_INT(0, RealFsRmdir(inFd, "d"));
    TEST_ASSERT_EQUAL_INT(0, RealFsRename(inFd, "file", inFd, "sub/f"));
    TEST_ASSERT_EQUAL_INT(0, RealFsRename(inFd, "sub/f", inFd, "moved"));
    TEST_ASSERT_EQUAL_INT(0, RealFsUnlink(inFd, "./moved"));
    TEST_ASSERT_EQUAL_INT(-ENOENT, RealFsUnlink(inFd, "sub/none"));
    TEST_ASSERT_EQUAL_INT(-ENOENT, RealFsUnlink(inFd, ""));
}

TEST_GROUP_RUNNER(posix_fs) {
    RUN_TEST_CASE(posix_fs, PathStaysBeneath_CountsDepth);
    RUN_TEST_CASE(posix_fs, Unlink_RefusesEscape);
    RUN_TEST_CASE(posix_fs, Mkdir_RefusesEscape);
    RUN_TEST_CASE(posix_fs, Rmdir_RefusesEscape);
    RUN_TEST_CASE(posix_fs, Rename_RefusesEscapeOnEitherSide);
#ifdef __linux__
    RUN_TEST_CASE(posix_fs, SymlinkedParent_RefusesEscape);
#endif
    RUN_TEST_CASE(posix_fs, UnreadableParent_StillWorks);
    RUN_TEST_CASE(posix_fs, ParentPath_WorksWhileFilesAreRenamed);
    RUN_TEST_CASE(posix_fs, PathsInside_StillWork);
}
