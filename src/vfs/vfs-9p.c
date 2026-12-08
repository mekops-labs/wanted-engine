/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>

#ifdef WANTED_9P_UNIX_TRANSPORT
#include <sys/un.h>
#endif

#include <vfs-drivers.h>
#include <vfs.h>

#include <debug_trace.h>
#include <wanted_malloc.h>
#include <wapp-burst.h>

#include <c9.h>

static const char id[] = {'S', 't', 'y', 'x'};

static int _Destroy(struct vfs_driver_t *d);
static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags);
static int _OpenAt(vfs_driver_ctx_t d, int fd, const char *path,
                   vfs_oflags_t flags);
static int _Close(vfs_driver_ctx_t d, int fd);
static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *stat);
static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte);
static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte);
static int _Seek(vfs_driver_ctx_t d, int fd, long off, vfs_whence_t whence,
                 long *pos);
static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed);
static int _Unlink(vfs_driver_ctx_t d, int fd, const char *path);

/* Negotiated 9P transport message size (the Tversion msize). Bounds the read
 * and write buffers; the size[4] length prefix counts within it. */
#define MSIZE 8192u

/* Bytes of an Rread message body preceding the payload: type[1] + tag[2] +
 * count[4]. The read data begins at this offset within rBuf. */
#define RREAD_HDR_LEN 7u

/* Largest read or write count: what fits one message after its header. */
#define IO_MAX (MSIZE - 24u)

/* Connection state, held as a bitmask in C9aux.flags. */
enum conn_state {
    CONN_ERROR = 0x1,        /* last response was an Rerror */
    CONN_ATTACHED = 0x2,     /* session established (Rattach received) */
    CONN_DISCONNECTED = 0x4, /* transport torn down */
};

/* Permission bits sent with Tcreate for a new regular file. */
#define CREATE_PERM 0644u

/* Per-mount open-file table: each 9P mount reserves this many fd slots. */
#define MAX_OPENED_FILES 10

/* Mount address grammar: "<scheme>://<rest>". The inet schemes take
 * "<host>:<port>"; the local scheme takes a filesystem socket path. */
#define SCHEME_SEP "://"
#define SCHEME_TCP "tcp"
#define SCHEME_UDP "udp"
#define SCHEME_UNIX "unix"

typedef struct C9aux {
    int f;
    int flags;
    uint8_t rBuf[MSIZE];
    size_t rCnt;
    uint8_t wBuf[MSIZE];
    size_t wOff;
    /* Copied out of the response callback's frame: c9proc hands the parsed
     * C9stat by pointer into its own stack, which is gone by the time _Stat
     * reads it. Only the scalars are read here. */
    C9stat lastStat;
    uint8_t haveStat;
    C9qid lastQid;
    int numqid;      /* qids in the last Rwalk */
    uint32_t wCnt;   /* bytes the last Rwrite accepted */
    uint8_t replied; /* a reply was parsed by the last proc() */
    C9ctx c;
    C9tag tag;
} C9aux;

typedef struct file_t {
    uint8_t opened;
    size_t currOff;
    vfs_filetype_t type;
} file_t;

struct vfs_driver_ctx_t {
    C9aux aux;
    file_t fildes[MAX_OPENED_FILES];
    char *conf;
};

static int findFirstClosedFd(vfs_driver_ctx_t d) {
    if (!d)
        return -EINVAL;

    for (int i = 0; i < MAX_OPENED_FILES; i++) {
        if (!d->fildes[i].opened) {
            return i;
        }
    }
    return -EMFILE;
}

/* Split a '/'-separated path into components for c9walk, which caps one walk at
 * C9maxpathel elements, so out holds that many plus c9walk's NULL terminator.
 * buf must be a writable copy. -ENAMETOOLONG when one walk cannot carry it. */
static int splitPath(char *buf, const char *out[C9maxpathel + 1]) {
    int n = 0;
    for (char *tok = strtok(buf, "/"); tok != NULL; tok = strtok(NULL, "/")) {
        if (n >= C9maxpathel)
            return -ENAMETOOLONG;
        out[n++] = tok;
    }
    out[n] = NULL;
    return n;
}

static vfs_filetype_t convert9pFiletype(C9qt t) {
    if (t & C9qtdir) {
        return VFS_FILETYPE_DIRECTORY;
    }
    if (t & C9qtfile) {
        return VFS_FILETYPE_CHARACTER_DEVICE;
    }
    return VFS_FILETYPE_REGULAR_FILE;
}

/* Close the transport after a failure; the session must be dialled again. */
static void dropLink(C9aux *a) {
    a->flags &= ~CONN_ATTACHED;
    if (a->f >= 0)
        close(a->f);
    a->f = -1;
    a->wOff = 0;
}

static int wrsend(C9aux *a) {
    uint32_t n;
    int w;

    if (a->f < 0) {
        a->wOff = 0;
        return -1;
    }
    for (n = 0; n < a->wOff; n += w) {
        WappBurstWaitBegin();
        w = write(a->f, a->wBuf + n, a->wOff - n);
        int saved = errno;
        WappBurstWaitEnd();
        if (w <= 0) {
            if (w < 0 && saved == EINTR) {
                w = 0;
                continue;
            }
            dropLink(a);
            return -1;
        }
    }
    a->wOff = 0;

    return 0;
}

/* Signature fixed by the C9ctx callback table. */
/* cppcheck-suppress constParameterCallback */
static uint8_t *ctxbegin(C9ctx *ctx, uint32_t size) {
    uint8_t *b;
    C9aux *a;

    a = ctx->aux;
    if (a->wOff + size > sizeof(a->wBuf)) {
        if (wrsend(a) != 0 || a->wOff + size > sizeof(a->wBuf))
            return NULL;
    }
    b = a->wBuf + a->wOff;
    a->wOff += size;

    return b;
}

static int ctxend(C9ctx *ctx) {
    (void)ctx;
    return 0;
}

/* Signature fixed by the C9ctx callback table. */
/* cppcheck-suppress constParameterCallback */
static uint8_t *ctxread(C9ctx *ctx, uint32_t size, int *err) {
    uint32_t n;
    int r;
    C9aux *a;

    a = ctx->aux;
    *err = 0;
    if (a->f < 0 || size > sizeof(a->rBuf)) {
        *err = -1;
        return NULL;
    }
    for (n = 0; n < size; n += r) {
        WappBurstWaitBegin();
        r = read(a->f, a->rBuf + n, size - n);
        int saved = errno;
        WappBurstWaitEnd();
        if (r <= 0) {
            if (r < 0 && saved == EINTR) {
                r = 0;
                continue;
            }
            /* EOF or an error: the peer is gone. */
            dropLink(a);
            *err = -1;
            return NULL;
        }
    }

    return a->rBuf;
}

__attribute__((format(printf, 1, 2))) static void ctxerror(const char *fmt,
                                                           ...) {
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* Connect to "<host>:<port>" with the socket type/protocol the scheme picked.
 */
static int dialInet(const char *hostPort, int socktype, int protocol) {
    struct addrinfo *r, *a,
        hint = {.ai_flags = AI_ADDRCONFIG, .ai_family = AF_UNSPEC, 0};
    char host[64];
    const char *colon;
    size_t hostLen;
    int f;

    hint.ai_socktype = socktype;
    hint.ai_protocol = protocol;

    if ((colon = strrchr(hostPort, ':')) == NULL || colon == hostPort) {
        DEBUG_TRACE("invalid 9p address (host/port): %s", hostPort);
        return -1;
    }
    hostLen = (size_t)(colon - hostPort);
    if (hostLen >= sizeof(host)) {
        DEBUG_TRACE("host name too large: %s", hostPort);
        return -1;
    }
    memcpy(host, hostPort, hostLen);
    host[hostLen] = '\0';

    WappBurstWaitBegin();
    int gai = getaddrinfo(host, colon + 1, &hint, &r);
    WappBurstWaitEnd();
    if (gai != 0) {
        return -1;
    }
    f = -1;
    for (a = r; a != NULL; a = a->ai_next) {
        if ((f = socket(a->ai_family, a->ai_socktype, a->ai_protocol)) < 0)
            continue;
        WappBurstWaitBegin();
        int rc = connect(f, a->ai_addr, a->ai_addrlen);
        WappBurstWaitEnd();
        if (rc == 0)
            break;
        close(f);
        f = -1;
    }
    freeaddrinfo(r);

    return f;
}

/* Connect to a driver server listening on a filesystem socket, so an on-box
 * server needs no loopback port; reachability is then the socket's own
 * permissions. Compiled in only where the platform offers local sockets. */
static int dialLocal(const char *path) {
#ifdef WANTED_9P_UNIX_TRANSPORT
    struct sockaddr_un addr;
    size_t pathLen = strlen(path);
    int f;

    if (pathLen == 0 || pathLen >= sizeof(addr.sun_path)) {
        DEBUG_TRACE("invalid 9p address (socket path): %s", path);
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, pathLen + 1);

    if ((f = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
        return -1;
    WappBurstWaitBegin();
    int rc = connect(f, (const struct sockaddr *)&addr, sizeof(addr));
    WappBurstWaitEnd();
    if (rc != 0) {
        close(f);
        return -1;
    }

    return f;
#else
    DEBUG_TRACE("9p local transport unavailable on this target: %s", path);
    (void)path;
    return -1;
#endif
}

static int dial(const char *s) {
    const char *sep, *rest;
    size_t schemeLen;

    if ((sep = strstr(s, SCHEME_SEP)) == NULL) {
        DEBUG_TRACE("invalid 9p address (no scheme): %s", s);
        return -1;
    }
    schemeLen = (size_t)(sep - s);
    rest = sep + strlen(SCHEME_SEP);

    if (schemeLen == strlen(SCHEME_TCP) &&
        strncmp(s, SCHEME_TCP, schemeLen) == 0)
        return dialInet(rest, SOCK_STREAM, IPPROTO_TCP);
    if (schemeLen == strlen(SCHEME_UDP) &&
        strncmp(s, SCHEME_UDP, schemeLen) == 0)
        return dialInet(rest, SOCK_DGRAM, IPPROTO_UDP);
    if (schemeLen == strlen(SCHEME_UNIX) &&
        strncmp(s, SCHEME_UNIX, schemeLen) == 0)
        return dialLocal(rest);

    DEBUG_TRACE("invalid 9p address (scheme): %s", s);
    return -1;
}

static void ctxprocR(C9ctx *ctx, C9r *r) {
    C9aux *a;
    C9tag tag;

    a = ctx->aux;
    a->replied = 1;
    switch (r->type) {
    case Rversion:
        DEBUG_TRACE("Rversion");
        c9attach(ctx, &tag, 0, C9nofid, "none", NULL);
        a->tag = tag;
        break;

    case Rattach:
        DEBUG_TRACE("Rattach");
        a->flags |= CONN_ATTACHED;
        break;

    case Rwalk:
        DEBUG_TRACE("Rwalk: %d", r->numqid);
        a->numqid = r->numqid;
        break;

    case Rwrite:
        DEBUG_TRACE("Rwrite: %lu", (unsigned long)r->write.size);
        a->wCnt = r->write.size;
        break;

    case Rread:
        DEBUG_TRACE("Rread: %lu", r->read.size);
        a->rCnt = r->read.size;
        break;
    case Rstat:
        DEBUG_TRACE("Rstat");
        a->lastStat = r->stat;
        a->haveStat = 1;
        break;
    case Ropen:
        DEBUG_TRACE("Ropen");
        a->lastQid = r->qid[0];
        break;

    case Rcreate:
        DEBUG_TRACE("Rcreate");
        a->lastQid = r->qid[0];
        break;

    case Rclunk:
        DEBUG_TRACE("Rclunk");
        break;

    case Rerror:
        DEBUG_TRACE("Rerror: %s", r->error);
        a->flags |= CONN_ERROR;
        break;

    default:
        break;
    }
}

static C9aux *srv(const char *s, struct vfs_driver_ctx_t *ctx) {
    int f;
    C9aux *c;

    c = &ctx->aux;

    if ((f = dial(s)) < 0)
        return NULL;

    c->f = f;
    c->c.read = ctxread;
    c->c.begin = ctxbegin;
    c->c.end = ctxend;
    c->c.error = ctxerror;
    c->c.aux = c;

    return c;
}

static C9aux *start(vfs_driver_ctx_t ctx) {
    C9aux *a = NULL;
    C9tag tag;
    int i;

    for (i = 0; i < 10; i++) {
        if ((a = srv(ctx->conf, ctx)) != NULL) {
            a->c.r = ctxprocR;
            if (c9version(&a->c, &tag, MSIZE) != 0 || wrsend(a) != 0) {
                dropLink(a);
                return NULL;
            }
            return a;
        }
        WappBurstWaitBegin();
        sleep(1);
        WappBurstWaitEnd();
    }

    if (a == NULL)
        return NULL;

    return a;
}

static int proc(C9aux *a) {
    struct timeval t;
    fd_set r, e;
    C9ctx *ctx;

    if (a->f < 0)
        return -1;
    FD_ZERO(&r);
    FD_SET(a->f, &r);
    FD_ZERO(&e);
    FD_SET(a->f, &e);
    memset(&t, 0, sizeof(t));
    t.tv_sec = 10;
    for (;;) {
        errno = 0;
        WappBurstWaitBegin();
        int sel = select(a->f + 1, &r, NULL, &e, &t);
        int saved = errno;
        WappBurstWaitEnd();
        if (sel < 0 || FD_ISSET(a->f, &e)) {
            if (saved == EINTR)
                continue;
            return -1;
        }
        break;
    }

    if (!FD_ISSET(a->f, &r))
        return -1;

    ctx = &a->c;
    a->replied = 0;
    /* ctxprocR sets replied from inside c9proc. */
    /* cppcheck-suppress knownConditionTrueFalse */
    if (c9proc(ctx) != 0 || !a->replied)
        return -1;

    return 0;
}

vfs_driver_t *Vfs9PInit(const wapp_t *wapp, const char *opt) {
    vfs_driver_t *driver;
    (void)wapp;

    driver = (vfs_driver_t *)WantedMalloc(sizeof(vfs_driver_t));
    if (NULL == driver) {
        DEBUG_TRACE("can't allocate memory");
        return NULL;
    }
    /* Zero first: an unassigned vtable slot would otherwise hold heap
     * garbage, which the caller reads as a function to call. */
    memset(driver, 0, sizeof(*driver));

    driver->ctx = (struct vfs_driver_ctx_t *)WantedMalloc(
        sizeof(struct vfs_driver_ctx_t));
    if (NULL == driver->ctx) {
        DEBUG_TRACE("can't allocate memory");
        WantedFree(driver);
        return NULL;
    }

    memset(driver->ctx, 0, sizeof(struct vfs_driver_ctx_t));
    driver->ctx->aux.f = -1; /* no transport until the first open */

    driver->ctx->conf = (char *)WantedMalloc(strlen(opt) + 1);
    if (NULL == driver->ctx->conf) {
        DEBUG_TRACE("can't allocate memory");
        WantedFree(driver->ctx);
        WantedFree(driver);
        return NULL;
    }

    memcpy(driver->ctx->conf, opt, strlen(opt) + 1);

    driver->bytesId = *(uint32_t *)(id);
    driver->filetype = VFS_FILETYPE_DIRECTORY;
    driver->Destroy = _Destroy;
    driver->Open = _Open;
    driver->OpenAt = _OpenAt;
    driver->Close = _Close;
    driver->Stat = _Stat;
    driver->Read = _Read;
    driver->Write = _Write;
    driver->Seek = _Seek;
    driver->ReadDir = _ReadDir;
    driver->Unlink = _Unlink;

    return driver;
}

static int _Destroy(struct vfs_driver_t *d) {
    DEBUG_TRACE("9p Destroy");

    C9aux *a = &d->ctx->aux;

    if (a->flags & CONN_ATTACHED) {
        c9clunk(&a->c, &a->tag, 0);
        wrsend(a);
    }
    dropLink(a);

    WantedFree(d->ctx->conf);
    WantedFree(d->ctx);
    WantedFree(d);

    return 0;
}

/* Drop the session and every open file: a reply that comes late must not be
 * taken as the answer to a later request. */
static void teardown(vfs_driver_ctx_t d) {
    dropLink(&d->aux);
    d->aux.flags = 0;
    for (int i = 0; i < MAX_OPENED_FILES; i++)
        d->fildes[i].opened = 0;
}

/* Send the queued request and wait for its reply. Returns 0, -EIO on an
 * Rerror, or -ENOTCONN when the link failed and the session was dropped. */
static int exchange(vfs_driver_ctx_t d) {
    C9aux *a = &d->aux;

    if (!(a->flags & CONN_ATTACHED) || a->f < 0) {
        a->wOff = 0;
        return -ENOTCONN;
    }
    a->flags &= ~CONN_ERROR;
    if (wrsend(a) != 0 || proc(a) != 0) {
        teardown(d);
        return -ENOTCONN;
    }
    if (a->flags & CONN_ERROR) {
        a->flags &= ~CONN_ERROR;
        return -EIO;
    }
    return 0;
}

static void clunkFid(vfs_driver_ctx_t d, int fd) {
    if (c9clunk(&d->aux.c, &d->aux.tag, fd) == 0)
        (void)exchange(d);
}

/* Walk fid 0 to fd along the n names of p. A walk that stops short creates no
 * fid on the server and is -ENOENT; an Rerror is -EIO. */
static int walkTo(vfs_driver_ctx_t d, int fd, const char *p[C9maxpathel + 1],
                  int n) {
    C9aux *a = &d->aux;
    int rc;

    a->numqid = -1;
    if (c9walk(&a->c, &a->tag, 0, fd, p) != 0)
        return -EIO;
    if ((rc = exchange(d)) != 0)
        return rc;
    return a->numqid == n ? 0 : -ENOENT;
}

static C9mode openMode(vfs_oflags_t flags) {
    unsigned mode = C9read;

    if (flags & VFS_O_RDWR)
        mode = C9rdwr;
    else if (flags & VFS_O_WRONLY)
        mode = C9write;
    if ((flags & VFS_O_TRUNC) && mode != C9read)
        mode |= C9trunc;

    /* c9 takes the 9P mode byte, flag bits included, as a C9mode. */
    /* NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange) */
    return (C9mode)mode;
}

/* Create p[n-1] in its parent directory; fd then holds the new open file. */
static int createFile(vfs_driver_ctx_t d, int fd,
                      const char *p[C9maxpathel + 1], int n,
                      vfs_oflags_t flags) {
    C9aux *a = &d->aux;
    const char *name = p[n - 1];
    int rc;

    p[n - 1] = NULL;
    if (walkTo(d, fd, p, n - 1) != 0)
        return -EIO;
    if (c9create(&a->c, &a->tag, fd, name, CREATE_PERM,
                 openMode(flags & ~VFS_O_TRUNC)) != 0) {
        clunkFid(d, fd);
        return -EIO;
    }
    if ((rc = exchange(d)) != 0) {
        if (rc != -ENOTCONN)
            clunkFid(d, fd);
        return -EIO;
    }

    return 0;
}

static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags) {
    C9aux *a = &d->aux;

    const char *p[C9maxpathel + 1] = {NULL};
    char buf[strlen(path) + 1];
    int newFd, rc;

    memcpy(buf, path, strlen(path) + 1);

    int n = splitPath(buf, p);
    if (n < 0)
        return -ENAMETOOLONG;

    // version/auth/attach
    DEBUG_TRACE("9p Open: %s", path);

    if (!(a->flags & CONN_ATTACHED)) {
        if (start(d) == NULL) {
            return -EAGAIN;
        }

        while (proc(a) == 0 && wrsend(a) == 0) {
            if (a->flags & CONN_ATTACHED)
                break;
        }
        if (!(a->flags & CONN_ATTACHED)) {
            teardown(d);
            return -EIO;
        }

        d->fildes[0].opened = 0;
    }

    if (!d->fildes[0].opened) {
        if (c9open(&a->c, &a->tag, 0, C9read) != 0 || exchange(d) != 0)
            return -EIO;

        d->fildes[0].opened = 1;
        d->fildes[0].currOff = 0;
        d->fildes[0].type = convert9pFiletype(a->lastQid.type);
    }

    if (memcmp(path, "/", 2) == 0) {
        return 0;
    }

    newFd = findFirstClosedFd(d);
    if (newFd < 0)
        return newFd;

    bool created = false;
    rc = walkTo(d, newFd, p, n);
    if (rc == -ENOTCONN)
        return -EIO;
    if (rc != 0) {
        if (!(flags & VFS_O_CREAT) || n == 0)
            return -EIO;
        rc = createFile(d, newFd, p, n, flags);
        if (rc != 0)
            return rc;
        created = true;
    } else if ((flags & (VFS_O_CREAT | VFS_O_EXCL)) ==
               (VFS_O_CREAT | VFS_O_EXCL)) {
        clunkFid(d, newFd);
        return -EEXIST;
    }

    if (!created) {
        if (c9open(&a->c, &a->tag, newFd, openMode(flags)) != 0) {
            clunkFid(d, newFd);
            return -EIO;
        }
        if ((rc = exchange(d)) != 0) {
            if (rc != -ENOTCONN)
                clunkFid(d, newFd);
            return -EIO;
        }
    }

    d->fildes[newFd].opened = 1;
    d->fildes[newFd].currOff = 0;
    d->fildes[newFd].type = convert9pFiletype(a->lastQid.type);

    return newFd;
}

static int _OpenAt(vfs_driver_ctx_t d, int fd, const char *path,
                   vfs_oflags_t flags) {
    (void)d;
    (void)flags;
    (void)fd;
    (void)path;
    /* The VFS core dispatches OpenAt only to PLATFORM-type parent fds, and a
     * 9P mount resolves relative paths through the router, which calls Open.
     * This slot is never reached, so reject rather than fake success. */
    return -ENOTSUP;
}

static int _Close(vfs_driver_ctx_t d, int fd) {
    C9aux *a = &d->aux;
    // close
    DEBUG_TRACE("9p Close: %d", fd);

    if (fd >= MAX_OPENED_FILES || fd < 0)
        return -EBADF;

    if (fd == 0)
        return 0;
    if (!d->fildes[fd].opened)
        return -EBADF;
    if (c9clunk(&a->c, &a->tag, fd) == 0)
        (void)exchange(d);
    d->fildes[fd].opened = 0;

    return 0;
}

static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *stat) {
    C9stat *s;
    C9aux *a = &d->aux;

    // stat
    DEBUG_TRACE("9p Stat: %d", fd);

    if (fd >= MAX_OPENED_FILES || fd < 0)
        return -EBADF;

    a->haveStat = 0;
    if (c9stat(&a->c, &a->tag, fd) != 0 || exchange(d) != 0)
        return -EIO;

    if (!a->haveStat)
        return -EIO;
    s = &a->lastStat;

    stat->dev = *(uint32_t *)(id);
    stat->ino = s->qid.path;
    stat->filetype = convert9pFiletype(s->qid.type);
    ;
    stat->nlink = 0;
    stat->size = (uint32_t)s->size;
    stat->atim = s->atime;
    stat->ctim = 0;
    stat->mtim = s->mtime;
    stat->oflags = 0;

    return 0;
}
static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte) {
    C9aux *a = &d->aux;
    size_t r;
    const uint8_t *b;

    // read
    DEBUG_TRACE("9p Read: %d, %zu", fd, nbyte);

    if (fd >= MAX_OPENED_FILES || fd < 0)
        return -EBADF;

    if (d->fildes[fd].type == VFS_FILETYPE_DIRECTORY) {
        return -EISDIR;
    }

    if (nbyte > IO_MAX)
        nbyte = IO_MAX;
    if (c9read(&a->c, &a->tag, fd, d->fildes[fd].currOff, nbyte) != 0 ||
        exchange(d) != 0)
        return -EIO;

    r = a->rCnt;
    if (r > nbyte)
        return -EIO; /* more than asked for: a broken or hostile server */
    b = &a->rBuf[RREAD_HDR_LEN];

    memcpy(buf, b, r);

    d->fildes[fd].currOff += r;

    return r;
}

static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte) {
    C9aux *a = &d->aux;

    // write
    DEBUG_TRACE("9p Write: %d, %zu", fd, nbyte);

    if (fd >= MAX_OPENED_FILES || fd < 0)
        return -EBADF;

    if (d->fildes[fd].type == VFS_FILETYPE_DIRECTORY) {
        return -EISDIR;
    }

    if (nbyte > IO_MAX)
        nbyte = IO_MAX;
    a->wCnt = 0;
    if (c9write(&a->c, &a->tag, fd, d->fildes[fd].currOff, buf, nbyte) != 0 ||
        exchange(d) != 0)
        return -EIO;
    if (a->wCnt > nbyte)
        return -EIO;

    d->fildes[fd].currOff += a->wCnt;

    return (int)a->wCnt;
}

static int _Seek(vfs_driver_ctx_t d, int fd, long off, vfs_whence_t whence,
                 long *pos) {
    DEBUG_TRACE("9p Seek: %d, %ld (%u)", fd, off, whence);

    if (fd >= MAX_OPENED_FILES || fd < 0)
        return -EBADF;

    switch (whence) {
    case VFS_SEEK_SET:
        d->fildes[fd].currOff = off;
        break;
    case VFS_SEEK_CUR:
        d->fildes[fd].currOff += off;
        break;
    case VFS_SEEK_END:
        break;
    default:
        return -EINVAL;
    }

    *pos = d->fildes[fd].currOff;

    return 0;
}

static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed) {
    C9aux *a = &d->aux;
    C9stat s = {0};
    uint8_t *b;
    uint32_t sz;
    size_t used = 0;
    uint64_t off = *cookie;
    /* The offset the next call starts from. It advances only over an entry
     * that reached the buffer, so one that did not fit is served next. */
    uint64_t next = off;
    bool full = false;
    vfs_dirent_t dir = {0};

    // read and parse dir entry
    DEBUG_TRACE("9p ReadDir: %d, %zu", fd, bufLen);

    if (fd >= MAX_OPENED_FILES || fd < 0)
        return -EBADF;

    do {
        if (c9read(&a->c, &a->tag, fd, off, IO_MAX) != 0 || exchange(d) != 0)
            return -EIO;
        if (a->rCnt < 7)
            break;
        b = &a->rBuf[RREAD_HDR_LEN];
        sz = a->rCnt;

        const uint8_t *chunk = b;
        uint64_t chunkOff = off;
        off += a->rCnt;

        while (sz > 0 && c9parsedir(&a->c, &s, &b, &sz) == 0) {
            /* c9parsedir leaves `b` past this entry, thus the offset of the
             * one after it. */
            uint64_t entryEnd = chunkOff + (uint64_t)(b - chunk);

            dir.d_ino = s.qid.path;
            dir.d_type = convert9pFiletype(s.qid.type);
            dir.d_namlen = strnlen(s.name, CONFIG_WANTED_MAX_PATH_LEN);
            dir.d_next = entryEnd;

            /* Report only the bytes written to `buf`; claiming the whole
             * buffer would have a reader parse bytes this never wrote as
             * an entry, following its length and cookie into nothing. */
            if (used + sizeof(dir) + dir.d_namlen > bufLen) {
                full = true;
                break;
            }
            memcpy((char *)buf + used, &dir, sizeof(dir));
            memcpy((char *)buf + sizeof(dir) + used, s.name, dir.d_namlen);

            used += sizeof(dir) + dir.d_namlen;
            next = entryEnd;
        }
    } while (!full && a->rCnt != 0);

    *bufUsed = used;
    *cookie = next;

    return 0;
}

static int _Unlink(vfs_driver_ctx_t d, int fd, const char *path) {
    C9aux *a = &d->aux;

    DEBUG_TRACE("9p Unlink: %d, %s", fd, path);
    /* A mount gets fd -1 and a path from its root. */
    (void)fd;

    const char *p[C9maxpathel + 1] = {NULL};
    char buf[strlen(path) + 1];

    memcpy(buf, path, strlen(path) + 1);

    int n = splitPath(buf, p);
    if (n < 0)
        return -ENAMETOOLONG;
    if (n == 0)
        return -EINVAL;
    if (!(a->flags & CONN_ATTACHED))
        return -EIO;

    int newFd = findFirstClosedFd(d);
    if (newFd < 0)
        return newFd;

    if (walkTo(d, newFd, p, n) != 0)
        return -EIO;
    /* Tremove clunks the fid whether or not the file goes. */
    if (c9remove(&a->c, &a->tag, newFd) != 0) {
        clunkFid(d, newFd);
        return -EIO;
    }
    if (exchange(d) != 0)
        return -EIO;

    return 0;
}
