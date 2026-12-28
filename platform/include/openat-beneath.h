/* SPDX-License-Identifier: Apache-2.0 */

/* Linux only: openat() confined to the subtree under `dirfd`. */

#ifndef PLATFORM_OPENAT_BENEATH_H
#define PLATFORM_OPENAT_BENEATH_H

#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* glibc hides O_PATH behind _GNU_SOURCE. It opens a directory for *at() calls
 * without needing read permission on it. */
#ifdef O_PATH
#define OPEN_PATH_ONLY O_PATH
#else
#define OPEN_PATH_ONLY 010000000
#endif

#define OPEN_BENEATH_TRIES 1000

/* No plain-openat fallback: a kernel lacking openat2() fails the open loudly,
 * as a sandbox that cannot be enforced must deny. */
static inline int openAtBeneath(int dirfd, const char *path, int flags,
                                int mode) {
    struct open_how how;
    memset(&how, 0, sizeof(how));
    how.flags = (uint64_t)(unsigned int)flags;
    how.mode = (flags & O_CREAT) ? (uint64_t)(unsigned int)mode : 0;
    how.resolve = RESOLVE_BENEATH;

    /* EAGAIN: a rename or a mount on the host raced a ".." in the path. */
    int fd;
    int tries = OPEN_BENEATH_TRIES;
    do {
        fd = (int)syscall(SYS_openat2, dirfd, path, &how, sizeof(how));
    } while (fd < 0 && errno == EAGAIN && --tries > 0);
    return fd;
}

#endif /* PLATFORM_OPENAT_BENEATH_H */
