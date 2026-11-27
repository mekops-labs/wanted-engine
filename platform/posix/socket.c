/* SPDX-License-Identifier: Apache-2.0 */

/* Shared POSIX BSD sockets. TLS needs SECURE_SOCKETS; AF_UNIX needs
 * WANTED_SOCKET_UNIX_TRANSPORT. Targets without either reject that type. */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#ifdef WANTED_SOCKET_UNIX_TRANSPORT
#include <sys/stat.h>
#include <sys/un.h>
#endif

#include <debug_trace.h>
#include <vfs-drivers.h>
#include <wanted_malloc.h>
#include <wapp-burst.h>
#if SECURE_SOCKETS
#include <network.h>
#endif

struct netCtx {
#if SECURE_SOCKETS
    void *ssl;
    void *sslCtx;
    bool secure;
#endif
    int socket;
    bool isSerial; /* plain device fd: read()/write(), not recv()/send() */
    bool isUnix;   /* AF_UNIX: PlatformNetConnect/Listen take a filesystem
                    * path in place of a hostname, no port. */
    bool dgram;
    /* Datagram peer, learned from the last recvfrom() on a bound socket: the
     * VFS carries no address alongside a payload, so a bound datagram socket
     * answers whoever it last heard from. */
    bool hasPeer;
    struct sockaddr_in peer;
};

struct netCtx *PlatformNetOpen(int socket_type) {
    int sock;
    int type;
    int family = AF_INET;
    bool isUnix = false;

    struct netCtx *netCtx;

    if (socket_type == VFS_SKT_SERIAL) {
        /* The device path isn't known until PlatformNetConnect; defer the
         * real open() there. */
        netCtx = WantedMalloc(sizeof(struct netCtx));
        if (netCtx == NULL) {
            return NULL;
        }
        memset(netCtx, 0, sizeof(struct netCtx));
        netCtx->socket = -1;
        netCtx->isSerial = true;
        return netCtx;
    }

    switch (socket_type) {
    case VFS_SKT_TCP:
        type = SOCK_STREAM;
        break;
    case VFS_SKT_UDP:
        type = SOCK_DGRAM;
        break;
#if SECURE_SOCKETS
    case VFS_SKT_STCP:
        type = SOCK_STREAM;
        break;
    case VFS_SKT_SUDP:
        type = SOCK_DGRAM;
        break;
#else
    case VFS_SKT_STCP:
    case VFS_SKT_SUDP:
        /* Secure sockets require TLS. */
        DEBUG_TRACE("not implemented");
        return NULL;
#endif
#ifdef WANTED_SOCKET_UNIX_TRANSPORT
    case VFS_SKT_UNIX:
        type = SOCK_STREAM;
        family = AF_UNIX;
        isUnix = true;
        break;
#endif
    default:
        return NULL;
    }

    if ((sock = socket(family, type, 0)) < 0) {
        return NULL;
    }

    netCtx = WantedMalloc(sizeof(struct netCtx));
    if (netCtx == NULL) {
        close(sock);
        return NULL;
    }
    memset(netCtx, 0, sizeof(struct netCtx));

    netCtx->socket = sock;
    netCtx->dgram = (type == SOCK_DGRAM);
    netCtx->isUnix = isUnix;
#if SECURE_SOCKETS
    if (socket_type == VFS_SKT_STCP || socket_type == VFS_SKT_SUDP) {
        netCtx->secure = true;
    }
#endif

    return netCtx;
}

int PlatformNetFree(struct netCtx *c) {
    if (c == NULL) {
        return -EINVAL;
    }

    WantedFree(c);

    return 0;
}

/* Put a termios into raw mode: no input translation or flow control, no output
 * post-processing, no canonical buffering, echo or signal generation, 8-bit
 * characters with no parity. Every flag used here is POSIX. */
static void makeRaw(struct termios *t) {
    t->c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR |
                              IGNCR | ICRNL | IXON);
    t->c_oflag &= ~(tcflag_t)OPOST;
    t->c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    t->c_cflag |= (tcflag_t)CS8;
}

/* A dropped SYN leaves a plain blocking connect() waiting on the TCP stack's
 * own retransmit schedule, which on some stacks runs well past a minute —
 * long enough to read as a hang, not a slow connect. Bounded here instead. */
#define NET_CONNECT_TIMEOUT_S 10

/* Non-blocking connect, then select() bounded by NET_CONNECT_TIMEOUT_S;
 * SO_ERROR distinguishes success from a failure select() alone cannot see.
 * Restores blocking mode before returning — PlatformNetRecv/Send assume it. */
static int connectWithTimeout(int sock, const struct sockaddr *addr,
                              socklen_t addrlen) {
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0)
        return -errno;
    if (fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0)
        return -errno;

    int err = 0;
    if (connect(sock, addr, addrlen) != 0) {
        if (errno != EINPROGRESS) {
            err = errno;
            goto out;
        }

        fd_set w;
        FD_ZERO(&w);
        FD_SET(sock, &w);
        struct timeval tv = {.tv_sec = NET_CONNECT_TIMEOUT_S, .tv_usec = 0};

        int ready = select(sock + 1, NULL, &w, NULL, &tv);
        if (ready < 0) {
            err = errno;
            goto out;
        }
        if (ready == 0) {
            err = ETIMEDOUT;
            goto out;
        }

        socklen_t errLen = sizeof(err);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &errLen) != 0) {
            err = errno;
            goto out;
        }
    }

out:
    /* Restored even on failure: the caller closes this socket regardless,
     * and a future reuse of the fd should not inherit O_NONBLOCK. */
    (void)fcntl(sock, F_SETFL, flags);
    return -err;
}

int PlatformNetConnect(struct netCtx *c, const char *hostname, uint16_t port) {
    const struct hostent *host;
    struct sockaddr_in addr;

    if (NULL == c) {
        return -EINVAL;
    }

    if (c->isSerial) {
        (void)port;
        int fd = open(hostname, O_RDWR | O_NOCTTY);
        if (fd < 0) {
            return -errno;
        }

        /* A serial:// socket is opened fresh for every request/response round,
         * so put the line into raw mode and flush the RX buffer: a late or
         * partially-drained previous response would desync the next fetch. */
        struct termios tio;
        if (tcgetattr(fd, &tio) == 0) {
            makeRaw(&tio);
            tio.c_cc[VMIN] = 1;
            tio.c_cc[VTIME] = 0;
            (void)tcsetattr(fd, TCSANOW, &tio);
        }
        (void)tcflush(fd, TCIFLUSH);

        c->socket = fd;
        return 0;
    }

#ifdef WANTED_SOCKET_UNIX_TRANSPORT
    if (c->isUnix) {
        (void)port;
        struct sockaddr_un uaddr;
        size_t pathLen = strlen(hostname);

        if (pathLen == 0 || pathLen >= sizeof(uaddr.sun_path)) {
            if (c->socket >= 0) {
                close(c->socket);
                c->socket = -1;
            }
            return -EINVAL;
        }

        memset(&uaddr, 0, sizeof(uaddr));
        uaddr.sun_family = AF_UNIX;
        memcpy(uaddr.sun_path, hostname, pathLen + 1);

        int rc = connectWithTimeout(c->socket, (struct sockaddr *)&uaddr,
                                    sizeof(uaddr));
        if (rc != 0) {
            if (c->socket >= 0) {
                close(c->socket);
                c->socket = -1;
            }
            return rc;
        }

        return 0;
    }
#endif

    if ((host = gethostbyname(hostname)) == NULL) {
        if (c->socket >= 0) {
            close(c->socket);
            c->socket = -1;
        }
        return -EINVAL;
    }

    memset(&addr, 0, sizeof(addr));

    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    memcpy(&addr.sin_addr.s_addr, host->h_addr, sizeof(addr.sin_addr.s_addr));

    int rc =
        connectWithTimeout(c->socket, (struct sockaddr *)&addr, sizeof(addr));
    if (rc != 0) {
        if (c->socket >= 0) {
            close(c->socket);
            c->socket = -1;
        }
        return rc;
    }

#if SECURE_SOCKETS
    /* Initialize secure connection */
    if (c->secure) {
        if ((c->sslCtx = TLSInitCtx()) == NULL) {
            if (c->socket >= 0) {
                close(c->socket);
                c->socket = -1;
            }
            return -ENOMEM;
        }

        if ((c->ssl = TLSOpenConnection(c->sslCtx, c->socket)) == NULL) {
            TLSFreeCtx(c->sslCtx);
            if (c->socket >= 0) {
                close(c->socket);
                c->socket = -1;
            }
            return -ECONNREFUSED;
        }
    }
#endif

    return 0;
}

int PlatformNetLocalAddr(struct netCtx *c, char *buf, size_t buflen) {
    if (c == NULL || buf == NULL) {
        return -EINVAL;
    }
    if (c->isSerial
#ifdef WANTED_SOCKET_UNIX_TRANSPORT
        || c->isUnix
#endif
    ) {
        return -ENOTSUP;
    }
    if (c->socket < 0) {
        return -ENOTCONN;
    }

    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(c->socket, (struct sockaddr *)&addr, &len) != 0) {
        return -errno;
    }

    char ip[INET_ADDRSTRLEN];
    if (inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip)) == NULL) {
        return -errno;
    }

    int n = snprintf(buf, buflen, "%s:%u", ip, (unsigned)ntohs(addr.sin_port));
    if (n < 0 || (size_t)n >= buflen) {
        return -ENOBUFS;
    }
    return n;
}

#ifdef WANTED_SOCKET_UNIX_TRANSPORT
/* True for a socket file no process serves: connect() to one answers
 * ECONNREFUSED. Anything else at the path is left alone. */
static bool unixBindPathIsStale(const char *path, bool dgram) {
    struct sockaddr_un uaddr;
    struct stat st;
    size_t pathLen = strlen(path);
    int probe;
    bool stale;

    if (pathLen >= sizeof(uaddr.sun_path)) {
        return false;
    }

    if (stat(path, &st) != 0) {
        return false;
    }

    if (!S_ISSOCK(st.st_mode)) {
        return false;
    }

    probe = socket(AF_UNIX, dgram ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (probe < 0) {
        return false;
    }

    memset(&uaddr, 0, sizeof(uaddr));
    uaddr.sun_family = AF_UNIX;
    memcpy(uaddr.sun_path, path, pathLen + 1);

    errno = 0;
    stale = connect(probe, (struct sockaddr *)&uaddr, sizeof(uaddr)) != 0 &&
            errno == ECONNREFUSED;
    close(probe);
    return stale;
}
#endif

int PlatformNetListen(struct netCtx *c, const char *bindAddr, uint16_t port,
                      int backlog) {
    const struct hostent *host;
    struct sockaddr_in addr;
    int on = 1;

    if (NULL == c || NULL == bindAddr) {
        return -EINVAL;
    }

    if (c->isSerial) {
        return -ENOTSUP;
    }

#if SECURE_SOCKETS
    if (c->secure) {
        /* A TLS server needs a certificate and a private key, and nothing
         * supplies them. */
        return -ENOTSUP;
    }
#endif

#ifdef WANTED_SOCKET_UNIX_TRANSPORT
    if (c->isUnix) {
        (void)port;
        struct sockaddr_un uaddr;
        size_t pathLen = strlen(bindAddr);

        if (pathLen == 0 || pathLen >= sizeof(uaddr.sun_path)) {
            return -EINVAL;
        }

        memset(&uaddr, 0, sizeof(uaddr));
        uaddr.sun_family = AF_UNIX;
        memcpy(uaddr.sun_path, bindAddr, pathLen + 1);

        /* A stale socket file from a previous run must go, or bind() fails
         * with EADDRINUSE even though nothing is listening on it. A served
         * one stays: removing it would cut off whoever answers there. */
        if (unixBindPathIsStale(bindAddr, c->dgram)) {
            (void)unlink(bindAddr);
        }

        if (bind(c->socket, (struct sockaddr *)&uaddr, sizeof(uaddr)) != 0) {
            return -errno;
        }

        if (c->dgram) {
            return 0;
        }

        if (listen(c->socket, backlog) != 0) {
            return -errno;
        }

        return 0;
    }
#endif

    if ((host = gethostbyname(bindAddr)) == NULL) {
        return -EINVAL;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    memcpy(&addr.sin_addr.s_addr, host->h_addr, sizeof(addr.sin_addr.s_addr));

    /* Rebind straight after a restart rather than waiting out TIME_WAIT. */
    (void)setsockopt(c->socket, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

    if (bind(c->socket, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        return -errno;
    }

    if (c->dgram) {
        return 0;
    }

    if (listen(c->socket, backlog) != 0) {
        return -errno;
    }

    return 0;
}

static int netWaitReadable(struct netCtx *c, int wakeFd, int64_t timeout_ns) {
    fd_set r;
    int high;

    if (NULL == c) {
        return -EINVAL;
    }
    if (wakeFd < 0 && timeout_ns < 0) {
        /* No wake descriptor: the call below blocks and a signal ends it. */
        return 0;
    }

    struct timeval tv;
    if (timeout_ns >= 0) {
        tv.tv_sec = (time_t)(timeout_ns / 1000000000);
        tv.tv_usec = (suseconds_t)((timeout_ns % 1000000000) / 1000);
    }

    high = c->socket;
    if (wakeFd > high) {
        high = wakeFd;
    }

    for (;;) {
        FD_ZERO(&r);
        FD_SET(c->socket, &r);
        if (wakeFd >= 0) {
            FD_SET(wakeFd, &r);
        }

        int ready =
            select(high + 1, &r, NULL, NULL, timeout_ns >= 0 ? &tv : NULL);
        if (ready < 0) {
            if (errno == EINTR) {
                return -EINTR;
            }
            return -errno;
        }
        if (ready == 0) {
            return -EAGAIN;
        }
        /* The wake first: a stop outranks a connection that also arrived. */
        if (wakeFd >= 0 && FD_ISSET(wakeFd, &r)) {
            return -EINTR;
        }
        if (FD_ISSET(c->socket, &r)) {
            return 0;
        }
    }
}

int PlatformNetWaitReadable(struct netCtx *c, int wakeFd, int64_t timeout_ns) {
    WappBurstWaitBegin();
    int rc = netWaitReadable(c, wakeFd, timeout_ns);
    WappBurstWaitEnd();
    return rc;
}

int PlatformNetPoll(struct netCtx *c, bool *readable, bool *writable,
                    bool *hangup) {
    fd_set r;
    fd_set w;
    struct timeval tv = {0, 0};

    if (NULL == c || NULL == readable || NULL == writable || NULL == hangup) {
        return -EINVAL;
    }
    *readable = false;
    *writable = false;
    *hangup = false;

#if SECURE_SOCKETS
    if (c->secure && TLSPending(c->ssl) > 0) {
        *readable = true;
    }
#endif

    FD_ZERO(&r);
    FD_ZERO(&w);
    FD_SET(c->socket, &r);
    FD_SET(c->socket, &w);
    if (select(c->socket + 1, &r, &w, NULL, &tv) < 0) {
        return errno == EINTR ? -EINTR : -errno;
    }
    *readable = *readable || FD_ISSET(c->socket, &r);
    *writable = FD_ISSET(c->socket, &w);

#ifdef MSG_DONTWAIT
    /* A readable stream with nothing to peek is a closed peer. A listener
     * fails the peek, which leaves hangup unset. */
    if (FD_ISSET(c->socket, &r) && !c->dgram && !c->isSerial) {
        char b;
        if (recv(c->socket, &b, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
            *hangup = true;
        }
    }
#endif
    return 0;
}

int PlatformNetAccept(struct netCtx *c, struct netCtx **out) {
    struct netCtx *conn;
    int newFd;

    if (NULL == c || NULL == out) {
        return -EINVAL;
    }

    if (c->isSerial || c->dgram) {
        /* Neither a device fd nor a datagram socket has an accept queue. */
        return -ENOTSUP;
    }

    if ((newFd = accept(c->socket, NULL, NULL)) < 0) {
        return -errno;
    }

    conn = WantedMalloc(sizeof(struct netCtx));
    if (conn == NULL) {
        close(newFd);
        return -ENOMEM;
    }
    memset(conn, 0, sizeof(struct netCtx));
    conn->socket = newFd;

    *out = conn;
    return 0;
}

int PlatformNetClose(struct netCtx *c) {
    if (NULL == c) {
        return -EINVAL;
    }

#if SECURE_SOCKETS
    if (c->secure) {
        TLSShutdown(c->ssl);
        TLSFree(c->ssl);
        c->ssl = NULL;
        TLSFreeCtx(c->sslCtx);
        c->sslCtx = NULL;
    }
#endif

    if (c->socket >= 0) {
        close(c->socket);
        c->socket = -1;
    }

    return 0;
}

int PlatformNetRecv(struct netCtx *c, void *buf, size_t nbyte, int flags) {
    int ret;

    if (NULL == c) {
        return -EINVAL;
    }

    if (c->isSerial) {
        (void)flags;
        if ((ret = (int)read(c->socket, buf, nbyte)) < 0) {
            return -errno;
        }
        return ret;
    }

#if SECURE_SOCKETS
    if (c->secure) {
        if ((ret = TLSRead(c->ssl, buf, nbyte)) < 0) {
            return -EIO;
        }
        return ret;
    }
#endif
    if (c->dgram) {
        struct sockaddr_in from;
        socklen_t fromLen = sizeof(from);
        ret = (int)recvfrom(c->socket, buf, nbyte, flags,
                            (struct sockaddr *)&from, &fromLen);
        if (ret < 0) {
            return -errno;
        }
        if (fromLen == sizeof(from)) {
            c->peer = from;
            c->hasPeer = true;
        }
        return ret;
    }

    if ((ret = recv(c->socket, buf, nbyte, flags)) < 0) {
        return -errno;
    }
    return ret;
}

int PlatformNetSend(struct netCtx *c, const void *buf, size_t nbyte,
                    int flags) {
    int ret;

    if (NULL == c) {
        return -EINVAL;
    }

    if (c->isSerial) {
        (void)flags;
        if ((ret = (int)write(c->socket, buf, nbyte)) < 0) {
            return -errno;
        }
        return ret;
    }

#if SECURE_SOCKETS
    if (c->secure) {
        if ((ret = TLSWrite(c->ssl, buf, nbyte)) < 0) {
            return -EIO;
        }
        return ret;
    }
#endif
    if (c->dgram && c->hasPeer) {
        ret = (int)sendto(c->socket, buf, nbyte, flags,
                          (const struct sockaddr *)&c->peer, sizeof(c->peer));
        if (ret < 0) {
            return -errno;
        }
        return ret;
    }

    if ((ret = send(c->socket, buf, nbyte, flags)) < 0) {
        return -errno;
    }
    return ret;
}

int PlatformNetShutdown(struct netCtx *c, int how) {
    if (NULL == c) {
        return -EINVAL;
    }

    if (c->isSerial) {
        /* shutdown() isn't defined for a plain device fd; close() is what
         * actually ends the exchange, and the caller does that separately. */
        (void)how;
        return 0;
    }

#if SECURE_SOCKETS
    if (c->secure) {
        TLSShutdown(c->ssl);
    }
#endif

    if (shutdown(c->socket, how) != 0) {
        return -errno;
    }

    return 0;
}
