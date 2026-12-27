/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "vfs-internal.h"
#include <debug_trace.h>
#include <platform.h>
#include <vfs-drivers.h>
#include <vfs.h>
#include <wanted_malloc.h>

/* Crypto driver: /dev/crypto, one node per operation. The wapp supplies every
 * key, and each open is its own stream. No input or output is ever logged. */

static const char id[] = {'C', 'r', 'y', 'p'};

#define CRYPTO_OPS_KEY "ops="

#define CRYPTO_CHACHA_STREAMS 4
#define CRYPTO_MAX_FDS 16

#define CRYPTO_BUF_MIN 1024
#define CRYPTO_SIGN_MAX ((size_t)64 * 1024)
#define CRYPTO_DATA_MAX ((size_t)32 * 1024)

/* A chacha20 record header: counter[4] nonce[12] length[4], little-endian. */
#define REC_NONCE 4
#define REC_LEN (REC_NONCE + PLATFORM_CHACHA20_NONCE_LEN)
#define REC_HDR_LEN (REC_LEN + 4)
#define CHACHA20_BLOCK 64
#define CHACHA20_BLOCKS_MAX ((uint64_t)UINT32_MAX + 1)

#define FIXED_MAX (2 * PLATFORM_CRYPTO_KEY_LEN)
#define OUT_MAX PLATFORM_ED25519_SIG_LEN

static const struct {
    const char *name;
    unsigned bit;
    bool isDir;
} ops[] = {
    {"x25519", PLATFORM_CRYPTO_X25519, true},
    {"ed25519", PLATFORM_CRYPTO_ED25519, true},
    {"chacha20", PLATFORM_CRYPTO_CHACHA20, false},
    {"poly1305", PLATFORM_CRYPTO_POLY1305, false},
};
#define OPS_COUNT (sizeof(ops) / sizeof(ops[0]))

typedef enum node_id_t {
    NODE_X25519_PUBLIC,
    NODE_X25519_SHARED,
    NODE_ED25519_PUBLIC,
    NODE_ED25519_SIGN,
    NODE_CHACHA20,
    NODE_POLY1305,
    NODE_COUNT,
    /* Directories: the root, then the ones the operations name. */
    NODE_ROOT,
    NODE_X25519_DIR,
    NODE_ED25519_DIR,
} node_id_t;

/* Input is `fixedLen` bytes, then up to `dataMax` more. */
static const struct {
    const char *path;
    unsigned bit;
    uint8_t streams;
    uint8_t fixedLen;
    uint8_t outLen; /* 0: as long as the record */
    size_t dataMax;
} nodes[NODE_COUNT] = {
    [NODE_X25519_PUBLIC] = {"x25519/public", PLATFORM_CRYPTO_X25519, 1,
                            PLATFORM_CRYPTO_KEY_LEN, PLATFORM_CRYPTO_KEY_LEN,
                            0},
    [NODE_X25519_SHARED] = {"x25519/shared", PLATFORM_CRYPTO_X25519, 1,
                            2 * PLATFORM_CRYPTO_KEY_LEN,
                            PLATFORM_CRYPTO_KEY_LEN, 0},
    [NODE_ED25519_PUBLIC] = {"ed25519/public", PLATFORM_CRYPTO_ED25519, 1,
                             PLATFORM_CRYPTO_KEY_LEN, PLATFORM_ED25519_KEY_LEN,
                             0},
    [NODE_ED25519_SIGN] = {"ed25519/sign", PLATFORM_CRYPTO_ED25519, 1,
                           PLATFORM_CRYPTO_KEY_LEN, PLATFORM_ED25519_SIG_LEN,
                           CRYPTO_SIGN_MAX},
    [NODE_CHACHA20] = {"chacha20", PLATFORM_CRYPTO_CHACHA20,
                       CRYPTO_CHACHA_STREAMS, PLATFORM_CRYPTO_KEY_LEN, 0,
                       CRYPTO_DATA_MAX},
    [NODE_POLY1305] = {"poly1305", PLATFORM_CRYPTO_POLY1305, 1,
                       PLATFORM_CRYPTO_KEY_LEN, PLATFORM_POLY1305_TAG_LEN,
                       CRYPTO_DATA_MAX},
};

typedef struct crypto_stream_t {
    uint8_t fixed[FIXED_MAX]; /* keys and other fixed-size input */
    uint8_t out[OUT_MAX];
    uint8_t rec[REC_HDR_LEN];
    size_t fixedHave;
    size_t recHave;
    size_t recLen;
    uint8_t *data;
    size_t dataHave;
    size_t dataCap;
    size_t outPos;
    int rc;      /* the operation's result, once sealed */
    bool sealed; /* a one-operation node has computed */
    bool dead;   /* a chacha20 stream failed; only close is left */
} crypto_stream_t;

struct crypto_fd_t {
    bool used;
    node_id_t node;
    crypto_stream_t *stream; /* NULL for a directory */
};

struct vfs_driver_ctx_t {
    unsigned granted; /* PLATFORM_CRYPTO_* bits */
    struct crypto_fd_t fds[CRYPTO_MAX_FDS];
};

/* ── Secrets ─────────────────────────────────────────────────────────────── */

/* Volatile, so the compiler keeps the writes to memory about to be freed. */
static void wipe(void *p, size_t len) {
    volatile uint8_t *b = p;
    while (len-- > 0)
        *b++ = 0;
}

static void freeWiped(void *p, size_t len) {
    if (p == NULL)
        return;
    wipe(p, len);
    WantedFree(p);
}

static void freeStream(crypto_stream_t *s) {
    if (s == NULL)
        return;
    freeWiped(s->data, s->dataCap);
    freeWiped(s, sizeof(*s));
}

/* Make room for `need` bytes of data, at most `max`. */
static int reserve(crypto_stream_t *s, size_t need, size_t max) {
    if (need <= s->dataCap)
        return 0;
    size_t cap = s->dataCap > 0 ? s->dataCap : CRYPTO_BUF_MIN;
    while (cap < need)
        cap *= 2;
    if (cap > max)
        cap = max;
    uint8_t *grown = WantedMalloc(cap);
    if (grown == NULL)
        return -ENOMEM;
    if (s->dataHave > 0)
        memcpy(grown, s->data, s->dataHave);
    freeWiped(s->data, s->dataCap);
    s->data = grown;
    s->dataCap = cap;
    return 0;
}

static void append(crypto_stream_t *s, const uint8_t *in, size_t n) {
    if (n > 0)
        memcpy(s->data + s->dataHave, in, n);
    s->dataHave += n;
}

/* ── One operation per stream ────────────────────────────────────────────── */

static int compute(crypto_stream_t *s, node_id_t node) {
    static const uint8_t basePoint[PLATFORM_CRYPTO_KEY_LEN] = {9};
    static const uint8_t empty[1] = {0};
    const uint8_t *msg = s->data != NULL ? s->data : empty;

    switch (node) {
    case NODE_X25519_PUBLIC:
        return PlatformX25519(s->fixed, basePoint, s->out);
    case NODE_X25519_SHARED:
        return PlatformX25519(s->fixed, s->fixed + PLATFORM_CRYPTO_KEY_LEN,
                              s->out);
    case NODE_ED25519_PUBLIC:
        return PlatformEd25519Public(s->fixed, s->out);
    case NODE_ED25519_SIGN:
        return PlatformEd25519Sign(s->fixed, msg, s->dataHave, s->out);
    case NODE_POLY1305:
        return PlatformPoly1305(s->fixed, msg, s->dataHave, s->out);
    default:
        return -ENOSYS;
    }
}

static int writeOneShot(crypto_stream_t *s, node_id_t node, const uint8_t *in,
                        size_t n) {
    if (s->sealed)
        return -EINVAL;
    size_t fixedLeft = nodes[node].fixedLen - s->fixedHave;
    if (n > fixedLeft + (nodes[node].dataMax - s->dataHave))
        return -EFBIG;

    size_t toFixed = n < fixedLeft ? n : fixedLeft;
    size_t toData = n - toFixed;
    int rc = reserve(s, s->dataHave + toData, nodes[node].dataMax);
    if (rc < 0)
        return rc;
    memcpy(s->fixed + s->fixedHave, in, toFixed);
    s->fixedHave += toFixed;
    append(s, in + toFixed, toData);
    return (int)n;
}

static int readOneShot(crypto_stream_t *s, node_id_t node, uint8_t *buf,
                       size_t n) {
    if (!s->sealed) {
        if (s->fixedHave < nodes[node].fixedLen)
            return -EINVAL;
        s->rc = compute(s, node);
        s->sealed = true;
        wipe(s->fixed, sizeof(s->fixed));
        wipe(s->data, s->dataHave);
        if (s->rc < 0)
            wipe(s->out, sizeof(s->out));
    }
    if (s->rc < 0)
        return s->rc;
    size_t left = nodes[node].outLen - s->outPos;
    if (n > left)
        n = left;
    memcpy(buf, s->out + s->outPos, n);
    s->outPos += n;
    return (int)n;
}

/* ── chacha20 ────────────────────────────────────────────────────────────── */

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static bool recordReady(const crypto_stream_t *s) {
    return s->recHave == REC_HDR_LEN && s->dataHave == s->recLen;
}

static int fail(crypto_stream_t *s, int rc) {
    s->dead = true;
    wipe(s->fixed, sizeof(s->fixed));
    wipe(s->data, s->dataCap);
    return rc;
}

static int checkRecord(uint32_t counter, size_t len) {
    if (len == 0)
        return -EINVAL;
    if (len > CRYPTO_DATA_MAX)
        return -EFBIG;
    uint64_t blocks = (len + CHACHA20_BLOCK - 1) / CHACHA20_BLOCK;
    return counter + blocks > CHACHA20_BLOCKS_MAX ? -EINVAL : 0;
}

static int writeRecord(crypto_stream_t *s, const uint8_t *in, size_t n) {
    size_t hdrLeft = REC_HDR_LEN - s->recHave;
    size_t toHdr = n < hdrLeft ? n : hdrLeft;
    size_t toData = n - toHdr;
    size_t recLen = s->recLen;

    /* Judge the header on a copy: a refused write leaves nothing behind. */
    uint8_t rec[REC_HDR_LEN];
    memcpy(rec, s->rec, sizeof(rec));
    memcpy(rec + s->recHave, in, toHdr);
    if (toHdr > 0 && toHdr == hdrLeft) {
        recLen = le32(rec + REC_LEN);
        int rc = checkRecord(le32(rec), recLen);
        if (rc < 0)
            return fail(s, rc);
    }
    if (toData > 0) {
        if (toData > recLen - s->dataHave)
            return -EFBIG;
        int rc = reserve(s, s->dataHave + toData, CRYPTO_DATA_MAX);
        if (rc < 0)
            return rc;
    }

    memcpy(s->rec, rec, sizeof(rec));
    s->recHave += toHdr;
    s->recLen = recLen;
    append(s, in + toHdr, toData);
    if (recordReady(s)) {
        int rc = PlatformChaCha20(s->fixed, le32(s->rec), s->rec + REC_NONCE,
                                  s->data, s->recLen);
        if (rc < 0)
            return fail(s, rc);
    }
    return (int)n;
}

static int writeCipher(crypto_stream_t *s, const uint8_t *in, size_t n) {
    if (s->dead)
        return -EINVAL;
    if (recordReady(s))
        return -EBUSY;
    if (s->fixedHave == PLATFORM_CRYPTO_KEY_LEN)
        return writeRecord(s, in, n);

    if (n > PLATFORM_CRYPTO_KEY_LEN - s->fixedHave)
        return -EFBIG;
    memcpy(s->fixed + s->fixedHave, in, n);
    s->fixedHave += n;
    return (int)n;
}

static int readCipher(crypto_stream_t *s, uint8_t *buf, size_t n) {
    if (s->dead || !recordReady(s))
        return -EINVAL;
    size_t left = s->recLen - s->outPos;
    if (n > left)
        n = left;
    memcpy(buf, s->data + s->outPos, n);
    s->outPos += n;
    if (s->outPos == s->recLen) {
        s->recHave = 0;
        s->recLen = 0;
        s->dataHave = 0;
        s->outPos = 0;
    }
    return (int)n;
}

/* ── Grant parsing ───────────────────────────────────────────────────────── */

static unsigned opBit(const char *name, size_t len) {
    for (size_t i = 0; i < OPS_COUNT; i++) {
        if (strlen(ops[i].name) == len && strncmp(ops[i].name, name, len) == 0)
            return ops[i].bit;
    }
    return 0;
}

/* Parse ops=<name>[,<name>...]. */
static int parseGrant(struct vfs_driver_ctx_t *ctx, const char *options) {
    const size_t keyLen = sizeof(CRYPTO_OPS_KEY) - 1;
    if (options == NULL || strncmp(options, CRYPTO_OPS_KEY, keyLen) != 0) {
        DEBUG_TRACE("crypto grant has no ops= clause");
        return -EINVAL;
    }

    const char *name = options + keyLen;
    for (;;) {
        const char *comma = strchr(name, ',');
        size_t len = comma != NULL ? (size_t)(comma - name) : strlen(name);
        unsigned bit = opBit(name, len);
        if (bit == 0 || (ctx->granted & bit) != 0) {
            DEBUG_TRACE("crypto grant has an unknown or repeated name");
            return -EINVAL;
        }
        ctx->granted |= bit;
        if (comma == NULL)
            break;
        name = comma + 1;
    }
    if ((ctx->granted & ~PlatformCryptoOps()) != 0) {
        DEBUG_TRACE("crypto grant names an operation with no backing");
        return -ENOSYS;
    }
    return 0;
}

/* ── Driver lifecycle ────────────────────────────────────────────────────── */

static int _Destroy(struct vfs_driver_t *d);
static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags);
static int _Close(vfs_driver_ctx_t d, int fd);
static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *stat);
static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte);
static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte);
static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed);

vfs_driver_t *VfsCryptoInit(const wapp_t *wapp, const char *options) {
    (void)wapp;

    vfs_driver_t *driver = WantedMalloc(sizeof(vfs_driver_t));
    if (driver == NULL) {
        DEBUG_TRACE("can't allocate memory");
        errno = ENOMEM;
        return NULL;
    }
    struct vfs_driver_ctx_t *ctx = WantedMalloc(sizeof(*ctx));
    if (ctx == NULL) {
        DEBUG_TRACE("can't allocate memory");
        WantedFree(driver);
        errno = ENOMEM;
        return NULL;
    }
    memset(ctx, 0, sizeof(*ctx));
    memset(driver, 0, sizeof(*driver));

    driver->bytesId = *(const uint32_t *)(id);
    driver->filetype = VFS_FILETYPE_DIRECTORY;
    driver->ctx = ctx;
    driver->Destroy = _Destroy;
    driver->Open = _Open;
    driver->Close = _Close;
    driver->Stat = _Stat;
    driver->Read = _Read;
    driver->Write = _Write;
    driver->ReadDir = _ReadDir;

    int rc = parseGrant(ctx, options);
    if (rc < 0) {
        _Destroy(driver);
        errno = -rc;
        return NULL;
    }
    return driver;
}

static int _Destroy(struct vfs_driver_t *d) {
    for (size_t i = 0; i < CRYPTO_MAX_FDS; i++)
        freeStream(d->ctx->fds[i].stream);
    WantedFree(d->ctx);
    WantedFree(d);
    return 0;
}

/* ── FS operations ───────────────────────────────────────────────────────── */

static int resolve(const struct vfs_driver_ctx_t *d, const char *path,
                   node_id_t *node) {
    while (*path == '/')
        path++;
    if (*path == '\0') {
        *node = NODE_ROOT;
        return 0;
    }
    if ((d->granted & PLATFORM_CRYPTO_X25519) != 0 &&
        strcmp(path, "x25519") == 0) {
        *node = NODE_X25519_DIR;
        return 0;
    }
    if ((d->granted & PLATFORM_CRYPTO_ED25519) != 0 &&
        strcmp(path, "ed25519") == 0) {
        *node = NODE_ED25519_DIR;
        return 0;
    }
    for (size_t i = 0; i < NODE_COUNT; i++) {
        if ((d->granted & nodes[i].bit) != 0 &&
            strcmp(path, nodes[i].path) == 0) {
            *node = (node_id_t)i;
            return 0;
        }
    }
    return -ENOENT;
}

static struct crypto_fd_t *fdAt(vfs_driver_ctx_t d, int fd) {
    if (fd < 0 || fd >= CRYPTO_MAX_FDS || !d->fds[fd].used)
        return NULL;
    return &d->fds[fd];
}

static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags) {
    (void)flags;
    node_id_t node;
    int rc = resolve(d, path != NULL ? path : "", &node);
    if (rc < 0)
        return rc;

    int slot = -1;
    size_t streams = 0;
    for (int i = 0; i < CRYPTO_MAX_FDS; i++) {
        if (d->fds[i].used)
            streams += d->fds[i].node == node;
        else if (slot < 0)
            slot = i;
    }
    if (node < NODE_COUNT && streams >= nodes[node].streams)
        return -EBUSY;
    if (slot < 0)
        return -EMFILE;

    crypto_stream_t *s = NULL;
    if (node < NODE_COUNT) {
        s = WantedMalloc(sizeof(*s));
        if (s == NULL)
            return -ENOMEM;
        memset(s, 0, sizeof(*s));
    }
    d->fds[slot].used = true;
    d->fds[slot].node = node;
    d->fds[slot].stream = s;
    return slot;
}

static int _Close(vfs_driver_ctx_t d, int fd) {
    struct crypto_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    freeStream(f->stream);
    memset(f, 0, sizeof(*f));
    return 0;
}

static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *s) {
    const struct crypto_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    memset(s, 0, sizeof(*s));
    s->dev = *(const uint32_t *)(id);
    s->filetype = f->stream == NULL ? VFS_FILETYPE_DIRECTORY
                                    : VFS_FILETYPE_CHARACTER_DEVICE;
    return 0;
}

static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte) {
    struct crypto_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    if (f->stream == NULL)
        return -EISDIR;
    if (f->node == NODE_CHACHA20)
        return readCipher(f->stream, buf, nbyte);
    return readOneShot(f->stream, f->node, buf, nbyte);
}

static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte) {
    struct crypto_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    if (f->stream == NULL)
        return -EISDIR;
    if (nbyte == 0)
        return 0;
    if (f->node == NODE_CHACHA20)
        return writeCipher(f->stream, buf, nbyte);
    return writeOneShot(f->stream, f->node, buf, nbyte);
}

static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed) {
    static const vfs_dir_entry_t x25519Dir[] = {
        {"public", VFS_FILETYPE_CHARACTER_DEVICE},
        {"shared", VFS_FILETYPE_CHARACTER_DEVICE}};
    static const vfs_dir_entry_t ed25519Dir[] = {
        {"public", VFS_FILETYPE_CHARACTER_DEVICE},
        {"sign", VFS_FILETYPE_CHARACTER_DEVICE}};

    const struct crypto_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    if (f->node == NODE_X25519_DIR)
        return VfsFlatDirReadDir(x25519Dir, 2, buf, bufLen, cookie, bufUsed);
    if (f->node == NODE_ED25519_DIR)
        return VfsFlatDirReadDir(ed25519Dir, 2, buf, bufLen, cookie, bufUsed);
    if (f->node != NODE_ROOT)
        return -ENOTDIR;

    vfs_dir_entry_t entries[OPS_COUNT];
    size_t count = 0;
    for (size_t i = 0; i < OPS_COUNT; i++) {
        if ((d->granted & ops[i].bit) == 0)
            continue;
        entries[count].name = ops[i].name;
        entries[count++].type = ops[i].isDir ? VFS_FILETYPE_DIRECTORY
                                             : VFS_FILETYPE_CHARACTER_DEVICE;
    }
    return VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
}
