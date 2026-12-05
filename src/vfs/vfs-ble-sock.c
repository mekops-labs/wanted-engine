/* SPDX-License-Identifier: Apache-2.0 */

/* A sockets[] entry with a "ble://<channel>" address: one L2CAP channel read
 * and written as a byte stream. The channel logic lives in vfs-ble.c; this
 * file is the descriptor layer over it. */

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <vfs-ble.h>
#include <vfs-drivers.h>
#include <wanted_malloc.h>

/* The configured socket: the connection of a connect entry, or the listener. */
#define BSOCK_SELF 0
/* The one connection a listener has accepted. */
#define BSOCK_CONN 1
#define BSOCK_SLOTS 2

static const char id[] = {'B', 'l', 'e', 'S'};

struct vfs_driver_ctx_t {
    struct plat_ready_t *ready;
    int wakeFd;
    vfs_oflags_t flags;
    uint8_t chan;
    bool listening;
    bool selfOpen;
    bool connOpen;
};

static ble_l2cap_io_t ioOf(const struct vfs_driver_ctx_t *c) {
    ble_l2cap_io_t io = {
        .ready = c->ready,
        .wakeFd = c->wakeFd,
        .nonblock = (c->flags & VFS_O_NONBLOCK) != 0,
    };
    return io;
}

static bool isOpen(const struct vfs_driver_ctx_t *c, int fd) {
    if (fd == BSOCK_SELF)
        return c->selfOpen;
    return fd == BSOCK_CONN && c->connOpen;
}

/* A connect entry's descriptor is the connection itself, claimed on first use.
 * A refusal surfaces from the call that needed the connection, and the next
 * call tries again. */
static int ensureConn(struct vfs_driver_ctx_t *c, int fd) {
    if (!isOpen(c, fd))
        return -EBADF;
    if (c->listening) {
        return fd == BSOCK_CONN ? 0 : -ENOTCONN;
    }
    ble_l2cap_io_t io = ioOf(c);
    return BleL2capSockClaim(c->chan, c, false, &io);
}

static int _Open(vfs_driver_ctx_t c, const char *path, vfs_oflags_t flags) {
    (void)path;
    c->flags = flags;
    if (c->selfOpen)
        return BSOCK_SELF;
    c->selfOpen = true;
    if (c->listening)
        BleL2capSockListen(c->chan, c, true);
    else
        (void)ensureConn(c, BSOCK_SELF);
    return BSOCK_SELF;
}

static int _OpenAt(vfs_driver_ctx_t c, int fd, const char *path,
                   vfs_oflags_t flags) {
    (void)fd;
    return _Open(c, path, flags);
}

static int _Close(vfs_driver_ctx_t c, int fd) {
    if (!isOpen(c, fd))
        return -EBADF;
    if (fd == BSOCK_CONN) {
        c->connOpen = false;
        BleL2capSockRelease(c->chan, c);
        return 0;
    }
    /* Closing the configured socket outlives the entry: a later open starts
     * over. A listener takes its accepted connection with it. */
    c->selfOpen = false;
    c->connOpen = false;
    if (c->listening)
        BleL2capSockListen(c->chan, c, false);
    else
        BleL2capSockRelease(c->chan, c);
    return 0;
}

static int _Destroy(struct vfs_driver_t *d) {
    BleL2capSockDetach(d->ctx->chan, d->ctx);
    WantedFree(d->ctx);
    WantedFree(d);
    return 0;
}

static int _Read(vfs_driver_ctx_t c, int fd, void *buf, size_t nbyte) {
    int rc = ensureConn(c, fd);
    if (rc < 0)
        return rc;
    ble_l2cap_io_t io = ioOf(c);
    return BleL2capSockRead(c->chan, c, buf, nbyte, &io);
}

static int _Write(vfs_driver_ctx_t c, int fd, const void *buf, size_t nbyte) {
    int rc = ensureConn(c, fd);
    if (rc < 0)
        return rc;
    ble_l2cap_io_t io = ioOf(c);
    return BleL2capSockWrite(c->chan, c, buf, nbyte, &io);
}

static int _SockRecv(vfs_driver_ctx_t c, int fd, void *buf, size_t nbyte,
                     vfs_riflags_t iflags, vfs_roflags_t *oflags) {
    (void)iflags;
    if (oflags != NULL)
        *oflags = 0;
    return _Read(c, fd, buf, nbyte);
}

static int _SockSend(vfs_driver_ctx_t c, int fd, const void *buf, size_t nbyte,
                     vfs_sdflags_t flags) {
    (void)flags;
    return _Write(c, fd, buf, nbyte);
}

static int _SockAccept(vfs_driver_ctx_t c, int fd, vfs_oflags_t flags,
                       /* cppcheck-suppress constParameterCallback */
                       /* NOLINTNEXTLINE(readability-non-const-parameter) */
                       int *newFd) {
    (void)flags;
    if (newFd == NULL)
        return -EINVAL;
    if (!isOpen(c, fd))
        return -EBADF;
    if (!c->listening || fd != BSOCK_SELF)
        return -ENOTSUP;
    /* One connection at a time. */
    if (c->connOpen)
        return -ENFILE;
    ble_l2cap_io_t io = ioOf(c);
    int rc = BleL2capSockClaim(c->chan, c, true, &io);
    if (rc < 0)
        return rc;
    c->connOpen = true;
    *newFd = BSOCK_CONN;
    return 0;
}

/* A shutdown ends the channel: L2CAP has no half-close. */
static int _SockShutdown(vfs_driver_ctx_t c, int fd, vfs_sdflags_t flags) {
    (void)flags;
    if (!isOpen(c, fd))
        return -EBADF;
    if (c->listening && fd == BSOCK_SELF)
        return -ENOTCONN;
    BleL2capSockRelease(c->chan, c);
    return 0;
}

/* cppcheck-suppress constParameterCallback */
/* NOLINTNEXTLINE(readability-non-const-parameter) */
static int _Poll(vfs_driver_ctx_t c, int fd, uint32_t *avail) {
    (void)avail;
    int rc = ensureConn(c, fd);
    if (rc == -ENOTCONN && c->listening && fd == BSOCK_SELF)
        return BleL2capSockPoll(c->chan, c, true);
    if (rc < 0)
        return rc;
    return BleL2capSockPoll(c->chan, c, false);
}

static int _SetFlags(vfs_driver_ctx_t c, int fd, vfs_oflags_t flags) {
    if (!isOpen(c, fd))
        return -EBADF;
    c->flags = (c->flags & ~VFS_O_NONBLOCK) | (flags & VFS_O_NONBLOCK);
    return 0;
}

static int _Stat(vfs_driver_ctx_t c, int fd, vfs_stat_t *stat) {
    if (stat == NULL)
        return -EINVAL;
    stat->dev = *(const uint32_t *)id;
    stat->ino = c->chan;
    stat->filetype = VFS_FILETYPE_SOCKET_STREAM;
    stat->size = isOpen(c, fd) && (fd == BSOCK_CONN || !c->listening);
    stat->atim = 0;
    stat->mtim = 0;
    stat->ctim = 0;
    stat->oflags = c->flags;
    return 0;
}

static void _SetWake(vfs_driver_ctx_t c, int fd) { c->wakeFd = fd; }

static void _SetReady(vfs_driver_ctx_t c, struct plat_ready_t *ready) {
    c->ready = ready;
}

static void _PollWatch(vfs_driver_ctx_t c, int fd, struct plat_ready_t *ready,
                       bool arm) {
    (void)c;
    (void)fd;
    BleL2capWatch(ready, arm);
}

int VfsBleSocketConnected(const vfs_driver_t *drv) {
    if (drv == NULL || drv->bytesId != *(const uint32_t *)id)
        return -EINVAL;
    const struct vfs_driver_ctx_t *c = drv->ctx;
    return BleL2capSockConnected(c->chan, c) ? 1 : 0;
}

vfs_driver_t *VfsBleSocketInit(const wapp_t *wapp, const char *name,
                               bool listening) {
    (void)wapp;
    vfs_driver_t *driver = WantedMalloc(sizeof(*driver));
    struct vfs_driver_ctx_t *ctx = WantedMalloc(sizeof(*ctx));
    if (driver == NULL || ctx == NULL) {
        WantedFree(driver);
        WantedFree(ctx);
        errno = ENOMEM;
        return NULL;
    }
    memset(driver, 0, sizeof(*driver));
    memset(ctx, 0, sizeof(*ctx));
    ctx->wakeFd = -1;
    ctx->listening = listening;

    int chan = BleL2capSockAttach(name, listening, ctx);
    if (chan < 0) {
        WantedFree(driver);
        WantedFree(ctx);
        errno = -chan;
        return NULL;
    }
    ctx->chan = (uint8_t)chan;

    driver->bytesId = *(const uint32_t *)id;
    driver->filetype = VFS_FILETYPE_SOCKET_STREAM;
    driver->ctx = ctx;
    driver->Destroy = _Destroy;
    driver->Open = _Open;
    driver->OpenAt = _OpenAt;
    driver->Close = _Close;
    driver->Read = _Read;
    driver->Write = _Write;
    driver->Stat = _Stat;
    driver->SockAccept = _SockAccept;
    driver->SockRecv = _SockRecv;
    driver->SockSend = _SockSend;
    driver->SockShutdown = _SockShutdown;
    driver->SetWake = _SetWake;
    driver->SetReady = _SetReady;
    driver->PollWatch = _PollWatch;
    driver->raisesReady = true;
    driver->Poll = _Poll;
    driver->SetFlags = _SetFlags;
    return driver;
}
