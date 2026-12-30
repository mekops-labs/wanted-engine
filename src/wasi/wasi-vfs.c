/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include <wasm_export.h>

/* wanted includes */
#include <platform.h>
#include <vfs-drivers.h>
#include <vfs.h>
#include <wanted_malloc.h>
#include <wasi.h>

#include "wasi-internal.h"
#include "wasi_types.h"
#include <wapp-burst.h>

#include <debug_trace.h>

typedef struct wasi_iovec_t {
    uint32_t buf; /* wasm linear-memory offset */
    uint32_t buf_len;
} wasi_iovec_t;

#define CASE_RET(e1, e2)                                                       \
    case e1:                                                                   \
        return e2;                                                             \
        break

__wasi_errno_t WasiErrno(int errnum) {
    switch (-errnum) {
        CASE_RET(EPERM, __WASI_ERRNO_PERM);
        CASE_RET(ENOENT, __WASI_ERRNO_NOENT);
        CASE_RET(ESRCH, __WASI_ERRNO_SRCH);
        CASE_RET(EINTR, __WASI_ERRNO_INTR);
        CASE_RET(EIO, __WASI_ERRNO_IO);
        CASE_RET(ENXIO, __WASI_ERRNO_NXIO);
        CASE_RET(E2BIG, __WASI_ERRNO_2BIG);
        CASE_RET(ENOEXEC, __WASI_ERRNO_NOEXEC);
        CASE_RET(EBADF, __WASI_ERRNO_BADF);
        CASE_RET(ECHILD, __WASI_ERRNO_CHILD);
        CASE_RET(EAGAIN, __WASI_ERRNO_AGAIN);
        CASE_RET(ENOMEM, __WASI_ERRNO_NOMEM);
        CASE_RET(EACCES, __WASI_ERRNO_ACCES);
        CASE_RET(EFAULT, __WASI_ERRNO_FAULT);
        CASE_RET(EBUSY, __WASI_ERRNO_BUSY);
        CASE_RET(EEXIST, __WASI_ERRNO_EXIST);
        CASE_RET(EXDEV, __WASI_ERRNO_XDEV);
        CASE_RET(ENODEV, __WASI_ERRNO_NODEV);
        CASE_RET(ENOTDIR, __WASI_ERRNO_NOTDIR);
        CASE_RET(EISDIR, __WASI_ERRNO_ISDIR);
        CASE_RET(EINVAL, __WASI_ERRNO_INVAL);
        CASE_RET(ENFILE, __WASI_ERRNO_NFILE);
        CASE_RET(EMFILE, __WASI_ERRNO_MFILE);
        CASE_RET(ENOTTY, __WASI_ERRNO_NOTTY);
        CASE_RET(ETXTBSY, __WASI_ERRNO_TXTBSY);
        CASE_RET(EFBIG, __WASI_ERRNO_FBIG);
        CASE_RET(ENOSPC, __WASI_ERRNO_NOSPC);
        CASE_RET(ENOSYS, __WASI_ERRNO_NOSYS);
        CASE_RET(ESPIPE, __WASI_ERRNO_SPIPE);
        CASE_RET(EROFS, __WASI_ERRNO_ROFS);
        CASE_RET(EMLINK, __WASI_ERRNO_MLINK);
        CASE_RET(EPIPE, __WASI_ERRNO_PIPE);
        CASE_RET(EDOM, __WASI_ERRNO_DOM);
        CASE_RET(ERANGE, __WASI_ERRNO_RANGE);
        CASE_RET(ENAMETOOLONG, __WASI_ERRNO_NAMETOOLONG);
        CASE_RET(EDESTADDRREQ, __WASI_ERRNO_DESTADDRREQ);
        CASE_RET(ECONNREFUSED, __WASI_ERRNO_CONNREFUSED);
        CASE_RET(ECONNABORTED, __WASI_ERRNO_CONNABORTED);
        CASE_RET(ECONNRESET, __WASI_ERRNO_CONNRESET);
        CASE_RET(EISCONN, __WASI_ERRNO_ISCONN);
        CASE_RET(EMSGSIZE, __WASI_ERRNO_MSGSIZE);
        CASE_RET(ENOTCONN, __WASI_ERRNO_NOTCONN);
        CASE_RET(ETIMEDOUT, __WASI_ERRNO_TIMEDOUT);
        /* Filesystem errnos a wapp's libc must see as themselves, so a
         * caller can tell ENOTEMPTY, ELOOP, EOVERFLOW and ENOLCK apart
         * from every other failure. */
        CASE_RET(ENOTEMPTY, __WASI_ERRNO_NOTEMPTY);
        CASE_RET(ELOOP, __WASI_ERRNO_LOOP);
        CASE_RET(EOVERFLOW, __WASI_ERRNO_OVERFLOW);
        CASE_RET(ENOLCK, __WASI_ERRNO_NOLCK);
        CASE_RET(ENOTSUP, __WASI_ERRNO_NOTSUP);
        CASE_RET(EBADMSG, __WASI_ERRNO_BADMSG);
    default:
        break;
    }
    return __WASI_ERRNO_INVAL;
}

/* Validate a wasm offset+length and convert to a native pointer.
 * Returns NULL for off==0 (NULL-equivalent guard) or any invalid range. */
static inline void *vaddr(wasm_exec_env_t e, uint32_t off, uint32_t len) {
    if (off == 0)
        return NULL;
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(e);
    if (!wasm_runtime_validate_app_addr(inst, (uint64_t)off, (uint64_t)len))
        return NULL;
    return wasm_runtime_addr_app_to_native(inst, (uint64_t)off);
}

/* A call that needs the context starts here, with no lock held. The clock,
 * random and yield calls do not, so each of them pauses by itself. */
static inline wasi_ctx_t *get_ctx(wasm_exec_env_t e) {
    (void)WappBurstPause();
    return (wasi_ctx_t *)wasm_runtime_get_user_data(e);
}

/*
 * WASI API implementation
 */

static int32_t wasi_args_get(wasm_exec_env_t exec_env, int32_t argv_app,
                             int32_t argv_buf_app) {
    const wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    uint32_t *argv =
        (uint32_t *)vaddr(exec_env, argv_app, ctx->argc * sizeof(uint32_t));
    if (!argv && ctx->argc > 0)
        return __WASI_ERRNO_FAULT;

    const char *argv_buf = (char *)vaddr(exec_env, argv_buf_app, 1);
    /* argv_buf may legitimately be writable with size we don't yet know — full
     * boundary checking happens per-character below via validate_app_addr. */
    if (!argv_buf && ctx->argc > 0)
        return __WASI_ERRNO_FAULT;

    uint32_t buf_off = (uint32_t)argv_buf_app;
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(exec_env);
    for (uint32_t i = 0; i < ctx->argc; ++i) {
        size_t len = strlen(ctx->argv[i]);
        if (!wasm_runtime_validate_app_addr(inst, buf_off, len + 1))
            return __WASI_ERRNO_FAULT;
        char *dst = wasm_runtime_addr_app_to_native(inst, buf_off);
        argv[i] = buf_off;
        memcpy(dst, ctx->argv[i], len);
        dst[len] = '\0';
        buf_off += (uint32_t)(len + 1);
    }
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_args_sizes_get(wasm_exec_env_t exec_env, int32_t argc_app,
                                   int32_t argv_buf_size_app) {
    const wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    __wasi_size_t *argc = vaddr(exec_env, argc_app, sizeof(__wasi_size_t));
    __wasi_size_t *argv_buf_size =
        vaddr(exec_env, argv_buf_size_app, sizeof(__wasi_size_t));
    if (!argc || !argv_buf_size)
        return __WASI_ERRNO_FAULT;

    __wasi_size_t buf_len = 0;
    for (uint32_t i = 0; i < ctx->argc; ++i)
        buf_len += (__wasi_size_t)(strlen(ctx->argv[i]) + 1);

    *argc = ctx->argc;
    *argv_buf_size = buf_len;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_environ_get(wasm_exec_env_t exec_env, int32_t env_app,
                                int32_t env_buf_app) {
    const wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    uint32_t *env =
        (uint32_t *)vaddr(exec_env, env_app, ctx->envc * sizeof(uint32_t));
    if (!env && ctx->envc > 0)
        return __WASI_ERRNO_FAULT;

    const char *env_buf = (char *)vaddr(exec_env, env_buf_app, 1);
    /* env_buf size is unknown here; each entry is bounds-checked per-character
     * below via validate_app_addr (same pattern as wasi_args_get). */
    if (!env_buf && ctx->envc > 0)
        return __WASI_ERRNO_FAULT;

    uint32_t buf_off = (uint32_t)env_buf_app;
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(exec_env);
    for (uint32_t i = 0; i < ctx->envc; ++i) {
        size_t len = strlen(ctx->envp[i]);
        if (!wasm_runtime_validate_app_addr(inst, buf_off, len + 1))
            return __WASI_ERRNO_FAULT;
        char *dst = wasm_runtime_addr_app_to_native(inst, buf_off);
        env[i] = buf_off;
        memcpy(dst, ctx->envp[i], len);
        dst[len] = '\0';
        buf_off += (uint32_t)(len + 1);
    }
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_environ_sizes_get(wasm_exec_env_t exec_env,
                                      int32_t env_count_app,
                                      int32_t env_buf_size_app) {
    const wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    __wasi_size_t *env_count =
        vaddr(exec_env, env_count_app, sizeof(__wasi_size_t));
    __wasi_size_t *env_buf_size =
        vaddr(exec_env, env_buf_size_app, sizeof(__wasi_size_t));
    if (!env_count || !env_buf_size)
        return __WASI_ERRNO_FAULT;

    __wasi_size_t buf_len = 0;
    for (uint32_t i = 0; i < ctx->envc; ++i)
        buf_len += (__wasi_size_t)(strlen(ctx->envp[i]) + 1);

    *env_count = ctx->envc;
    *env_buf_size = buf_len;
    return __WASI_ERRNO_SUCCESS;
}

/* Lazily resolve preopens[fd] to a real VFS fd. The 4 standard entries start
 * with fd=-1, and the first prestat_get on the root preopen triggers a
 * VfsOpen("/"). Engine-injected preopens bind eagerly and skip this. */
static wasi_preopen_t *resolve_preopen(wasi_ctx_t *ctx, int fd) {
    for (uint8_t i = 0; i < ctx->preopens_cnt; i++) {
        wasi_preopen_t *p = &ctx->preopens[i];
        if (p->fd == fd) {
            DEBUG_TRACE("resolve_preopen(%d) -> i=%u path=%s (concrete)", fd, i,
                        p->path);
            return p;
        }
        if (p->fd == -1) {
            /* Lazy entry — bind now. */
            int host_fd =
                VfsOpen(ctx->vfsCtx, p->path, VFS_O_RDONLY | VFS_O_DIRECTORY);
            DEBUG_TRACE("resolve_preopen(%d): lazy-bind i=%u path=%s -> "
                        "host_fd=%d",
                        fd, i, p->path, host_fd);
            if (host_fd < 0)
                continue;
            p->fd = host_fd;
            if (p->fd == fd)
                return p;
        }
    }
    DEBUG_TRACE("resolve_preopen(%d) -> NULL (cnt=%u)", fd, ctx->preopens_cnt);
    return NULL;
}

void WasiCtxBindRoot(wasi_ctx_t *ctx) {
    for (uint8_t i = 0; i < ctx->preopens_cnt; i++) {
        wasi_preopen_t *p = &ctx->preopens[i];
        if (p->fd != -1)
            continue;
        int host_fd =
            VfsOpen(ctx->vfsCtx, p->path, VFS_O_RDONLY | VFS_O_DIRECTORY);
        if (host_fd >= 0)
            p->fd = host_fd;
        return;
    }
}

const wasi_preopen_t *WasiCtxFindPreopen(const wasi_ctx_t *ctx, int fd) {
    for (uint8_t i = 0; i < ctx->preopens_cnt; i++) {
        if (ctx->preopens[i].fd == fd)
            return &ctx->preopens[i];
    }
    return NULL;
}

bool WasiRightsWithin(uint64_t inheriting, uint64_t requested) {
    return (requested & ~inheriting) == 0;
}

static int32_t wasi_fd_prestat_dir_name(wasm_exec_env_t exec_env, int32_t fd,
                                        int32_t path_app, int32_t path_len) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    const wasi_preopen_t *p = resolve_preopen(ctx, fd);
    if (!p)
        return __WASI_ERRNO_BADF;

    char *path = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!path)
        return __WASI_ERRNO_FAULT;

    size_t slen = strlen(p->path) + 1;
    memcpy(path, p->path, slen < (size_t)path_len ? slen : (size_t)path_len);
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_prestat_get(wasm_exec_env_t exec_env, int32_t fd,
                                   int32_t buf_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    /* stdin/stdout/stderr live as STREAM slots at fds 0–2 and are not preopens
     * from the wapp's perspective — Zig iterates from fd=3. Reject explicitly
     * so a buggy iterator doesn't get a misleading SUCCESS. */
    if (fd < 3)
        return __WASI_ERRNO_BADF;

    const wasi_preopen_t *p = resolve_preopen(ctx, fd);
    if (!p)
        return __WASI_ERRNO_BADF;

    uint8_t *buf = vaddr(exec_env, buf_app, 8);
    if (!buf)
        return __WASI_ERRNO_FAULT;

    *(uint32_t *)(buf + 0) = __WASI_PREOPENTYPE_DIR;
    *(uint32_t *)(buf + 4) = (uint32_t)(strlen(p->path) + 1);
    return __WASI_ERRNO_SUCCESS;
}

#define WASI_FDFLAGS_ALL                                                       \
    (__WASI_FDFLAGS_APPEND | __WASI_FDFLAGS_DSYNC | __WASI_FDFLAGS_NONBLOCK |  \
     __WASI_FDFLAGS_RSYNC | __WASI_FDFLAGS_SYNC)

/* The VFS keeps RSYNC as SYNC, and SYNC includes the DSYNC bit. */
static __wasi_fdflags_t fdflagsFromVfs(int f) {
    __wasi_fdflags_t w = 0;
    if (f & VFS_O_APPEND)
        w |= __WASI_FDFLAGS_APPEND;
    if (f & VFS_O_NONBLOCK)
        w |= __WASI_FDFLAGS_NONBLOCK;
    if ((f & VFS_O_SYNC) == VFS_O_SYNC)
        w |= __WASI_FDFLAGS_SYNC;
    else if (f & VFS_O_DSYNC)
        w |= __WASI_FDFLAGS_DSYNC;
    return w;
}

static int vfsFromFdflags(uint32_t w) {
    return ((w & __WASI_FDFLAGS_APPEND) ? VFS_O_APPEND : 0) |
           ((w & __WASI_FDFLAGS_NONBLOCK) ? VFS_O_NONBLOCK : 0) |
           ((w & __WASI_FDFLAGS_DSYNC) ? VFS_O_DSYNC : 0) |
           ((w & (__WASI_FDFLAGS_RSYNC | __WASI_FDFLAGS_SYNC)) ? VFS_O_SYNC
                                                               : 0);
}

static int32_t wasi_fd_fdstat_get(wasm_exec_env_t exec_env, int32_t fd,
                                  int32_t fdstat_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    __wasi_fdstat_t *fdstat =
        vaddr(exec_env, fdstat_app, sizeof(__wasi_fdstat_t));
    if (!fdstat)
        return __WASI_ERRNO_FAULT;

    vfs_stat_t stat;
    int ret = VfsStat(ctx->vfsCtx, fd, &stat);
    if (ret < 0)
        return WasiErrno(ret);

    int flags = VfsFlags(ctx->vfsCtx, fd);
    if (flags < 0)
        return WasiErrno(flags);
    fdstat->fs_filetype = stat.filetype;
    fdstat->fs_flags = fdflagsFromVfs(flags);

    /* A preopen advertises its stored capability grant; any other fd (a file or
     * subdir opened beneath a preopen) reverts to the full grant. */
    const wasi_preopen_t *p = WasiCtxFindPreopen(ctx, fd);
    if (p) {
        fdstat->fs_rights_base = p->rights_base;
        fdstat->fs_rights_inheriting = p->rights_inheriting;
    } else {
        fdstat->fs_rights_base = WASI_RIGHTS_ALL;
        fdstat->fs_rights_inheriting = WASI_RIGHTS_ALL;
    }

    /* stdio streams cannot seek or tell. */
    if (fd <= 2) {
        fdstat->fs_rights_base &=
            ~(__WASI_RIGHTS_FD_SEEK | __WASI_RIGHTS_FD_TELL);
    }
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_fdstat_set_flags(wasm_exec_env_t exec_env, int32_t fd,
                                        int32_t flags) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    if ((uint32_t)flags & ~(uint32_t)WASI_FDFLAGS_ALL)
        return __WASI_ERRNO_INVAL;
    int ret = VfsSetFlags(ctx->vfsCtx, fd, vfsFromFdflags((uint32_t)flags));
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_tell(wasm_exec_env_t exec_env, int32_t fd,
                            int32_t offset_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    __wasi_filesize_t *offset =
        vaddr(exec_env, offset_app, sizeof(__wasi_filesize_t));
    if (!offset)
        return __WASI_ERRNO_FAULT;

    long pos;
    int ret = VfsTell(ctx->vfsCtx, fd, &pos);
    if (ret < 0)
        return WasiErrno(ret);
    *offset = (__wasi_filesize_t)pos;
    return __WASI_ERRNO_SUCCESS;
}

/* Console slots and preopens stay where the wapp's libc expects them. */
static int32_t wasi_fd_renumber(wasm_exec_env_t exec_env, int32_t from,
                                int32_t to) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    if (WasiCtxFindPreopen(ctx, from) || WasiCtxFindPreopen(ctx, to))
        return __WASI_ERRNO_NOTSUP;
    int ret = VfsRenumber(ctx->vfsCtx, from, to);
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_filestat_set_size(wasm_exec_env_t exec_env, int32_t fd,
                                         int64_t size) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    int ret = VfsTruncate(ctx->vfsCtx, fd, (uint64_t)size);
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

/* Grows the file to cover the range; the engine reserves no storage. */
static int32_t wasi_fd_allocate(wasm_exec_env_t exec_env, int32_t fd,
                                int64_t offset, int64_t len) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    uint64_t off = (uint64_t)offset;
    uint64_t n = (uint64_t)len;
    if (n == 0)
        return __WASI_ERRNO_INVAL;
    if (off > UINT64_MAX - n)
        return __WASI_ERRNO_FBIG;

    vfs_stat_t stat;
    int ret = VfsStat(ctx->vfsCtx, fd, &stat);
    if (ret < 0)
        return WasiErrno(ret);
    if (stat.filetype != VFS_FILETYPE_REGULAR_FILE)
        return __WASI_ERRNO_NODEV;
    if (off + n <= stat.size)
        return __WASI_ERRNO_SUCCESS;
    ret = VfsTruncate(ctx->vfsCtx, fd, off + n);
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

#define WASI_ADVICE_MAX 5 /* __WASI_ADVICE_NOREUSE */

/* Advice may be ignored, so a valid call succeeds having done nothing. */
static int32_t wasi_fd_advise(wasm_exec_env_t exec_env, int32_t fd,
                              int64_t offset, int64_t len, int32_t advice) {
    (void)offset;
    (void)len;
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    int flags = VfsFlags(ctx->vfsCtx, fd);
    if (flags < 0)
        return WasiErrno(flags);
    if (advice < 0 || advice > WASI_ADVICE_MAX)
        return __WASI_ERRNO_INVAL;
    return __WASI_ERRNO_SUCCESS;
}

/* The VFS has no links and no settable times, so these fail as a filesystem
 * without them does: EPERM. Rights narrowing and signals are not supported. */
static int32_t wasi_path_link(wasm_exec_env_t exec_env, int32_t old_fd,
                              int32_t old_flags, int32_t old_path_app,
                              int32_t old_path_len, int32_t new_fd,
                              int32_t new_path_app, int32_t new_path_len) {
    (void)exec_env;
    (void)old_fd;
    (void)old_flags;
    (void)old_path_app;
    (void)old_path_len;
    (void)new_fd;
    (void)new_path_app;
    (void)new_path_len;
    return __WASI_ERRNO_PERM;
}

static int32_t wasi_path_symlink(wasm_exec_env_t exec_env, int32_t old_path_app,
                                 int32_t old_path_len, int32_t fd,
                                 int32_t new_path_app, int32_t new_path_len) {
    (void)exec_env;
    (void)old_path_app;
    (void)old_path_len;
    (void)fd;
    (void)new_path_app;
    (void)new_path_len;
    return __WASI_ERRNO_PERM;
}

static int32_t wasi_fd_filestat_set_times(wasm_exec_env_t exec_env, int32_t fd,
                                          int64_t atim, int64_t mtim,
                                          int32_t fst_flags) {
    (void)exec_env;
    (void)fd;
    (void)atim;
    (void)mtim;
    (void)fst_flags;
    return __WASI_ERRNO_PERM;
}

static int32_t wasi_path_filestat_set_times(wasm_exec_env_t exec_env,
                                            int32_t fd, int32_t flags,
                                            int32_t path_app, int32_t path_len,
                                            int64_t atim, int64_t mtim,
                                            int32_t fst_flags) {
    (void)exec_env;
    (void)fd;
    (void)flags;
    (void)path_app;
    (void)path_len;
    (void)atim;
    (void)mtim;
    (void)fst_flags;
    return __WASI_ERRNO_PERM;
}

static int32_t wasi_fd_fdstat_set_rights(wasm_exec_env_t exec_env, int32_t fd,
                                         int64_t base, int64_t inheriting) {
    (void)exec_env;
    (void)fd;
    (void)base;
    (void)inheriting;
    return __WASI_ERRNO_NOTSUP;
}

static int32_t wasi_proc_raise(wasm_exec_env_t exec_env, int32_t sig) {
    (void)exec_env;
    (void)sig;
    return __WASI_ERRNO_NOTSUP;
}

static int32_t wasi_sched_yield(wasm_exec_env_t exec_env) {
    (void)exec_env;
    (void)WappBurstPause();
    int ret = PlatformYield();
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

/* The wasi_unstable ABI maps whence values 0/1/2 to CUR/END/SET. */
static int32_t wasi_unstable_fd_seek(wasm_exec_env_t exec_env, int32_t fd,
                                     int64_t offset, int32_t wasi_whence,
                                     int32_t result_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    __wasi_filesize_t *result =
        vaddr(exec_env, result_app, sizeof(__wasi_filesize_t));
    if (!result)
        return __WASI_ERRNO_FAULT;

    int whence;
    switch (wasi_whence) {
    case 0:
        whence = VFS_SEEK_CUR;
        break;
    case 1:
        whence = VFS_SEEK_END;
        break;
    case 2:
        whence = VFS_SEEK_SET;
        break;
    default:
        return __WASI_ERRNO_INVAL;
    }

    long pos;
    int ret = VfsSeek(ctx->vfsCtx, fd, offset, whence, &pos);
    if (ret < 0)
        return WasiErrno(ret);
    *result = (__wasi_filesize_t)pos;
    return __WASI_ERRNO_SUCCESS;
}

/* WASI snapshot_preview1 maps whence 0/1/2 to SET/CUR/END. */
static int32_t wasi_preview1_fd_seek(wasm_exec_env_t exec_env, int32_t fd,
                                     int64_t offset, int32_t wasi_whence,
                                     int32_t result_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    __wasi_filesize_t *result =
        vaddr(exec_env, result_app, sizeof(__wasi_filesize_t));
    if (!result)
        return __WASI_ERRNO_FAULT;

    int whence;
    switch (wasi_whence) {
    case 0:
        whence = VFS_SEEK_SET;
        break;
    case 1:
        whence = VFS_SEEK_CUR;
        break;
    case 2:
        whence = VFS_SEEK_END;
        break;
    default:
        return __WASI_ERRNO_INVAL;
    }

    long pos;
    int ret = VfsSeek(ctx->vfsCtx, fd, offset, whence, &pos);
    if (ret < 0)
        return WasiErrno(ret);
    *result = (__wasi_filesize_t)pos;
    return __WASI_ERRNO_SUCCESS;
}

static void write_filestat(uint8_t *buf, const vfs_stat_t *statbuf) {
    memset(buf, 0, 64);
    *(uint64_t *)(buf + 0) = statbuf->dev;
    *(uint64_t *)(buf + 8) = statbuf->ino;
    *(uint8_t *)(buf + 16) = statbuf->filetype;
    *(uint64_t *)(buf + 24) = statbuf->nlink;
    *(uint64_t *)(buf + 32) = statbuf->size;
    *(uint64_t *)(buf + 40) = statbuf->atim;
    *(uint64_t *)(buf + 48) = statbuf->mtim;
    *(uint64_t *)(buf + 56) = statbuf->ctim;
}

static int32_t wasi_fd_filestat_get(wasm_exec_env_t exec_env, int32_t fd,
                                    int32_t buf_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    uint8_t *buf = vaddr(exec_env, buf_app, 64);
    if (!buf)
        return __WASI_ERRNO_FAULT;

    vfs_stat_t statbuf;
    int ret = VfsStat(ctx->vfsCtx, fd, &statbuf);
    if (ret < 0)
        return WasiErrno(ret);

    write_filestat(buf, &statbuf);
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_path_filestat_get(wasm_exec_env_t exec_env, int32_t fd,
                                      int32_t flags, int32_t path_app,
                                      int32_t path_len, int32_t buf_app) {
    (void)flags;
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (path_len < 0 || path_len >= 512)
        return __WASI_ERRNO_INVAL;

    const char *path = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!path && path_len > 0)
        return __WASI_ERRNO_FAULT;
    uint8_t *buf = vaddr(exec_env, buf_app, 64);
    if (!buf)
        return __WASI_ERRNO_FAULT;

    char host_path[513];
    if (path_len > 0)
        memcpy(host_path, path, (size_t)path_len);
    host_path[path_len] = '\0';

    const char *stat_path = (path_len == 0) ? "." : host_path;
    int vfd =
        VfsOpenAt(ctx->vfsCtx, fd, stat_path, VFS_O_RDONLY | VFS_O_DIRECTORY);
    if (vfd < 0)
        vfd = VfsOpenAt(ctx->vfsCtx, fd, stat_path, VFS_O_RDONLY);
    if (vfd < 0)
        return WasiErrno(vfd);

    vfs_stat_t statbuf;
    int ret = VfsStat(ctx->vfsCtx, vfd, &statbuf);
    VfsClose(ctx->vfsCtx, vfd);
    if (ret < 0)
        return WasiErrno(ret);

    write_filestat(buf, &statbuf);
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_path_open(wasm_exec_env_t exec_env, int32_t dirfd,
                              int32_t dirflags, int32_t path_app,
                              int32_t path_len, int32_t oflags,
                              int64_t fs_rights_base,
                              int64_t fs_rights_inheriting, int32_t fs_flags,
                              int32_t fd_app) {
    (void)dirflags;
    (void)fs_rights_inheriting;
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (path_len < 0 || path_len >= 512)
        return __WASI_ERRNO_INVAL;

    DEBUG_TRACE("path_open: dirfd=%d oflags=%d rights_base=%llx", dirfd, oflags,
                (unsigned long long)fs_rights_base);

    /* Capability gate at the preopen boundary: a request may not exceed the
     * parent preopen's inheriting rights. This denies a wapp hand-crafting a
     * path_open past libc's own capping; the driver backstops writes. */
    const wasi_preopen_t *parent = WasiCtxFindPreopen(ctx, dirfd);
    if (parent && !WasiRightsWithin(parent->rights_inheriting,
                                    (uint64_t)fs_rights_base)) {
        DEBUG_TRACE("path_open: dirfd=%d NOTCAPABLE (parent=%s inh=%llx)",
                    dirfd, parent->path,
                    (unsigned long long)parent->rights_inheriting);
        return __WASI_ERRNO_NOTCAPABLE;
    }

    const char *path = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!path && path_len > 0)
        return __WASI_ERRNO_FAULT;
    __wasi_fd_t *fd_out = vaddr(exec_env, fd_app, sizeof(__wasi_fd_t));
    if (!fd_out)
        return __WASI_ERRNO_FAULT;

    char host_path[513];
    if (path_len > 0)
        memcpy(host_path, path, (size_t)path_len);
    host_path[path_len] = '\0';

    int flags = ((oflags & __WASI_OFLAGS_CREAT) ? VFS_O_CREAT : 0) |
                ((oflags & __WASI_OFLAGS_DIRECTORY) ? VFS_O_DIRECTORY : 0) |
                ((oflags & __WASI_OFLAGS_EXCL) ? VFS_O_EXCL : 0) |
                ((oflags & __WASI_OFLAGS_TRUNC) ? VFS_O_TRUNC : 0) |
                ((fs_flags & __WASI_FDFLAGS_APPEND) ? VFS_O_APPEND : 0) |
                ((fs_flags & __WASI_FDFLAGS_DSYNC) ? VFS_O_DSYNC : 0) |
                ((fs_flags & __WASI_FDFLAGS_NONBLOCK) ? VFS_O_NONBLOCK : 0) |
                ((fs_flags & __WASI_FDFLAGS_RSYNC) ? VFS_O_RSYNC : 0) |
                ((fs_flags & __WASI_FDFLAGS_SYNC) ? VFS_O_SYNC : 0);

    if ((fs_rights_base & __WASI_RIGHTS_FD_READ) &&
        (fs_rights_base & __WASI_RIGHTS_FD_WRITE)) {
        flags |= VFS_O_RDWR;
    } else if (fs_rights_base & __WASI_RIGHTS_FD_WRITE) {
        flags |= VFS_O_WRONLY;
    } else if (fs_rights_base & __WASI_RIGHTS_FD_READ) {
        flags |= VFS_O_RDONLY;
    }

    const char *open_path = (path_len == 0) ? "." : host_path;
    int host_fd = VfsOpenAt(ctx->vfsCtx, dirfd, open_path, flags);
    DEBUG_TRACE("path_open: dirfd=%d path=%s flags=%d -> %d", dirfd, open_path,
                flags, host_fd);
    if (host_fd < 0)
        return WasiErrno(host_fd);

    *fd_out = (__wasi_fd_t)host_fd;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_path_unlink_file(wasm_exec_env_t exec_env, int32_t fd,
                                     int32_t path_app, int32_t path_len) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (path_len < 0 || path_len >= 512)
        return __WASI_ERRNO_INVAL;

    const char *path = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!path && path_len > 0)
        return __WASI_ERRNO_FAULT;

    char host_path[513];
    if (path_len > 0)
        memcpy(host_path, path, (size_t)path_len);
    host_path[path_len] = '\0';

    int ret = VfsUnlink(ctx->vfsCtx, fd, host_path);
    if (ret < 0)
        return WasiErrno(ret);
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_path_rename(wasm_exec_env_t exec_env, int32_t old_fd,
                                int32_t old_path_app, int32_t old_path_len,
                                int32_t new_fd, int32_t new_path_app,
                                int32_t new_path_len) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (old_path_len < 0 || old_path_len >= 512 || new_path_len < 0 ||
        new_path_len >= 512)
        return __WASI_ERRNO_INVAL;

    const char *op = vaddr(exec_env, old_path_app, (uint32_t)old_path_len);
    const char *np = vaddr(exec_env, new_path_app, (uint32_t)new_path_len);
    if ((!op && old_path_len > 0) || (!np && new_path_len > 0))
        return __WASI_ERRNO_FAULT;

    char old_buf[513];
    char new_buf[513];
    if (old_path_len > 0)
        memcpy(old_buf, op, (size_t)old_path_len);
    old_buf[old_path_len] = '\0';
    if (new_path_len > 0)
        memcpy(new_buf, np, (size_t)new_path_len);
    new_buf[new_path_len] = '\0';

    int ret = VfsRename(ctx->vfsCtx, old_fd, old_buf, new_fd, new_buf);
    if (ret < 0)
        return WasiErrno(ret);
    return __WASI_ERRNO_SUCCESS;
}

/* The VFS has no symlinks: a path that exists is not one. */
static int32_t wasi_path_readlink(wasm_exec_env_t exec_env, int32_t fd,
                                  int32_t path_app, int32_t path_len,
                                  int32_t buf_app, int32_t buf_len,
                                  int32_t bufused_app) {
    (void)buf_app;
    (void)buf_len;
    (void)bufused_app;
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    if (path_len <= 0 || path_len >= 512)
        return __WASI_ERRNO_INVAL;

    const char *p = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!p)
        return __WASI_ERRNO_FAULT;

    char host_path[513];
    memcpy(host_path, p, (size_t)path_len);
    host_path[path_len] = '\0';

    vfs_stat_t stat;
    int ret = VfsStatAt(ctx->vfsCtx, fd, host_path, &stat);
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_INVAL;
}

static int32_t wasi_path_create_directory(wasm_exec_env_t exec_env, int32_t fd,
                                          int32_t path_app, int32_t path_len) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (path_len < 0 || path_len >= 512)
        return __WASI_ERRNO_INVAL;

    const char *p = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!p && path_len > 0)
        return __WASI_ERRNO_FAULT;

    char host_path[513];
    if (path_len > 0)
        memcpy(host_path, p, (size_t)path_len);
    host_path[path_len] = '\0';

    int ret = VfsMkdir(ctx->vfsCtx, fd, host_path);
    if (ret < 0)
        return WasiErrno(ret);
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_path_remove_directory(wasm_exec_env_t exec_env, int32_t fd,
                                          int32_t path_app, int32_t path_len) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (path_len < 0 || path_len >= 512)
        return __WASI_ERRNO_INVAL;

    const char *p = vaddr(exec_env, path_app, (uint32_t)path_len);
    if (!p && path_len > 0)
        return __WASI_ERRNO_FAULT;

    char host_path[513];
    if (path_len > 0)
        memcpy(host_path, p, (size_t)path_len);
    host_path[path_len] = '\0';

    int ret = VfsRmdir(ctx->vfsCtx, fd, host_path);
    if (ret < 0)
        return WasiErrno(ret);
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_read(wasm_exec_env_t exec_env, int32_t fd,
                            int32_t iovs_app, int32_t iovs_len,
                            int32_t nread_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (iovs_len < 0)
        return __WASI_ERRNO_INVAL;

    wasi_iovec_t *iovs =
        vaddr(exec_env, iovs_app, (uint32_t)iovs_len * sizeof(wasi_iovec_t));
    __wasi_size_t *nread = vaddr(exec_env, nread_app, sizeof(__wasi_size_t));
    if (!nread)
        return __WASI_ERRNO_FAULT;
    if (!iovs && iovs_len > 0)
        return __WASI_ERRNO_FAULT;

    ssize_t res = 0;
    for (int32_t i = 0; i < iovs_len; i++) {
        uint32_t off = iovs[i].buf;
        uint32_t len = iovs[i].buf_len;
        if (len == 0)
            continue;
        void *addr = vaddr(exec_env, off, len);
        if (!addr)
            return __WASI_ERRNO_FAULT;

        /* Bytes already moved are reported as a short count; failing the
         * whole call would make the guest re-read them. */
        int ret = VfsRead(ctx->vfsCtx, fd, addr, len);
        if (ret < 0) {
            if (res > 0)
                break;
            return WasiErrno(ret);
        }
        res += ret;
        if ((uint32_t)ret < len)
            break;
    }
    *nread = (__wasi_size_t)res;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_write(wasm_exec_env_t exec_env, int32_t fd,
                             int32_t iovs_app, int32_t iovs_len,
                             int32_t nwritten_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (iovs_len < 0)
        return __WASI_ERRNO_INVAL;

    wasi_iovec_t *iovs =
        vaddr(exec_env, iovs_app, (uint32_t)iovs_len * sizeof(wasi_iovec_t));
    __wasi_size_t *nwritten =
        vaddr(exec_env, nwritten_app, sizeof(__wasi_size_t));
    if (!nwritten)
        return __WASI_ERRNO_FAULT;
    if (!iovs && iovs_len > 0)
        return __WASI_ERRNO_FAULT;

    ssize_t res = 0;
    for (int32_t i = 0; i < iovs_len; i++) {
        uint32_t off = iovs[i].buf;
        uint32_t len = iovs[i].buf_len;
        if (len == 0)
            continue;
        const void *addr = vaddr(exec_env, off, len);
        if (!addr)
            return __WASI_ERRNO_FAULT;

        /* Bytes already moved are reported as a short count; failing the
         * whole call would make the guest re-send them. */
        int ret = VfsWrite(ctx->vfsCtx, fd, addr, len);
        if (ret < 0) {
            if (res > 0)
                break;
            return WasiErrno(ret);
        }
        res += ret;
        if ((uint32_t)ret < len)
            break;
    }
    *nwritten = (__wasi_size_t)res;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_pread(wasm_exec_env_t exec_env, int32_t fd,
                             int32_t iovs_app, int32_t iovs_len, int64_t offset,
                             int32_t nread_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    if (iovs_len < 0 || offset < 0)
        return __WASI_ERRNO_INVAL;

    wasi_iovec_t *iovs =
        vaddr(exec_env, iovs_app, (uint32_t)iovs_len * sizeof(wasi_iovec_t));
    __wasi_size_t *nread = vaddr(exec_env, nread_app, sizeof(__wasi_size_t));
    if (!nread)
        return __WASI_ERRNO_FAULT;
    if (!iovs && iovs_len > 0)
        return __WASI_ERRNO_FAULT;

    uint64_t res = 0;
    for (int32_t i = 0; i < iovs_len; i++) {
        uint32_t len = iovs[i].buf_len;
        if (len == 0)
            continue;
        void *addr = vaddr(exec_env, iovs[i].buf, len);
        if (!addr)
            return __WASI_ERRNO_FAULT;

        int ret = VfsPread(ctx->vfsCtx, fd, addr, len, (uint64_t)offset + res);
        if (ret < 0) {
            if (res > 0)
                break;
            return WasiErrno(ret);
        }
        res += (uint64_t)ret;
        if ((uint32_t)ret < len)
            break;
    }
    *nread = (__wasi_size_t)res;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_pwrite(wasm_exec_env_t exec_env, int32_t fd,
                              int32_t iovs_app, int32_t iovs_len,
                              int64_t offset, int32_t nwritten_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    if (iovs_len < 0 || offset < 0)
        return __WASI_ERRNO_INVAL;

    wasi_iovec_t *iovs =
        vaddr(exec_env, iovs_app, (uint32_t)iovs_len * sizeof(wasi_iovec_t));
    __wasi_size_t *nwritten =
        vaddr(exec_env, nwritten_app, sizeof(__wasi_size_t));
    if (!nwritten)
        return __WASI_ERRNO_FAULT;
    if (!iovs && iovs_len > 0)
        return __WASI_ERRNO_FAULT;

    uint64_t res = 0;
    for (int32_t i = 0; i < iovs_len; i++) {
        uint32_t len = iovs[i].buf_len;
        if (len == 0)
            continue;
        const void *addr = vaddr(exec_env, iovs[i].buf, len);
        if (!addr)
            return __WASI_ERRNO_FAULT;

        int ret = VfsPwrite(ctx->vfsCtx, fd, addr, len, (uint64_t)offset + res);
        if (ret < 0) {
            if (res > 0)
                break;
            return WasiErrno(ret);
        }
        res += (uint64_t)ret;
        if ((uint32_t)ret < len)
            break;
    }
    *nwritten = (__wasi_size_t)res;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_readdir(wasm_exec_env_t exec_env, int32_t fd,
                               int32_t buf_app, int32_t buf_len, int64_t cookie,
                               int32_t bufused_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    void *buf = vaddr(exec_env, buf_app, (uint32_t)buf_len);
    __wasi_size_t *bufused =
        vaddr(exec_env, bufused_app, sizeof(__wasi_size_t));
    if (!buf || !bufused)
        return __WASI_ERRNO_FAULT;

    uint64_t last = (uint64_t)cookie;
    size_t used = 0;
    int ret = VfsReadDir(ctx->vfsCtx, fd, buf, (size_t)buf_len, &last, &used);
    if (ret < 0)
        return WasiErrno(ret);

    *bufused = (__wasi_size_t)used;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_close(wasm_exec_env_t exec_env, int32_t fd) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    int ret = VfsClose(ctx->vfsCtx, fd);
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_sync(wasm_exec_env_t exec_env, int32_t fd) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    int ret = VfsSync(ctx->vfsCtx, fd);
    return ret < 0 ? WasiErrno(ret) : __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_fd_datasync(wasm_exec_env_t exec_env, int32_t fd) {
    return wasi_fd_sync(exec_env, fd);
}

__wasi_errno_t WasiRandomFill(wasi_random_fn fill, uint8_t *buf, uint32_t len) {
    while (len > 0) {
        int64_t got = fill(buf, len);
        if (got < 0)
            return WasiErrno((int)got);
        if (got == 0)
            return __WASI_ERRNO_IO;
        buf += got;
        len -= (uint32_t)got;
    }
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_random_get(wasm_exec_env_t exec_env, int32_t buf_app,
                               int32_t buf_len) {
    (void)WappBurstPause();
    uint8_t *buf = vaddr(exec_env, buf_app, (uint32_t)buf_len);
    if (!buf)
        return __WASI_ERRNO_FAULT;
    return WasiRandomFill(PlatfromGetRandom, buf, (uint32_t)buf_len);
}

static int32_t wasi_clock_res_get(wasm_exec_env_t exec_env, int32_t wasi_clk_id,
                                  int32_t resolution_app) {
    (void)WappBurstPause();
    __wasi_timestamp_t *resolution =
        vaddr(exec_env, resolution_app, sizeof(__wasi_timestamp_t));
    if (!resolution)
        return __WASI_ERRNO_FAULT;

    uint64_t res;
    int ret = PlatformClockGetRes(wasi_clk_id, &res);
    if (ret < 0)
        return WasiErrno(ret);

    *resolution = res;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_clock_time_get(wasm_exec_env_t exec_env,
                                   int32_t wasi_clk_id, int64_t precision,
                                   int32_t time_app) {
    (void)precision;
    (void)WappBurstPause();
    __wasi_timestamp_t *time =
        vaddr(exec_env, time_app, sizeof(__wasi_timestamp_t));
    if (!time)
        return __WASI_ERRNO_FAULT;

    plat_timestamp_t t;
    int ret = PlatformClockGetTime(wasi_clk_id, &t);
    if (ret < 0)
        return WasiErrno(ret);

    *time = t;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_poll_oneoff(wasm_exec_env_t exec_env, int32_t in_app,
                                int32_t out_app, int32_t nsubscriptions,
                                int32_t nevents_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;
    if (nsubscriptions <= 0)
        return __WASI_ERRNO_INVAL;

    const __wasi_subscription_t *in =
        vaddr(exec_env, in_app,
              (uint32_t)nsubscriptions * sizeof(__wasi_subscription_t));
    __wasi_event_t *out = vaddr(
        exec_env, out_app, (uint32_t)nsubscriptions * sizeof(__wasi_event_t));
    __wasi_size_t *nevents =
        vaddr(exec_env, nevents_app, sizeof(__wasi_size_t));
    if (!in || !out || !nevents)
        return __WASI_ERRNO_FAULT;

    uint32_t n = 0;
    __wasi_errno_t err =
        WasiPollOneoff(ctx->vfsCtx, in, out, (uint32_t)nsubscriptions, &n);
    if (err == __WASI_ERRNO_SUCCESS)
        *nevents = n;
    return err;
}

static void wasi_proc_exit(wasm_exec_env_t exec_env, int32_t code) {
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(exec_env);
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (ctx)
        ctx->exit_code = code;
    wasm_runtime_set_exception(inst, "proc_exit");
}

static int32_t wasi_sock_accept(wasm_exec_env_t exec_env, int32_t fd,
                                int32_t flags, int32_t fd_new_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    __wasi_fd_t *fd_new = vaddr(exec_env, fd_new_app, sizeof(__wasi_fd_t));
    if (!fd_new)
        return __WASI_ERRNO_FAULT;

    int f;
    int ret = VfsSockAccept(ctx->vfsCtx, fd, (vfs_oflags_t)flags, &f);
    if (ret < 0)
        return WasiErrno(ret);

    *fd_new = (__wasi_fd_t)f;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_sock_recv(wasm_exec_env_t exec_env, int32_t fd,
                              int32_t ri_data_app, int32_t ri_data_len,
                              int32_t ri_flags, int32_t size_app,
                              int32_t ro_flags_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (ri_data_len < 0)
        return __WASI_ERRNO_INVAL;

    wasi_iovec_t *iovs = vaddr(exec_env, ri_data_app,
                               (uint32_t)ri_data_len * sizeof(wasi_iovec_t));
    __wasi_size_t *size = vaddr(exec_env, size_app, sizeof(__wasi_size_t));
    __wasi_roflags_t *ro_flags =
        vaddr(exec_env, ro_flags_app, sizeof(__wasi_roflags_t));
    if (!size || !ro_flags)
        return __WASI_ERRNO_FAULT;
    if (!iovs && ri_data_len > 0)
        return __WASI_ERRNO_FAULT;

    ssize_t res = 0;
    vfs_riflags_t i_flags = (vfs_riflags_t)ri_flags;
    vfs_roflags_t o_flags = 0;
    for (int32_t i = 0; i < ri_data_len; i++) {
        uint32_t off = iovs[i].buf;
        uint32_t len = iovs[i].buf_len;
        if (len == 0)
            continue;
        void *addr = vaddr(exec_env, off, len);
        if (!addr)
            return __WASI_ERRNO_FAULT;

        int ret = VfsSockRecv(ctx->vfsCtx, fd, addr, len, i_flags, &o_flags);
        if (ret < 0)
            return WasiErrno(ret);
        res += ret;
        if ((uint32_t)ret < len)
            break;
    }
    *size = (__wasi_size_t)res;
    *ro_flags = o_flags;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_sock_send(wasm_exec_env_t exec_env, int32_t fd,
                              int32_t si_data_app, int32_t si_data_len,
                              int32_t si_flags, int32_t size_app) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    if (si_data_len < 0)
        return __WASI_ERRNO_INVAL;

    wasi_iovec_t *iovs = vaddr(exec_env, si_data_app,
                               (uint32_t)si_data_len * sizeof(wasi_iovec_t));
    __wasi_size_t *size = vaddr(exec_env, size_app, sizeof(__wasi_size_t));
    if (!size)
        return __WASI_ERRNO_FAULT;
    if (!iovs && si_data_len > 0)
        return __WASI_ERRNO_FAULT;

    vfs_siflags_t i_flags = (vfs_siflags_t)si_flags;
    ssize_t res = 0;
    for (int32_t i = 0; i < si_data_len; i++) {
        uint32_t off = iovs[i].buf;
        uint32_t len = iovs[i].buf_len;
        if (len == 0)
            continue;
        const void *addr = vaddr(exec_env, off, len);
        if (!addr)
            return __WASI_ERRNO_FAULT;

        int ret = VfsSockSend(ctx->vfsCtx, fd, addr, len, i_flags);
        if (ret < 0)
            return WasiErrno(ret);
        res += ret;
        if ((uint32_t)ret < len)
            break;
    }
    *size = (__wasi_size_t)res;
    return __WASI_ERRNO_SUCCESS;
}

static int32_t wasi_sock_shutdown(wasm_exec_env_t exec_env, int32_t fd,
                                  int32_t how) {
    wasi_ctx_t *ctx = get_ctx(exec_env);
    if (!ctx)
        return __WASI_ERRNO_INVAL;

    int ret = VfsSockShutdown(ctx->vfsCtx, fd, (vfs_sdflags_t)how);
    if (ret < 0)
        return WasiErrno(ret);
    return __WASI_ERRNO_SUCCESS;
}

/* ---- Registration ---- */

/* fd_seek differs between unstable (CUR/END/SET) and preview1 (SET/CUR/END).
 * All other symbols are identical between the two namespaces. */
#define SHARED_NATIVES                                                         \
    {"args_get", wasi_args_get, "(ii)i", NULL},                                \
        {"args_sizes_get", wasi_args_sizes_get, "(ii)i", NULL},                \
        {"environ_get", wasi_environ_get, "(ii)i", NULL},                      \
        {"environ_sizes_get", wasi_environ_sizes_get, "(ii)i", NULL},          \
        {"fd_prestat_get", wasi_fd_prestat_get, "(ii)i", NULL},                \
        {"fd_prestat_dir_name", wasi_fd_prestat_dir_name, "(iii)i", NULL},     \
        {"fd_fdstat_get", wasi_fd_fdstat_get, "(ii)i", NULL},                  \
        {"fd_fdstat_set_flags", wasi_fd_fdstat_set_flags, "(ii)i", NULL},      \
        {"fd_filestat_get", wasi_fd_filestat_get, "(ii)i", NULL},              \
        {"path_filestat_get", wasi_path_filestat_get, "(iiiii)i", NULL},       \
        {"path_open", wasi_path_open, "(iiiiiIIii)i", NULL},                   \
        {"path_unlink_file", wasi_path_unlink_file, "(iii)i", NULL},           \
        {"path_rename", wasi_path_rename, "(iiiiii)i", NULL},                  \
        {"path_create_directory", wasi_path_create_directory, "(iii)i", NULL}, \
        {"path_remove_directory", wasi_path_remove_directory, "(iii)i", NULL}, \
        {"fd_read", wasi_fd_read, "(iiii)i", NULL},                            \
        {"fd_write", wasi_fd_write, "(iiii)i", NULL},                          \
        {"fd_pread", wasi_fd_pread, "(iiiIi)i", NULL},                         \
        {"fd_pwrite", wasi_fd_pwrite, "(iiiIi)i", NULL},                       \
        {"fd_readdir", wasi_fd_readdir, "(iiiIi)i", NULL},                     \
        {"fd_close", wasi_fd_close, "(i)i", NULL},                             \
        {"fd_datasync", wasi_fd_datasync, "(i)i", NULL},                       \
        {"fd_sync", wasi_fd_sync, "(i)i", NULL},                               \
        {"fd_tell", wasi_fd_tell, "(ii)i", NULL},                              \
        {"fd_renumber", wasi_fd_renumber, "(ii)i", NULL},                      \
        {"fd_filestat_set_size", wasi_fd_filestat_set_size, "(iI)i", NULL},    \
        {"fd_allocate", wasi_fd_allocate, "(iII)i", NULL},                     \
        {"fd_advise", wasi_fd_advise, "(iIIi)i", NULL},                        \
        {"path_readlink", wasi_path_readlink, "(iiiiii)i", NULL},              \
        {"sched_yield", wasi_sched_yield, "()i", NULL},                        \
        {"path_link", wasi_path_link, "(iiiiiii)i", NULL},                     \
        {"path_symlink", wasi_path_symlink, "(iiiii)i", NULL},                 \
        {"fd_filestat_set_times", wasi_fd_filestat_set_times, "(iIIi)i",       \
         NULL},                                                                \
        {"path_filestat_set_times", wasi_path_filestat_set_times,              \
         "(iiiiIIi)i", NULL},                                                  \
        {"fd_fdstat_set_rights", wasi_fd_fdstat_set_rights, "(iII)i", NULL},   \
        {"proc_raise", wasi_proc_raise, "(i)i", NULL},                         \
        {"random_get", wasi_random_get, "(ii)i", NULL},                        \
        {"clock_res_get", wasi_clock_res_get, "(ii)i", NULL},                  \
        {"clock_time_get", wasi_clock_time_get, "(iIi)i", NULL},               \
        {"poll_oneoff", wasi_poll_oneoff, "(iiii)i", NULL},                    \
        {"proc_exit", wasi_proc_exit, "(i)", NULL},                            \
        {"sock_accept", wasi_sock_accept, "(iii)i", NULL},                     \
        {"sock_recv", wasi_sock_recv, "(iiiiii)i", NULL},                      \
        {"sock_send", wasi_sock_send, "(iiiii)i", NULL}, {                     \
        "sock_shutdown", wasi_sock_shutdown, "(ii)i", NULL                     \
    }

static NativeSymbol wasi_unstable_natives[] = {
    {"fd_seek", wasi_unstable_fd_seek, "(iIii)i", NULL},
    SHARED_NATIVES,
};

static NativeSymbol wasi_preview1_natives[] = {
    {"fd_seek", wasi_preview1_fd_seek, "(iIii)i", NULL},
    SHARED_NATIVES,
};

wasi_ctx_t *InitWasiContext(void) {
    /* Internal RAM, not WantedMalloc: dereferenced on every WASI syscall a
     * running wapp makes. argv/envp below stay on WantedMalloc, being cold and
     * read only by args_get/environ_get. */
    wasi_ctx_t *ctx = (wasi_ctx_t *)malloc(sizeof(wasi_ctx_t));
    if (!ctx)
        return ctx;
    memset(ctx, 0, sizeof(*ctx));

    /* The root preopen at fd=3 is lazy: the first prestat_get opens "/". It
     * advertises the full grant: the TarFS driver enforces read-only by
     * failing write-opens, and a read-only grant makes libc downgrade. */
    static const struct {
        const char *path;
        int fd;
        uint64_t rights;
    } seed[] = {
        {"<stdin>", 0, WASI_RIGHTS_STDIO},
        {"<stdout>", 1, WASI_RIGHTS_STDIO},
        {"<stderr>", 2, WASI_RIGHTS_STDIO},
        {"/", -1, WASI_RIGHTS_ALL},
    };
    for (size_t i = 0; i < sizeof(seed) / sizeof(seed[0]); i++) {
        wasi_preopen_t *p = &ctx->preopens[ctx->preopens_cnt++];
        size_t plen = strlen(seed[i].path);
        if (plen >= sizeof(p->path))
            plen = sizeof(p->path) - 1;
        memcpy(p->path, seed[i].path, plen);
        p->path[plen] = '\0';
        p->fd = seed[i].fd;
        p->rights_base = seed[i].rights;
        p->rights_inheriting = seed[i].rights;
    }
    return ctx;
}

void FreeWasiContext(wasi_ctx_t *c) {
    if (!c)
        return;
    /* argv/envp are heap-allocated pointer arrays; their string storage lives
     * in the wapp's persistent launch config (not owned here), so only the
     * arrays are freed. */
    WantedFree((void *)c->argv);
    WantedFree((void *)c->envp);
    free(c);
}

int WasiCtxAddPreopen(wasi_ctx_t *ctx, const char *path, const char *hostPath,
                      int host_fd, bool readonly) {
    if (!ctx || !path || !ctx->vfsCtx)
        return -EINVAL;
    if (ctx->preopens_cnt >= WASI_MAX_PREOPENS)
        return -ENOSPC;

    /* The PlatformFs driver converts VFS ops to host syscalls on `host_fd`.
     * rootPath is not load-bearing, since the kernel resolves openat-relative
     * paths against host_fd, but labelling it keeps the driver descriptive. */
    vfs_driver_t *drv =
        VfsPlatformFsInit(NULL, hostPath ? hostPath : path, readonly);
    if (!drv)
        return -ENOMEM;

    int fd = VfsBindPlatformFd(ctx->vfsCtx, path, drv, host_fd, readonly);
    if (fd < 0) {
        if (drv->Destroy)
            drv->Destroy(drv);
        return fd;
    }

    wasi_preopen_t *p = &ctx->preopens[ctx->preopens_cnt++];
    size_t plen = strlen(path);
    if (plen >= sizeof(p->path))
        plen = sizeof(p->path) - 1;
    memcpy(p->path, path, plen);
    p->path[plen] = '\0';
    p->fd = fd;
    p->rights_base = readonly ? WASI_RIGHTS_READONLY : WASI_RIGHTS_ALL;
    p->rights_inheriting = p->rights_base;
    return 0;
}

void *WasiNative(const char *ns, const char *name) {
    const NativeSymbol *tab = wasi_preview1_natives;
    size_t n = sizeof(wasi_preview1_natives) / sizeof(wasi_preview1_natives[0]);

    if (strcmp(ns, "wasi_unstable") == 0) {
        tab = wasi_unstable_natives;
        n = sizeof(wasi_unstable_natives) / sizeof(wasi_unstable_natives[0]);
    }
    for (size_t i = 0; i < n; i++) {
        if (strcmp(tab[i].symbol, name) == 0)
            return tab[i].func_ptr;
    }
    return NULL;
}

bool WasiHasNative(const char *ns, const char *name) {
    return WasiNative(ns, name) != NULL;
}

void RegisterWASINatives(void) {
    wasm_runtime_register_natives("wasi_unstable", wasi_unstable_natives,
                                  sizeof(wasi_unstable_natives) /
                                      sizeof(wasi_unstable_natives[0]));
    wasm_runtime_register_natives(
        "wasi_snapshot_preview1", wasi_preview1_natives,
        sizeof(wasi_preview1_natives) / sizeof(wasi_preview1_natives[0]));
}
