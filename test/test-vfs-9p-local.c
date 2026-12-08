/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <c9.h>

#include <vfs-drivers.h>
#include <vfs.h>

/* vfs_9p_local — the 9P driver against a live server over a local socket. A
 * minimal 9P2000 server is forked onto a filesystem socket and answers as a
 * real one does: partial walks, per-fid open modes, create and remove. */

#define SOCK_PATH_FMT "/tmp/wanted-9p-test-%ld.sock"
#define SRV_MSIZE 8192u
#define SRV_FILE_NAME "hello"
#define SRV_FILE_BODY "nine-p-over-a-local-socket"

/* The server's tree: a few nodes, each a directory or a small file. */
#define NODE_MAX 12
#define NODE_NAME_CAP 32
#define NODE_BODY_CAP 64
#define FID_MAX 16
#define LIAR_BODY "forty-bytes-sent-whatever-was-asked-for!"

enum node_kind {
    NODE_FREE = 0,
    NODE_DIR,
    NODE_FILE,
    NODE_DROP,   /* walking onto it closes the connection */
    NODE_LIAR,   /* a read answers with more bytes than asked */
    NODE_HANGUP, /* a read closes the connection instead of answering */
};

struct node {
    enum node_kind kind;
    int parent;
    char name[NODE_NAME_CAP];
    char body[NODE_BODY_CAP];
    size_t len;
};

struct fid {
    int node; /* -1 when free */
    int open;
    uint8_t mode;
};

TEST_GROUP(vfs_9p_local);

static char sockPath[64];
static pid_t srvPid;
static vfs_driver_t *drv;

/* ── the forked test server ─────────────────────────────────────────────── */

struct C9aux {
    int f;
    uint8_t rBuf[SRV_MSIZE];
    uint8_t wBuf[SRV_MSIZE];
    size_t wOff;
    struct node nodes[NODE_MAX];
    struct fid fids[FID_MAX];
};

static int addNode(struct C9aux *a, int parent, enum node_kind kind,
                   const char *name, const char *body) {
    for (int i = 0; i < NODE_MAX; i++) {
        struct node *n = &a->nodes[i];
        if (n->kind != NODE_FREE)
            continue;
        n->kind = kind;
        n->parent = parent;
        snprintf(n->name, sizeof(n->name), "%s", name);
        n->len = body ? strlen(body) : 0;
        if (body)
            memcpy(n->body, body, n->len);
        return i;
    }
    return -1;
}

static int findChild(const struct C9aux *a, int dir, const char *name) {
    for (int i = 0; i < NODE_MAX; i++) {
        const struct node *n = &a->nodes[i];
        if (n->kind != NODE_FREE && i != 0 && n->parent == dir &&
            strcmp(n->name, name) == 0)
            return i;
    }
    return -1;
}

static C9qid qidOf(const struct C9aux *a, int node) {
    C9qid q = {(uint64_t)node + 1, 0,
               a->nodes[node].kind == NODE_DIR ? C9qtdir : C9qtfile};
    return q;
}

static int canRead(uint8_t mode) {
    return (mode & 3) == C9read || (mode & 3) == C9rdwr;
}

static int canWrite(uint8_t mode) {
    return (mode & 3) == C9write || (mode & 3) == C9rdwr;
}

static uint8_t *srvBegin(C9ctx *ctx, uint32_t size) {
    struct C9aux *a = ctx->aux;
    uint8_t *b;

    if (a->wOff + size > sizeof(a->wBuf))
        return NULL;
    b = a->wBuf + a->wOff;
    a->wOff += size;

    return b;
}

static int srvEnd(C9ctx *ctx) {
    struct C9aux *a = ctx->aux;
    size_t n;
    ssize_t w;

    for (n = 0; n < a->wOff; n += (size_t)w) {
        if ((w = write(a->f, a->wBuf + n, a->wOff - n)) <= 0) {
            if (errno == EINTR) {
                w = 0;
                continue;
            }
            return -1;
        }
    }
    a->wOff = 0;

    return 0;
}

static uint8_t *srvRead(C9ctx *ctx, uint32_t size, int *err) {
    struct C9aux *a = ctx->aux;
    uint32_t n;
    ssize_t r;

    *err = 0;
    if (size > sizeof(a->rBuf)) {
        *err = -1;
        return NULL;
    }
    for (n = 0; n < size; n += (uint32_t)r) {
        if ((r = read(a->f, a->rBuf + n, size - n)) <= 0) {
            if (r < 0 && errno == EINTR) {
                r = 0;
                continue;
            }
            *err = r < 0 ? -1 : 0; /* clean EOF ends the loop quietly */
            return NULL;
        }
    }

    return a->rBuf;
}

/* Signature fixed by the C9ctx callback table. */
static void srvError(const char *fmt, ...) { (void)fmt; }

static void srvWalk(C9ctx *ctx, struct C9aux *a, C9t *t) {
    C9qid q[C9maxpathel];
    C9qid *qids[C9maxpathel + 1];
    int cur = a->fids[t->fid % FID_MAX].node;
    int walked = 0;

    while (t->walk.wname[walked] != NULL) {
        int next = findChild(a, cur, t->walk.wname[walked]);
        if (next < 0)
            break;
        if (a->nodes[next].kind == NODE_DROP)
            _exit(0); /* the peer sees the connection close */
        q[walked] = qidOf(a, next);
        qids[walked] = &q[walked];
        cur = next;
        walked++;
    }
    qids[walked] = NULL;

    if (t->walk.wname[walked] == NULL) {
        a->fids[t->walk.newfid % FID_MAX] = (struct fid){cur, 0, 0};
        s9walk(ctx, t->tag, qids);
    } else if (walked == 0) {
        s9error(ctx, t->tag, "no such file");
    } else {
        /* A walk that stops short answers the steps it made; no newfid. */
        s9walk(ctx, t->tag, qids);
    }
}

static void srvT(C9ctx *ctx, C9t *t) {
    struct C9aux *a = ctx->aux;
    struct fid *f = &a->fids[t->fid % FID_MAX];
    struct node *n = f->node >= 0 ? &a->nodes[f->node] : NULL;
    C9stat st;
    C9qid q;
    uint32_t cnt;
    int made;

    if (t->type != Tversion && t->type != Tattach && n == NULL) {
        s9error(ctx, t->tag, "unknown fid");
        return;
    }

    switch (t->type) {
    case Tversion:
        s9version(ctx);
        break;

    case Tattach:
        *f = (struct fid){0, 0, 0};
        q = qidOf(a, 0);
        s9attach(ctx, t->tag, &q);
        break;

    case Twalk:
        srvWalk(ctx, a, t);
        break;

    case Topen:
        if (n->kind != NODE_DIR && (t->open.mode & C9trunc))
            n->len = 0;
        f->open = 1;
        f->mode = (uint8_t)t->open.mode;
        q = qidOf(a, f->node);
        s9open(ctx, t->tag, &q, 0);
        break;

    case Tcreate:
        if (n->kind != NODE_DIR || f->open ||
            findChild(a, f->node, t->create.name) >= 0 ||
            strlen(t->create.name) >= NODE_NAME_CAP ||
            (made = addNode(a, f->node, NODE_FILE, t->create.name, NULL)) < 0) {
            s9error(ctx, t->tag, "cannot create");
            break;
        }
        *f = (struct fid){made, 1, (uint8_t)t->create.mode};
        q = qidOf(a, made);
        s9create(ctx, t->tag, &q, 0);
        break;

    case Tread:
        if (!f->open || !canRead(f->mode)) {
            s9error(ctx, t->tag, "not open for reading");
            break;
        }
        if (n->kind == NODE_HANGUP)
            _exit(0);
        if (n->kind == NODE_LIAR) {
            s9read(ctx, t->tag, LIAR_BODY, (uint32_t)strlen(LIAR_BODY));
            break;
        }
        if (n->kind == NODE_DIR || t->read.offset >= n->len) {
            s9read(ctx, t->tag, n->body, 0);
            break;
        }
        cnt = (uint32_t)(n->len - t->read.offset);
        if (cnt > t->read.size)
            cnt = t->read.size;
        s9read(ctx, t->tag, n->body + t->read.offset, cnt);
        break;

    case Twrite:
        if (!f->open || !canWrite(f->mode) || n->kind != NODE_FILE ||
            t->write.offset >= NODE_BODY_CAP) {
            s9error(ctx, t->tag, "not open for writing");
            break;
        }
        /* A short write: the body holds what fits and says how much. */
        cnt = t->write.size;
        if (t->write.offset + cnt > NODE_BODY_CAP)
            cnt = (uint32_t)(NODE_BODY_CAP - t->write.offset);
        memcpy(n->body + t->write.offset, t->write.data, cnt);
        if (t->write.offset + cnt > n->len)
            n->len = t->write.offset + cnt;
        s9write(ctx, t->tag, cnt);
        break;

    case Tstat:
        memset(&st, 0, sizeof(st));
        st.qid = qidOf(a, f->node);
        st.size = n->len;
        st.name = n->name;
        st.uid = (char *)"";
        st.gid = (char *)"";
        st.muid = (char *)"";
        s9stat(ctx, t->tag, &st);
        break;

    case Tclunk:
        f->node = -1;
        s9clunk(ctx, t->tag);
        break;

    case Tremove:
        n->kind = NODE_FREE;
        f->node = -1;
        s9remove(ctx, t->tag);
        break;

    default:
        s9error(ctx, t->tag, "not supported");
        break;
    }
}

/* Serve one connection until the peer goes away, then leave the process. */
static void srvRun(int listenFd) {
    struct C9aux aux;
    C9ctx ctx;
    int conn;

    if ((conn = accept(listenFd, NULL, NULL)) < 0)
        _exit(1);

    memset(&aux, 0, sizeof(aux));
    aux.f = conn;
    for (int i = 0; i < FID_MAX; i++)
        aux.fids[i].node = -1;
    addNode(&aux, 0, NODE_DIR, "", NULL); /* the root is node 0 */
    addNode(&aux, 0, NODE_FILE, SRV_FILE_NAME, SRV_FILE_BODY);
    addNode(&aux, 0, NODE_DIR, "dir", NULL);
    addNode(&aux, 0, NODE_DROP, "drop", NULL);
    addNode(&aux, 0, NODE_LIAR, "liar", NULL);
    addNode(&aux, 0, NODE_HANGUP, "hangup", NULL);

    memset(&ctx, 0, sizeof(ctx));
    ctx.read = srvRead;
    ctx.begin = srvBegin;
    ctx.end = srvEnd;
    ctx.error = srvError;
    ctx.t = srvT;
    ctx.aux = &aux;
    ctx.msize = SRV_MSIZE;

    while (s9proc(&ctx) == 0)
        ;

    _exit(0);
}

/* ── fixture ────────────────────────────────────────────────────────────── */

TEST_SETUP(vfs_9p_local) {
    struct sockaddr_un addr;
    char opt[80];
    int listenFd;

    snprintf(sockPath, sizeof(sockPath), SOCK_PATH_FMT, (long)getpid());
    unlink(sockPath);

    listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, listenFd);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sockPath, strlen(sockPath) + 1);
    TEST_ASSERT_EQUAL_INT(
        0, bind(listenFd, (struct sockaddr *)&addr, sizeof(addr)));
    TEST_ASSERT_EQUAL_INT(0, listen(listenFd, 1));

    /* Bound and listening before the fork, so the driver's connect never races
     * the server's startup. */
    srvPid = fork();
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, srvPid);
    if (srvPid == 0)
        srvRun(listenFd);

    close(listenFd);

    snprintf(opt, sizeof(opt), "unix://%s", sockPath);
    drv = Vfs9PInit(NULL, opt);
    TEST_ASSERT_NOT_NULL(drv);
}

TEST_TEAR_DOWN(vfs_9p_local) {
    if (drv && drv->Destroy)
        drv->Destroy(drv);
    drv = NULL;

    if (srvPid > 0) {
        kill(srvPid, SIGTERM);
        waitpid(srvPid, NULL, 0);
        srvPid = 0;
    }
    unlink(sockPath);
}

/* ── tests ──────────────────────────────────────────────────────────────── */

TEST(vfs_9p_local, Open_WalksToFile) {
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDWR);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(0, drv->Close(drv->ctx, fd));
}

TEST(vfs_9p_local, Open_UnknownPath_ReturnsEio) {
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Open(drv->ctx, "/nope", VFS_O_RDONLY));
}

/* The server accepts one connection, so a driver that dropped its session on
 * an error reply could not open the next file. */
TEST(vfs_9p_local, Open_AfterAnError_KeepsTheSession) {
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Open(drv->ctx, "/nope", VFS_O_RDONLY));

    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Read_ReturnsServerContent) {
    char buf[64] = {0};
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);

    int n = drv->Read(drv->ctx, fd, buf, sizeof(buf) - 1);
    TEST_ASSERT_EQUAL_INT((int)strlen(SRV_FILE_BODY), n);
    TEST_ASSERT_EQUAL_STRING(SRV_FILE_BODY, buf);

    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Stat_ReportsFileSize) {
    vfs_stat_t st;
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);

    TEST_ASSERT_EQUAL_INT(0, drv->Stat(drv->ctx, fd, &st));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(SRV_FILE_BODY), st.size);

    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Write_LandsOnTheServer) {
    static const char patch[] = "PATCHED";
    char buf[64] = {0};
    long pos = 0;
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDWR);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);

    TEST_ASSERT_EQUAL_INT((int)strlen(patch),
                          drv->Write(drv->ctx, fd, patch, strlen(patch)));

    TEST_ASSERT_EQUAL_INT(0, drv->Seek(drv->ctx, fd, 0, VFS_SEEK_SET, &pos));
    TEST_ASSERT_EQUAL_INT((int)strlen(SRV_FILE_BODY),
                          drv->Read(drv->ctx, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING_LEN(patch, buf, strlen(patch));

    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Create_MakesAFileThatReadsBack) {
    static const char body[] = "created";
    char buf[32] = {0};
    int fd = drv->Open(drv->ctx, "/made", VFS_O_WRONLY | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(body),
                          drv->Write(drv->ctx, fd, body, strlen(body)));
    TEST_ASSERT_EQUAL_INT(0, drv->Close(drv->ctx, fd));

    fd = drv->Open(drv->ctx, "/made", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(body),
                          drv->Read(drv->ctx, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING(body, buf);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Create_OnAnExistingFile_OpensItUntouched) {
    char buf[64] = {0};
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDWR | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(SRV_FILE_BODY),
                          drv->Read(drv->ctx, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING(SRV_FILE_BODY, buf);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Create_Exclusive_FailsOnAnExistingFile) {
    TEST_ASSERT_EQUAL_INT(-EEXIST,
                          drv->Open(drv->ctx, "/" SRV_FILE_NAME,
                                    VFS_O_WRONLY | VFS_O_CREAT | VFS_O_EXCL));
}

TEST(vfs_9p_local, Create_InAMissingDirectory_ReturnsEio) {
    TEST_ASSERT_EQUAL_INT(
        -EIO, drv->Open(drv->ctx, "/no/dir/x", VFS_O_WRONLY | VFS_O_CREAT));
}

TEST(vfs_9p_local, Create_KeepsTheSessionAfterAFailure) {
    TEST_ASSERT_EQUAL_INT(
        -EIO, drv->Open(drv->ctx, "/no/dir/x", VFS_O_WRONLY | VFS_O_CREAT));
    int fd = drv->Open(drv->ctx, "/made", VFS_O_WRONLY | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Truncate_EmptiesAnExistingFile) {
    vfs_stat_t st;
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_WRONLY | VFS_O_TRUNC);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(0, drv->Stat(drv->ctx, fd, &st));
    TEST_ASSERT_EQUAL_UINT32(0, st.size);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, OpenWithoutTruncate_KeepsTheBody) {
    vfs_stat_t st;
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_WRONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(0, drv->Stat(drv->ctx, fd, &st));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)strlen(SRV_FILE_BODY), st.size);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Open_MissingFileInADirectory_ReturnsEio) {
    TEST_ASSERT_EQUAL_INT(-EIO,
                          drv->Open(drv->ctx, "/dir/missing", VFS_O_RDONLY));
}

TEST(vfs_9p_local, Create_InADirectory_ReadsBack) {
    static const char body[] = "nested";
    char buf[32] = {0};
    int fd = drv->Open(drv->ctx, "/dir/new", VFS_O_WRONLY | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(body),
                          drv->Write(drv->ctx, fd, body, strlen(body)));
    TEST_ASSERT_EQUAL_INT(0, drv->Close(drv->ctx, fd));

    fd = drv->Open(drv->ctx, "/dir/new", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(body),
                          drv->Read(drv->ctx, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING(body, buf);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Create_ExclusiveInADirectory_MakesAMissingFile) {
    int fd =
        drv->Open(drv->ctx, "/dir/x", VFS_O_WRONLY | VFS_O_CREAT | VFS_O_EXCL);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Create_ReadOnly_CanBeRead) {
    char buf[8];
    int fd = drv->Open(drv->ctx, "/ro", VFS_O_RDONLY | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(0, drv->Read(drv->ctx, fd, buf, sizeof(buf)));
    drv->Close(drv->ctx, fd);
}

/* A refused read leaves an error reply behind; the next open must not see
 * it. */
TEST(vfs_9p_local, Open_AfterARefusedReadDir_Works) {
    char buf[64];
    uint64_t cookie = 0;
    size_t used = 0;
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_WRONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(
        -EIO, drv->ReadDir(drv->ctx, fd, buf, sizeof(buf), &cookie, &used));
    drv->Close(drv->ctx, fd);

    fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDWR | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    drv->Close(drv->ctx, fd);
}

TEST(vfs_9p_local, Close_Twice_ReturnsEbadf) {
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(0, drv->Close(drv->ctx, fd));
    TEST_ASSERT_EQUAL_INT(-EBADF, drv->Close(drv->ctx, fd));
}

TEST(vfs_9p_local, Read_MoreThanAsked_ReturnsEio) {
    char buf[4];
    int fd = drv->Open(drv->ctx, "/liar", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Read(drv->ctx, fd, buf, sizeof(buf)));
    drv->Close(drv->ctx, fd);
}

/* Larger than one message, and larger than the server's file: the write is
 * short and says what the server took. */
TEST(vfs_9p_local, Write_ReportsWhatTheServerTook) {
    static char big[16384];
    memset(big, 'x', sizeof(big));
    int fd = drv->Open(drv->ctx, "/big", VFS_O_WRONLY | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT(NODE_BODY_CAP,
                          drv->Write(drv->ctx, fd, big, sizeof(big)));
    drv->Close(drv->ctx, fd);
}

/* A mount gets fd -1 from the VFS and a path from its root. */
TEST(vfs_9p_local, Unlink_RemovesTheFileAndKeepsTheRoot) {
    int fd = drv->Open(drv->ctx, "/gone", VFS_O_WRONLY | VFS_O_CREAT);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    drv->Close(drv->ctx, fd);

    TEST_ASSERT_EQUAL_INT(0, drv->Unlink(drv->ctx, -1, "/gone"));
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Open(drv->ctx, "/gone", VFS_O_RDONLY));

    fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    drv->Close(drv->ctx, fd);
}

/* The server closes the connection: the open fails at once, and a file opened
 * before reads as an error, not as the last reply's data. */
TEST(vfs_9p_local, Disconnect_FailsFastAndDropsOpenFiles) {
    char buf[64];
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(SRV_FILE_BODY),
                          drv->Read(drv->ctx, fd, buf, sizeof(buf)));

    time_t t0 = time(NULL);
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Open(drv->ctx, "/drop", VFS_O_RDONLY));
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Read(drv->ctx, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Write(drv->ctx, fd, "x", 1));
    TEST_ASSERT_LESS_OR_EQUAL_INT(2, (int)(time(NULL) - t0));
}

/* The server hangs up in the middle of a read: the read is an error, not the
 * data of the read before it. */
TEST(vfs_9p_local, HangupDuringRead_ReturnsEio) {
    char buf[64];
    int fd = drv->Open(drv->ctx, "/" SRV_FILE_NAME, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, fd);
    TEST_ASSERT_EQUAL_INT((int)strlen(SRV_FILE_BODY),
                          drv->Read(drv->ctx, fd, buf, sizeof(buf)));

    int hup = drv->Open(drv->ctx, "/hangup", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_THAN_INT(0, hup);
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Read(drv->ctx, hup, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(-EIO, drv->Read(drv->ctx, fd, buf, sizeof(buf)));
}

/* No server on the socket: the open fails at once instead of redialling. */
TEST(vfs_9p_local, Open_WithNoServer_FailsAtOnce) {
    vfs_driver_t *none = Vfs9PInit(NULL, "unix:///tmp/wanted-9p-nobody.sock");
    TEST_ASSERT_NOT_NULL(none);
    unlink("/tmp/wanted-9p-nobody.sock");

    time_t t0 = time(NULL);
    TEST_ASSERT_EQUAL_INT(-EAGAIN, none->Open(none->ctx, "/x", VFS_O_RDONLY));
    TEST_ASSERT_LESS_OR_EQUAL_INT(1, (int)(time(NULL) - t0));
    none->Destroy(none);
}

TEST_GROUP_RUNNER(vfs_9p_local) {
    RUN_TEST_CASE(vfs_9p_local, Open_WalksToFile);
    RUN_TEST_CASE(vfs_9p_local, Open_UnknownPath_ReturnsEio);
    RUN_TEST_CASE(vfs_9p_local, Open_AfterAnError_KeepsTheSession);
    RUN_TEST_CASE(vfs_9p_local, Read_ReturnsServerContent);
    RUN_TEST_CASE(vfs_9p_local, Stat_ReportsFileSize);
    RUN_TEST_CASE(vfs_9p_local, Write_LandsOnTheServer);
    RUN_TEST_CASE(vfs_9p_local, Create_MakesAFileThatReadsBack);
    RUN_TEST_CASE(vfs_9p_local, Create_OnAnExistingFile_OpensItUntouched);
    RUN_TEST_CASE(vfs_9p_local, Create_Exclusive_FailsOnAnExistingFile);
    RUN_TEST_CASE(vfs_9p_local, Create_InAMissingDirectory_ReturnsEio);
    RUN_TEST_CASE(vfs_9p_local, Create_KeepsTheSessionAfterAFailure);
    RUN_TEST_CASE(vfs_9p_local, Truncate_EmptiesAnExistingFile);
    RUN_TEST_CASE(vfs_9p_local, OpenWithoutTruncate_KeepsTheBody);
    RUN_TEST_CASE(vfs_9p_local, Open_MissingFileInADirectory_ReturnsEio);
    RUN_TEST_CASE(vfs_9p_local, Create_InADirectory_ReadsBack);
    RUN_TEST_CASE(vfs_9p_local, Create_ExclusiveInADirectory_MakesAMissingFile);
    RUN_TEST_CASE(vfs_9p_local, Create_ReadOnly_CanBeRead);
    RUN_TEST_CASE(vfs_9p_local, Open_AfterARefusedReadDir_Works);
    RUN_TEST_CASE(vfs_9p_local, Close_Twice_ReturnsEbadf);
    RUN_TEST_CASE(vfs_9p_local, Read_MoreThanAsked_ReturnsEio);
    RUN_TEST_CASE(vfs_9p_local, Write_ReportsWhatTheServerTook);
    RUN_TEST_CASE(vfs_9p_local, Unlink_RemovesTheFileAndKeepsTheRoot);
    RUN_TEST_CASE(vfs_9p_local, Disconnect_FailsFastAndDropsOpenFiles);
    RUN_TEST_CASE(vfs_9p_local, HangupDuringRead_ReturnsEio);
    RUN_TEST_CASE(vfs_9p_local, Open_WithNoServer_FailsAtOnce);
}
