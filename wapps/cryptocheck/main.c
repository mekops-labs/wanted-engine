/* SPDX-License-Identifier: Apache-2.0 */

/* cryptocheck: every /dev/crypto node against its RFC vectors, an SSH packet
 * built and opened with them, and forged signatures. Prints TAP. */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define DEV "/dev/crypto/"
#define KEY_LEN 32
#define NONCE_LEN 12
#define SIG_LEN 64
#define TAG_LEN 16
#define LEN_LEN 4 /* an SSH packet's length field */
#define CHUNK 7   /* splits every input at odd places */
#define BUF_LEN 256

static int failures;
static int testNo;

static void say(const char *s) { write(STDOUT_FILENO, s, strlen(s)); }

static void report(int ok, const char *name) {
    testNo++;
    char num[3] = {(char)('0' + testNo / 10), (char)('0' + testNo % 10), 0};
    say(ok ? "ok " : "not ok ");
    say(num[0] == '0' ? num + 1 : num);
    say(" ");
    say(name);
    say("\n");
    failures += !ok;
}

static int nibble(char c) { return c <= '9' ? c - '0' : c - 'a' + 10; }

static size_t unhex(const char *hex, uint8_t *out) {
    size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; i++)
        out[i] = (uint8_t)(nibble(hex[2 * i]) << 4 | nibble(hex[2 * i + 1]));
    return n;
}

static int feed(int fd, const uint8_t *in, size_t len) {
    while (len > 0) {
        size_t n = len < CHUNK ? len : CHUNK;
        if (write(fd, in, n) != (ssize_t)n)
            return -1;
        in += n;
        len -= n;
    }
    return 0;
}

static int drain(int fd, uint8_t *out, size_t len) {
    size_t have = 0;
    while (have < len) {
        ssize_t n = read(fd, out + have, len - have);
        if (n <= 0)
            return -1;
        have += (size_t)n;
    }
    return 0;
}

/* One operation: all of `in`, then `len` bytes of result. */
static int once(const char *path, const uint8_t *in, size_t inLen, uint8_t *out,
                size_t len) {
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return -1;
    int rc = feed(fd, in, inLen) == 0 && drain(fd, out, len) == 0 ? 0 : -1;
    close(fd);
    return rc;
}

static const struct {
    const char *name;
    const char *path;
    const char *in;
    const char *out;
} vectors[] = {
    {"x25519 scalar multiplication (RFC 7748 5.2)", DEV "x25519/shared",
     "a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4"
     "e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c",
     "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"},
    {"x25519 public key (RFC 7748 6.1)", DEV "x25519/public",
     "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",
     "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"},
    {"x25519 shared secret (RFC 7748 6.1)", DEV "x25519/shared",
     "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"
     "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",
     "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"},
    {"ed25519 public key (RFC 8032 test 1)", DEV "ed25519/public",
     "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"},
    {"ed25519 signature, empty message (RFC 8032 test 1)", DEV "ed25519/sign",
     "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
     "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
     "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
    {"ed25519 signature (RFC 8032 test 2)", DEV "ed25519/sign",
     "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb"
     "72",
     "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
     "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
    {"poly1305 tag (RFC 8439 2.5.2)", DEV "poly1305",
     "85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b"
     "43727970746f6772617068696320466f72756d2052657365617263682047726f"
     "7570",
     "a8061dc1305136c6c22b8baf0c0127a9"},
};

static void checkVectors(void) {
    static uint8_t in[BUF_LEN], want[BUF_LEN], got[BUF_LEN];
    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        size_t inLen = unhex(vectors[i].in, in);
        size_t len = unhex(vectors[i].out, want);
        report(once(vectors[i].path, in, inLen, got, len) == 0 &&
                   memcmp(got, want, len) == 0,
               vectors[i].name);
    }
}

/* A peer key of small order gives an all-zero secret. */
static void checkZeroSecret(void) {
    uint8_t in[2 * KEY_LEN], out[KEY_LEN];
    memset(in, 0, sizeof(in));
    in[KEY_LEN] = 1;
    int fd = open(DEV "x25519/shared", O_RDWR);
    int ok = fd >= 0 && feed(fd, in, sizeof(in)) == 0 &&
             read(fd, out, sizeof(out)) < 0 && errno == EBADMSG;
    close(fd);
    report(ok, "x25519 all-zero secret refused");
}

/* ── chacha20 ────────────────────────────────────────────────────────────── */

static int openCipher(const uint8_t *key) {
    int fd = open(DEV "chacha20", O_RDWR);
    if (fd >= 0 && feed(fd, key, KEY_LEN) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* One record, in place. */
static int cipher(int fd, uint8_t counter, const uint8_t *nonce, uint8_t *data,
                  size_t len) {
    uint8_t hdr[20] = {counter};
    memcpy(hdr + 4, nonce, NONCE_LEN);
    hdr[16] = (uint8_t)len;
    hdr[17] = (uint8_t)(len >> 8);
    if (feed(fd, hdr, sizeof(hdr)) != 0 || feed(fd, data, len) != 0)
        return -1;
    return drain(fd, data, len);
}

static void rampKey(uint8_t *key, uint8_t first) {
    for (int i = 0; i < KEY_LEN; i++)
        key[i] = (uint8_t)(first + i);
}

static void checkCipher(void) {
    static const char text[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only "
        "one tip for the future, sunscreen would be it.";
    static const char ciphertext[] =
        "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
        "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
        "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
        "5af90bbf74a35be6b40b8eedf2785e42874d";
    static const uint8_t nonce[NONCE_LEN] = {0, 0, 0, 0, 0, 0, 0, 0x4a};
    static uint8_t want[BUF_LEN], buf[BUF_LEN];
    uint8_t key[KEY_LEN];
    size_t len = unhex(ciphertext, want);

    rampKey(key, 0);
    int fd = openCipher(key);
    memcpy(buf, text, len);
    report(cipher(fd, 1, nonce, buf, len) == 0 && memcmp(buf, want, len) == 0,
           "chacha20 encryption (RFC 8439 2.4.2)");
    report(cipher(fd, 1, nonce, buf, len) == 0 && memcmp(buf, text, len) == 0,
           "chacha20 decryption on the same stream");
    close(fd);
}

/* ── An SSH packet, chacha20-poly1305@openssh.com ────────────────────────── */

/* The tag key is the first 32 bytes of key stream block 0. */
static int packetTag(int payload, const uint8_t *nonce, const uint8_t *wire,
                     size_t len, uint8_t *tag) {
    static uint8_t in[BUF_LEN];
    memset(in, 0, KEY_LEN);
    if (cipher(payload, 0, nonce, in, KEY_LEN) != 0)
        return -1;
    memcpy(in + KEY_LEN, wire, len);
    return once(DEV "poly1305", in, KEY_LEN + len, tag, TAG_LEN);
}

static void checkPacket(void) {
    /* Sequence number 7, keys 00..1f (payload) and 20..3f (length). The wire
     * bytes come from an implementation that shares no code with this one. */
    static const char plainHex[] = "0000001005020000000568656c6c6faaaaaaaaaa";
    static const char wireHex[] =
        "a39afcba2d4415434e86423b0001d45a7d257986ef8f016677e875bb2c2c1be2"
        "6e33c3de";
    static const uint8_t nonce[NONCE_LEN] = {[NONCE_LEN - 1] = 7};
    static uint8_t plain[BUF_LEN], wire[BUF_LEN], buf[BUF_LEN];
    uint8_t key[KEY_LEN], tag[TAG_LEN];
    size_t len = unhex(plainHex, plain);
    unhex(wireHex, wire);

    rampKey(key, 0);
    int payload = openCipher(key);
    rampKey(key, KEY_LEN);
    int length = openCipher(key);

    memcpy(buf, plain, len);
    report(cipher(length, 0, nonce, buf, LEN_LEN) == 0 &&
               cipher(payload, 1, nonce, buf + LEN_LEN, len - LEN_LEN) == 0 &&
               packetTag(payload, nonce, buf, len, tag) == 0 &&
               memcmp(buf, wire, len) == 0 &&
               memcmp(tag, wire + len, TAG_LEN) == 0,
           "ssh packet sealed");

    memcpy(buf, wire, len);
    report(packetTag(payload, nonce, buf, len, tag) == 0 &&
               memcmp(tag, wire + len, TAG_LEN) == 0 &&
               cipher(length, 0, nonce, buf, LEN_LEN) == 0 &&
               cipher(payload, 1, nonce, buf + LEN_LEN, len - LEN_LEN) == 0 &&
               memcmp(buf, plain, len) == 0,
           "ssh packet opened");
    close(length);
    close(payload);
}

/* A signature made without a private key: R is the identity and S is 0. Under a
 * key of small order it holds for about one message in eight. */
static int forgeryAccepted(const uint8_t *key) {
    static uint8_t in[KEY_LEN + SIG_LEN + 1];
    char verdict[2];
    memset(in, 0, sizeof(in));
    memcpy(in, key, KEY_LEN);
    in[KEY_LEN] = 1;
    for (int m = 0; m < 64; m++) {
        in[KEY_LEN + SIG_LEN] = (uint8_t)m;
        if (once("/dev/ed25519", in, sizeof(in), (uint8_t *)verdict,
                 sizeof(verdict)) != 0 ||
            memcmp(verdict, "fa", 2) != 0)
            return 1;
    }
    return 0;
}

static void checkSmallOrderKeys(void) {
    static const char *const keys[] = {
        "0000000000000000000000000000000000000000000000000000000000000000",
        "0100000000000000000000000000000000000000000000000000000000000000",
        "26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05",
        "c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a",
        "ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
        "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f"};
    uint8_t key[KEY_LEN];
    int accepted = 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        unhex(keys[i], key);
        accepted += forgeryAccepted(key);
        key[KEY_LEN - 1] |= 0x80; /* the other sign of x */
        accepted += forgeryAccepted(key);
    }
    report(accepted == 0, "ed25519 forgeries under small-order keys refused");
}

/* Stop the engine, which would otherwise respawn the supervisor. */
static void poweroff(void) {
    int fd = open("/dev/wanted/ctl", O_WRONLY);
    if (fd >= 0) {
        write(fd, "poweroff", 8);
        close(fd);
    }
}

int main(void) {
    say("TAP version 13\n1..13\n");
    checkVectors();
    checkZeroSecret();
    checkCipher();
    checkPacket();
    checkSmallOrderKeys();
    say(failures == 0 ? "# cryptocheck: all passed\n"
                      : "# cryptocheck: FAILURES\n");
    poweroff();
    return failures != 0;
}
