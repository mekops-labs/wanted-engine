/* SPDX-License-Identifier: Apache-2.0 */

/* Shared POSIX filesystem primitives: preopen state dirs and the openat-class
 * rename/mkdir used by the VFS. renameat/mkdirat are unconditional on NuttX; on
 * a host/glibc build they need the feature-test macros below. */

#ifndef __NuttX__
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __linux__
#include <openat-beneath.h>
#endif
#include <platform-config.h>
#include <platform.h>
#include <vfs-posix.h>

/* mkdir -p: walk the path, creating each missing component. Existing
 * components are tolerated (EEXIST → OK); any other mkdir failure aborts. */
static int mkdir_p(const char *path, mode_t mode) {
    if (!path || !*path)
        return -EINVAL;
    char buf[1024];
    size_t plen = strlen(path);
    if (plen >= sizeof(buf))
        return -ENAMETOOLONG;
    memcpy(buf, path, plen + 1);
    for (size_t i = 1; i < plen; i++) {
        if (buf[i] != '/')
            continue;
        buf[i] = '\0';
        if (mkdir(buf, mode) != 0 && errno != EEXIST)
            return -errno;
        buf[i] = '/';
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST)
        return -errno;
    return 0;
}

int PlatformOpenStateDir(const char *path, bool readonly) {
    if (!path || !*path)
        return -EINVAL;
    if (!readonly) {
        int rc = mkdir_p(path, 0700);
        if (rc < 0)
            return rc;
    }
    /* The directory fd carries no write intent; per-file write capability is
     * granted (or, for a read-only mount, denied) by the VFS platform driver.
     */
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return -errno;
    return fd;
}

/* Splits `path` for an *at() call that cannot leave `fd`. Returns the fd to use
 * with `*leaf`, for closeParent() to release, or -errno. */
static int openParent(int fd, const char *path, const char **leaf) {
    if (!pathStaysBeneath(path))
        return -EXDEV;
    *leaf = path;
#ifdef __linux__
    /* A symlinked parent can still lead out, so the kernel resolves it. */
    size_t end = strlen(path);
    while (end > 0 && path[end - 1] == '/')
        end--;
    while (end > 0 && path[end - 1] != '/')
        end--;
    if (end == 0)
        return fd;
    char parent[CONFIG_WANTED_MAX_PATH_LEN];
    if (end >= sizeof(parent))
        return -ENAMETOOLONG;
    memcpy(parent, path, end);
    parent[end] = '\0';
    *leaf = path + end;
    int dir =
        openAtBeneath(fd, parent, OPEN_PATH_ONLY | O_DIRECTORY | O_CLOEXEC, 0);
    return dir < 0 ? -errno : dir;
#else
    return fd;
#endif
}

static void closeParent(int fd, int dir) {
    if (dir >= 0 && dir != fd)
        close(dir);
}

int PlatformFsRename(int old_fd, const char *old_path, int new_fd,
                     const char *new_path) {
    if (!old_path || !new_path)
        return -EINVAL;
    const char *oldLeaf;
    const char *newLeaf;
    int oldDir = openParent(old_fd, old_path, &oldLeaf);
    if (oldDir < 0)
        return oldDir;
    int newDir = openParent(new_fd, new_path, &newLeaf);
    int rc = newDir;
    if (newDir >= 0)
        rc = renameat(oldDir, oldLeaf, newDir, newLeaf) < 0 ? -errno : 0;
    closeParent(new_fd, newDir);
    closeParent(old_fd, oldDir);
    return rc;
}

int PlatformFsMkdir(int fd, const char *path) {
    if (!path)
        return -EINVAL;
    const char *leaf;
    int dir = openParent(fd, path, &leaf);
    if (dir < 0)
        return dir;
    int rc = mkdirat(dir, leaf, 0755) < 0 ? -errno : 0;
    closeParent(fd, dir);
    return rc;
}

static int removeAt(int fd, const char *path, int flags) {
    if (!path)
        return -EINVAL;
    const char *leaf;
    int dir = openParent(fd, path, &leaf);
    if (dir < 0)
        return dir;
    int rc = unlinkat(dir, leaf, flags) < 0 ? -errno : 0;
    closeParent(fd, dir);
    return rc;
}

int PlatformFsRmdir(int fd, const char *path) {
    return removeAt(fd, path, AT_REMOVEDIR);
}

int PlatformFsUnlink(int fd, const char *path) { return removeAt(fd, path, 0); }

void PlatformStorageStats(size_t *free_b, size_t *total_b) {
    if (free_b)
        *free_b = 0;
    if (total_b)
        *total_b = 0;

    struct statvfs st;
    if (statvfs(REGISTRY_ROOT, &st) != 0)
        return;

    /* f_bavail, not f_bfree: reserved blocks are not usable by a wapp. */
    if (free_b)
        *free_b = (size_t)st.f_bavail * (size_t)st.f_frsize;
    if (total_b)
        *total_b = (size_t)st.f_blocks * (size_t)st.f_frsize;
}

/* Read a whole small file. Sized by the caller's buffer rather than by stat,
 * so a file that grows between the two cannot overrun it. */
int PlatformReadSmallFile(const char *path, char *buf, size_t bufLen) {
    if (path == NULL || buf == NULL || bufLen < 2)
        return -EINVAL;

    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return (errno == ENOENT) ? -ENOENT : -EIO;

    size_t n = fread(buf, 1, bufLen - 1, f);
    int err = ferror(f);
    /* A full buffer with bytes still unread means the file does not fit; the
     * caller must not act on a truncated document. */
    int over = (n == bufLen - 1) && (fgetc(f) != EOF);
    fclose(f);

    if (err)
        return -EIO;
    if (over)
        return -ENOSPC;

    buf[n] = '\0';
    return (int)n;
}
