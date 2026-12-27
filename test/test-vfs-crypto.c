/* SPDX-License-Identifier: Apache-2.0 */

/* /dev/crypto over the dummy platform: grant, framing, errors, limits and the
 * clearing of secrets. The algorithms are test/cryptocheck.sh's concern. */

#include "unity_fixture.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <dummy-fs.h>
#include <platform.h>
#include <vfs-drivers.h>
#include <vfs.h>
#include <vfs/vfs-internal.h>

#define ALL "ops=x25519,ed25519,chacha20,poly1305"
#define KEY 32
#define REC_HDR 20
#define SIGN_MAX (64 * 1024)
#define REC_MAX (32 * 1024)

static vfs_driver_t *drv;
static uint8_t big[SIGN_MAX + KEY + 1];

static vfs_driver_t *grant(const char *options) {
    errno = 0;
    return VfsCryptoInit(NULL, options);
}

static void expectRefused(const char *options, int err) {
    TEST_ASSERT_NULL_MESSAGE(grant(options), options);
    TEST_ASSERT_EQUAL_MESSAGE(err, errno, options);
}

static int openNode(const char *path) {
    return TRY_DRV(drv, Open, path, VFS_O_RDWR);
}

static int put(int fd, const void *p, size_t n) {
    return TRY_DRV(drv, Write, fd, p, n);
}

static int get(int fd, void *p, size_t n) {
    return TRY_DRV(drv, Read, fd, p, n);
}

static void closeOk(int fd) { TEST_ASSERT_EQUAL(0, TRY_DRV(drv, Close, fd)); }

static void fill(uint8_t *p, size_t n, uint8_t first) {
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)(first + i);
}

/* A record header: counter[4] nonce[12] length[4], little-endian. */
static void recHdr(uint8_t h[REC_HDR], uint32_t counter, uint32_t len) {
    for (size_t i = 0; i < 4; i++) {
        h[i] = (uint8_t)(counter >> (8 * i));
        h[16 + i] = (uint8_t)(len >> (8 * i));
    }
    fill(h + 4, 12, 0x40);
}

/* A chacha20 stream with its key written. */
static int openCipher(void) {
    uint8_t key[KEY];
    fill(key, KEY, 1);
    int fd = openNode("chacha20");
    TEST_ASSERT_GREATER_OR_EQUAL(0, fd);
    TEST_ASSERT_EQUAL(KEY, put(fd, key, KEY));
    return fd;
}

/* What the dummy cipher makes of `in` under openCipher's key and recHdr. */
static void expected(uint32_t counter, const uint8_t *in, uint8_t *out,
                     size_t len) {
    uint8_t key[KEY], nonce[12];
    fill(key, KEY, 1);
    fill(nonce, 12, 0x40);
    memcpy(out, in, len);
    (void)PlatformChaCha20(key, counter, nonce, out, len);
}

/***************************************/
TEST_GROUP(vfs_crypto);
/***************************************/

TEST_SETUP(vfs_crypto) {
    DummyCryptoReset();
    memset(big, 0, sizeof(big));
    drv = grant(ALL);
    TEST_ASSERT_NOT_NULL(drv);
}

TEST_TEAR_DOWN(vfs_crypto) {
    DummyCryptoReset();
    if (drv != NULL)
        TEST_ASSERT_EQUAL(0, drv->Destroy(drv));
    drv = NULL;
}

/* ── Grant ─────────────────────────────────────────────────────────────── */

TEST(vfs_crypto, BadGrantRefused) {
    expectRefused(NULL, EINVAL);
    expectRefused("", EINVAL);
    expectRefused("ops=", EINVAL);
    expectRefused("ops=aes", EINVAL);
    expectRefused("ops=x25519,", EINVAL);
    expectRefused("ops=,x25519", EINVAL);
    expectRefused("ops=x25519,x25519", EINVAL);
    expectRefused("ops=x2551", EINVAL);
    expectRefused("ops=x25519,set", EINVAL);
    expectRefused("x25519", EINVAL);
}

TEST(vfs_crypto, GrantWithoutBackingRefused) {
    DummyCryptoSet(PLATFORM_CRYPTO_X25519, 0);
    expectRefused("ops=x25519,poly1305", ENOSYS);
    vfs_driver_t *d = grant("ops=x25519");
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQUAL(0, d->Destroy(d));
}

TEST(vfs_crypto, UngrantedAndUnknownNodesAreAbsent) {
    TEST_ASSERT_EQUAL(0, drv->Destroy(drv));
    drv = grant("ops=ed25519");
    TEST_ASSERT_NOT_NULL(drv);
    static const char *const absent[] = {
        "x25519",   "x25519/public",  "x25519/shared",  "chacha20",
        "poly1305", "ed25519/verify", "ed25519/sign/x", "nope"};
    for (size_t i = 0; i < sizeof(absent) / sizeof(absent[0]); i++)
        TEST_ASSERT_EQUAL_MESSAGE(-ENOENT, openNode(absent[i]), absent[i]);
    closeOk(openNode("ed25519/sign"));
    closeOk(openNode("/ed25519/public"));
}

static size_t list(const char *path, char names[8][16]) {
    static uint8_t buf[512];
    uint64_t cookie = 0;
    size_t used = 0, n = 0;
    int fd = TRY_DRV(drv, Open, path, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL(0, fd);
    TEST_ASSERT_EQUAL(
        0, TRY_DRV(drv, ReadDir, fd, buf, sizeof(buf), &cookie, &used));
    for (size_t off = 0; off < used && n < 8; n++) {
        vfs_dirent_t e;
        memcpy(&e, buf + off, sizeof(e));
        off += sizeof(e);
        memset(names[n], 0, 16);
        memcpy(names[n], buf + off, e.d_namlen);
        off += e.d_namlen;
    }
    closeOk(fd);
    return n;
}

TEST(vfs_crypto, ListingShowsGrantedNodesOnly) {
    char names[8][16];
    TEST_ASSERT_EQUAL(4, list("", names));
    TEST_ASSERT_EQUAL(2, list("x25519", names));
    TEST_ASSERT_EQUAL_STRING("public", names[0]);
    TEST_ASSERT_EQUAL_STRING("shared", names[1]);
    TEST_ASSERT_EQUAL(2, list("ed25519", names));
    TEST_ASSERT_EQUAL_STRING("public", names[0]);
    TEST_ASSERT_EQUAL_STRING("sign", names[1]);

    TEST_ASSERT_EQUAL(0, drv->Destroy(drv));
    drv = grant("ops=poly1305,x25519");
    TEST_ASSERT_EQUAL(2, list("/", names));
    TEST_ASSERT_EQUAL_STRING("x25519", names[0]);
    TEST_ASSERT_EQUAL_STRING("poly1305", names[1]);
}

TEST(vfs_crypto, StatTellsDirectoriesFromNodes) {
    vfs_stat_t s;
    int fd = openNode("chacha20");
    TEST_ASSERT_EQUAL(0, TRY_DRV(drv, Stat, fd, &s));
    TEST_ASSERT_EQUAL(VFS_FILETYPE_CHARACTER_DEVICE, s.filetype);
    closeOk(fd);
    fd = TRY_DRV(drv, Open, "x25519", VFS_O_RDONLY);
    TEST_ASSERT_EQUAL(0, TRY_DRV(drv, Stat, fd, &s));
    TEST_ASSERT_EQUAL(VFS_FILETYPE_DIRECTORY, s.filetype);
    TEST_ASSERT_EQUAL(-EISDIR, get(fd, &s, 1));
    TEST_ASSERT_EQUAL(-EISDIR, put(fd, &s, 1));
    closeOk(fd);
}

TEST(vfs_crypto, ClosedDescriptorRefused) {
    uint8_t b;
    int fd = openNode("poly1305");
    closeOk(fd);
    TEST_ASSERT_EQUAL(-EBADF, get(fd, &b, 1));
    TEST_ASSERT_EQUAL(-EBADF, put(fd, &b, 1));
    TEST_ASSERT_EQUAL(-EBADF, TRY_DRV(drv, Close, fd));
    TEST_ASSERT_EQUAL(-EBADF, TRY_DRV(drv, Close, -1));
}

/* ── One operation per open ────────────────────────────────────────────── */

TEST(vfs_crypto, EachNodePassesItsInputs) {
    uint8_t in[64], out[80];
    fill(in, sizeof(in), 1);

    int fd = openNode("x25519/public");
    TEST_ASSERT_EQUAL(32, put(fd, in, 32));
    TEST_ASSERT_EQUAL(32, get(fd, out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(in[0] ^ 9, out[0]); /* the base point */
    TEST_ASSERT_EQUAL_HEX8_ARRAY(in + 1, out + 1, 31);
    closeOk(fd);

    fd = openNode("x25519/shared");
    TEST_ASSERT_EQUAL(64, put(fd, in, 64));
    TEST_ASSERT_EQUAL(32, get(fd, out, sizeof(out)));
    for (size_t i = 0; i < 32; i++)
        TEST_ASSERT_EQUAL_HEX8(in[i] ^ in[32 + i], out[i]);
    closeOk(fd);

    fd = openNode("ed25519/public");
    TEST_ASSERT_EQUAL(32, put(fd, in, 32));
    TEST_ASSERT_EQUAL(32, get(fd, out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8((uint8_t)~in[7], out[7]);
    closeOk(fd);

    fd = openNode("ed25519/sign");
    TEST_ASSERT_EQUAL(32, put(fd, in, 32));
    TEST_ASSERT_EQUAL(3, put(fd, "\x01\x02\x04", 3));
    TEST_ASSERT_EQUAL(64, get(fd, out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(in, out, 32);
    TEST_ASSERT_EQUAL_HEX8(3, out[32]);
    TEST_ASSERT_EQUAL_HEX8(7, out[36]);
    closeOk(fd);

    fd = openNode("poly1305");
    TEST_ASSERT_EQUAL(32, put(fd, in, 32));
    TEST_ASSERT_EQUAL(2, put(fd, "\x10\x01", 2));
    TEST_ASSERT_EQUAL(16, get(fd, out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(2, out[0]);
    TEST_ASSERT_EQUAL_HEX8(0x11, out[4]);
    closeOk(fd);
}

TEST(vfs_crypto, SplitInputAndPartialReads) {
    uint8_t in[KEY + 5], whole[64], part[64];
    fill(in, sizeof(in), 3);
    int fd = openNode("ed25519/sign");
    TEST_ASSERT_EQUAL(sizeof(in), put(fd, in, sizeof(in)));
    TEST_ASSERT_EQUAL(64, get(fd, whole, 64));
    closeOk(fd);

    fd = openNode("ed25519/sign");
    TEST_ASSERT_EQUAL(30, put(fd, in, 30));
    TEST_ASSERT_EQUAL(4, put(fd, in + 30, 4)); /* spans seed and message */
    TEST_ASSERT_EQUAL(0, put(fd, in, 0));
    TEST_ASSERT_EQUAL(3, put(fd, in + 34, 3));
    TEST_ASSERT_EQUAL(10, get(fd, part, 10));
    TEST_ASSERT_EQUAL(54, get(fd, part + 10, 60));
    TEST_ASSERT_EQUAL(0, get(fd, part, 1));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(whole, part, 64);
    closeOk(fd);
}

TEST(vfs_crypto, EarlyReadKeepsTheStream) {
    uint8_t in[KEY], out[16];
    fill(in, KEY, 1);
    int fd = openNode("poly1305");
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 16));
    TEST_ASSERT_EQUAL(31, put(fd, in, 31));
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 16));
    TEST_ASSERT_EQUAL(1, put(fd, in + 31, 1));
    TEST_ASSERT_EQUAL(16, get(fd, out, 16)); /* an empty message */
    TEST_ASSERT_EQUAL(-EINVAL, put(fd, in, 1));
    closeOk(fd);
}

TEST(vfs_crypto, WritePastFixedInputRefusedWhole) {
    uint8_t in[65], out[32];
    fill(in, sizeof(in), 1);
    int fd = openNode("x25519/shared");
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, in, 65));
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 32));
    TEST_ASSERT_EQUAL(64, put(fd, in, 64));
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, in, 1));
    TEST_ASSERT_EQUAL(32, get(fd, out, 32));
    closeOk(fd);
}

TEST(vfs_crypto, BackendErrorReachesTheReader) {
    uint8_t in[64] = {0}, out[32];
    DummyCryptoSet(PLATFORM_CRYPTO_X25519, -EBADMSG);
    int fd = openNode("x25519/shared");
    TEST_ASSERT_EQUAL(64, put(fd, in, 64));
    TEST_ASSERT_EQUAL(-EBADMSG, get(fd, out, 32));
    TEST_ASSERT_EQUAL(-EBADMSG, get(fd, out, 32));
    TEST_ASSERT_EQUAL(-EINVAL, put(fd, in, 1));
    closeOk(fd);
}

TEST(vfs_crypto, MessageLimits) {
    uint8_t out[64];
    int fd = openNode("ed25519/sign");
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, big, KEY + SIGN_MAX + 1));
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 64));
    TEST_ASSERT_EQUAL(KEY + SIGN_MAX, put(fd, big, KEY + SIGN_MAX));
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, big, 1));
    TEST_ASSERT_EQUAL(64, get(fd, out, 64));
    TEST_ASSERT_EQUAL_HEX8(1, out[34]); /* 65536, little-endian */
    closeOk(fd);

    fd = openNode("poly1305");
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, big, KEY + REC_MAX + 1));
    TEST_ASSERT_EQUAL(KEY + REC_MAX, put(fd, big, KEY + REC_MAX));
    closeOk(fd);
}

/* ── chacha20 ──────────────────────────────────────────────────────────── */

TEST(vfs_crypto, CipherRunsRecordAfterRecord) {
    uint8_t rec[REC_HDR + 100], want[100], out[100];
    int fd = openCipher();
    for (uint32_t n = 1; n <= 3; n++) {
        uint32_t counter = n * 0x01020304U;
        recHdr(rec, counter, 100);
        fill(rec + REC_HDR, 100, (uint8_t)n);
        expected(counter, rec + REC_HDR, want, 100);
        TEST_ASSERT_EQUAL(sizeof(rec), put(fd, rec, sizeof(rec)));
        TEST_ASSERT_EQUAL(100, get(fd, out, sizeof(out)));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(want, out, 100);
        TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 1));
    }
    closeOk(fd);
}

TEST(vfs_crypto, CipherSplitWritesAndReads) {
    uint8_t rec[REC_HDR + 9], want[9], out[9];
    recHdr(rec, 7, 9);
    fill(rec + REC_HDR, 9, 0x80);
    expected(7, rec + REC_HDR, want, 9);
    int fd = openCipher();
    for (size_t i = 0; i < sizeof(rec); i++) {
        TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 1));
        TEST_ASSERT_EQUAL(1, put(fd, rec + i, 1));
    }
    TEST_ASSERT_EQUAL(4, get(fd, out, 4));
    TEST_ASSERT_EQUAL(-EBUSY, put(fd, rec, 1));
    TEST_ASSERT_EQUAL(5, get(fd, out + 4, 9));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(want, out, 9);
    TEST_ASSERT_EQUAL(sizeof(rec), put(fd, rec, sizeof(rec)));
    closeOk(fd);
}

TEST(vfs_crypto, CipherWriteStopsAtEachBoundary) {
    uint8_t rec[REC_HDR + 5], out[5];
    recHdr(rec, 0, 4);
    int fd = openNode("chacha20");
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, big, KEY + 1));
    TEST_ASSERT_EQUAL(KEY, put(fd, big, KEY));
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, rec, REC_HDR + 5));
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, out, 1));
    TEST_ASSERT_EQUAL(10, put(fd, rec, 10));
    TEST_ASSERT_EQUAL(-EFBIG, put(fd, rec + 10, REC_HDR + 5 - 10));
    TEST_ASSERT_EQUAL(REC_HDR + 4 - 10, put(fd, rec + 10, REC_HDR + 4 - 10));
    TEST_ASSERT_EQUAL(4, get(fd, out, 5));
    closeOk(fd);
}

static void expectDeadAfter(uint32_t counter, uint32_t len, int err) {
    uint8_t rec[REC_HDR], b;
    recHdr(rec, counter, len);
    int fd = openCipher();
    TEST_ASSERT_EQUAL(REC_HDR - 1, put(fd, rec, REC_HDR - 1));
    TEST_ASSERT_EQUAL(err, put(fd, rec + REC_HDR - 1, 1));
    TEST_ASSERT_EQUAL(-EINVAL, put(fd, rec, 1));
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, &b, 1));
    closeOk(fd);
}

TEST(vfs_crypto, CipherBadRecordEndsTheStream) {
    expectDeadAfter(0, 0, -EINVAL);
    expectDeadAfter(0, REC_MAX + 1, -EFBIG);
    expectDeadAfter(UINT32_MAX, 65, -EINVAL);
    expectDeadAfter(0, UINT32_MAX, -EFBIG);
}

TEST(vfs_crypto, CipherBackendErrorEndsTheStream) {
    uint8_t rec[REC_HDR + 1] = {0};
    recHdr(rec, 0, 1);
    DummyCryptoSet(PLATFORM_CRYPTO_CHACHA20, -EIO);
    int fd = openCipher();
    TEST_ASSERT_EQUAL(-EIO, put(fd, rec, sizeof(rec)));
    TEST_ASSERT_EQUAL(-EINVAL, get(fd, rec, 1));
    closeOk(fd);
}

TEST(vfs_crypto, CipherLastBlockAndLargestRecord) {
    static uint8_t out[REC_MAX];
    uint8_t rec[REC_HDR + 64];
    memset(rec, 0, sizeof(rec));
    recHdr(rec, UINT32_MAX, 64);
    int fd = openCipher();
    TEST_ASSERT_EQUAL(sizeof(rec), put(fd, rec, sizeof(rec)));
    TEST_ASSERT_EQUAL(64, get(fd, out, sizeof(out)));

    recHdr(big, 0, REC_MAX);
    TEST_ASSERT_EQUAL(REC_HDR + REC_MAX, put(fd, big, REC_HDR + REC_MAX));
    TEST_ASSERT_EQUAL(REC_MAX, get(fd, out, sizeof(out)));
    closeOk(fd);
}

/* ── Limits and clearing ───────────────────────────────────────────────── */

TEST(vfs_crypto, StreamsPerNode) {
    static const char *const single[] = {"x25519/public", "x25519/shared",
                                         "ed25519/public", "ed25519/sign",
                                         "poly1305"};
    int fds[4], one[5];
    for (size_t i = 0; i < 4; i++)
        TEST_ASSERT_GREATER_OR_EQUAL(0, fds[i] = openNode("chacha20"));
    TEST_ASSERT_EQUAL(-EBUSY, openNode("chacha20"));
    for (size_t i = 0; i < 5; i++) {
        TEST_ASSERT_GREATER_OR_EQUAL(0, one[i] = openNode(single[i]));
        TEST_ASSERT_EQUAL_MESSAGE(-EBUSY, openNode(single[i]), single[i]);
    }
    closeOk(fds[2]);
    TEST_ASSERT_GREATER_OR_EQUAL(0, openNode("chacha20"));
    closeOk(one[4]);
    TEST_ASSERT_GREATER_OR_EQUAL(0, openNode("poly1305"));
}

#define SECRET 0xA5
#define TRACK_MAX 32
static struct {
    uint8_t *ptr;
    size_t size;
} track[TRACK_MAX];
static size_t tracked, freed, leaks;

static void onMalloc(void *ptr, size_t size) {
    if (tracked < TRACK_MAX) {
        track[tracked].ptr = ptr;
        track[tracked++].size = size;
    }
}

static void onFree(void *ptr) {
    for (size_t i = 0; i < tracked; i++) {
        if (track[i].ptr != ptr)
            continue;
        freed++;
        for (size_t b = 0; b < track[i].size; b++)
            leaks += track[i].ptr[b] != 0;
        track[i].ptr = NULL;
    }
}

/* Feed secrets through every kind of stream. */
static void useSecrets(void) {
    static uint8_t out[3000];
    uint8_t rec[REC_HDR];
    memset(big, SECRET, 3000 + KEY);
    int fd = openNode("ed25519/sign");
    TEST_ASSERT_EQUAL(KEY + 10, put(fd, big, KEY + 10));
    TEST_ASSERT_EQUAL(2990, put(fd, big, 2990)); /* outgrows the first buffer */
    TEST_ASSERT_EQUAL(64, get(fd, out, 64));
    int cipher = openCipher();
    recHdr(rec, 1, 3000);
    TEST_ASSERT_EQUAL(REC_HDR, put(cipher, rec, REC_HDR));
    TEST_ASSERT_EQUAL(3000, put(cipher, big, 3000));
    TEST_ASSERT_EQUAL(3000, get(cipher, out, 3000));
}

TEST(vfs_crypto, FreedMemoryHoldsNoSecret) {
    tracked = freed = leaks = 0;
    DummyExtramHooks(onMalloc, onFree);
    useSecrets();
    int rc = drv->Destroy(drv);
    DummyExtramHooks(NULL, NULL);
    drv = NULL;
    TEST_ASSERT_EQUAL(0, rc);
    TEST_ASSERT_GREATER_THAN(3, freed); /* two streams, and a buffer regrown */
    TEST_ASSERT_EQUAL(tracked, freed);
    TEST_ASSERT_EQUAL(0, leaks);
}

TEST_GROUP_RUNNER(vfs_crypto) {
    RUN_TEST_CASE(vfs_crypto, BadGrantRefused);
    RUN_TEST_CASE(vfs_crypto, GrantWithoutBackingRefused);
    RUN_TEST_CASE(vfs_crypto, UngrantedAndUnknownNodesAreAbsent);
    RUN_TEST_CASE(vfs_crypto, ListingShowsGrantedNodesOnly);
    RUN_TEST_CASE(vfs_crypto, StatTellsDirectoriesFromNodes);
    RUN_TEST_CASE(vfs_crypto, ClosedDescriptorRefused);
    RUN_TEST_CASE(vfs_crypto, EachNodePassesItsInputs);
    RUN_TEST_CASE(vfs_crypto, SplitInputAndPartialReads);
    RUN_TEST_CASE(vfs_crypto, EarlyReadKeepsTheStream);
    RUN_TEST_CASE(vfs_crypto, WritePastFixedInputRefusedWhole);
    RUN_TEST_CASE(vfs_crypto, BackendErrorReachesTheReader);
    RUN_TEST_CASE(vfs_crypto, MessageLimits);
    RUN_TEST_CASE(vfs_crypto, CipherRunsRecordAfterRecord);
    RUN_TEST_CASE(vfs_crypto, CipherSplitWritesAndReads);
    RUN_TEST_CASE(vfs_crypto, CipherWriteStopsAtEachBoundary);
    RUN_TEST_CASE(vfs_crypto, CipherBadRecordEndsTheStream);
    RUN_TEST_CASE(vfs_crypto, CipherBackendErrorEndsTheStream);
    RUN_TEST_CASE(vfs_crypto, CipherLastBlockAndLargestRecord);
    RUN_TEST_CASE(vfs_crypto, StreamsPerNode);
    RUN_TEST_CASE(vfs_crypto, FreedMemoryHoldsNoSecret);
}
