/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vfs-internal.h"
#include <debug_trace.h>
#include <platform.h>
#include <vfs-ble.h>
#include <vfs-drivers.h>
#include <vfs.h>
#include <wanted-api.h>
#include <wanted-autoconf.h>
#include <wanted_log.h>
#include <wanted_malloc.h>
#include <wapp-burst.h>

/* BLE driver: /dev/ble/{state,peer/,gatt/}. One wapp owns the GATT set from
 * its first open of gatt/<name>; the core owns the queues, value stores, peer
 * state machine, and timers over one platform backing. */

static const char id[] = {'B', 'l', 'E', 'd'};

#define BLE_MAX_FDS 16
#define BLE_CTL_MAX 128
#define BLE_DEFAULT_MTU 23
#define BLE_ATT_HDR_LEN 3
#define BLE_SLEEP_NS 1000000ULL /* 1 ms */
#define BLE_NS_PER_MS 1000000ULL
#define BLE_NS_PER_S 1000000000ULL
#define BLE_MS_PER_S 1000ULL
#define BLE_UNIX_MIN 946684800ULL /* 2000-01-01T00:00:00Z */

#define BLE_WINDOW_DEFAULT_S 120U
#define BLE_WINDOW_MIN_S 10U
#define BLE_WINDOW_MAX_S 600U
#define BLE_PAIR_TIMEOUT_MS 30000ULL
#define BLE_L2CAP_CLAIM_HOLD_MS 30000ULL
#define BLE_ATT_TIMEOUT_MS 30000ULL
#define BLE_TX_RETRY_MS 10ULL

/* A queue holds at most byteCap / BLE_QUEUE_MIN_ITEM values. */
#define BLE_QUEUE_MIN_ITEM 8U

/* Text files: one buffer per open text node, sized for the longest render. */
#define BLE_TEXT_SLOTS 3
#define BLE_TEXT_DIGITS 20 /* a uint64_t in decimal */
#define BLE_TEXT_HDR_MAX 160
#define BLE_TEXT_CHR_MAX                                                       \
    (3U * (sizeof("gatt..tx_values=\n") + BLE_NAME_MAX + BLE_TEXT_DIGITS))
#define BLE_TEXT_BOND_MAX                                                      \
    (sizeof("addr= last=\n") + ((size_t)BLE_ADDR_LEN * 2U) + BLE_TEXT_DIGITS)
#define BLE_TEXT_PEER_MAX                                                      \
    (BLE_TEXT_HDR_MAX +                                                        \
     ((size_t)CONFIG_WANTED_BLE_GATT_MAX_CHRS * BLE_TEXT_CHR_MAX))
#define BLE_TEXT_BONDS_MAX                                                     \
    ((size_t)CONFIG_WANTED_BLE_MAX_BONDS * BLE_TEXT_BOND_MAX)
#define BLE_TEXT_MAX                                                           \
    (BLE_TEXT_PEER_MAX > BLE_TEXT_BONDS_MAX ? BLE_TEXT_PEER_MAX                \
                                            : BLE_TEXT_BONDS_MAX)

/* Every slot holds a reassembled extended advertisement. */
#define BLE_ADV_SLOT_MAX BLE_ADV_EXT_MAX

#ifdef CONFIG_WANTED_BLE_CENTRAL
#define BLE_CENTRAL_MAX_SVCS 16U
#define BLE_CENTRAL_MAX_CHRS 64U
#define BLE_CENTRAL_DIR_NAME 52U
#define BLE_TEXT_CENTRAL_MAX 320U
#define BLE_CENTRAL_CONN_DEFAULT_S 10U
#define BLE_CENTRAL_CONN_MIN_S 1U
#define BLE_CENTRAL_CONN_MAX_S 60U
#define BLE_CENTRAL_PAIR_NONE 0U
#define BLE_CENTRAL_PAIR_COMPARE 1U
#define BLE_CENTRAL_PAIR_PASSKEY 2U
#define BLE_CENTRAL_PAIR_DISPLAY 3U
#define BLE_ATT_OP_READ 1U
#define BLE_ATT_OP_WRITE 2U
#define BLE_ATT_OP_SUB 3U
#define BLE_REASON_MAX 32U
#endif

#define BLE_GRANT_SCAN (1U << 0)
#define BLE_GRANT_GATT (1U << 1)
#define BLE_GRANT_BEACON (1U << 2)
#define BLE_GRANT_CENTRAL (1U << 3)
#define BLE_GRANT_L2CAP (1U << 4)

#define BLE_NODE_ROOT 0
#define BLE_NODE_STATE 1
#define BLE_NODE_PEER_DIR 2
#define BLE_NODE_PEER_STATE 3
#define BLE_NODE_PEER_CTL 4
#define BLE_NODE_PEER_BONDS 5
#define BLE_NODE_GATT_DIR 6
#define BLE_NODE_GATT_CHR 7
#define BLE_NODE_SCAN_CTL 8
#define BLE_NODE_SCAN_ADV 9
#define BLE_NODE_CENTRAL_DIR 10
#define BLE_NODE_CENTRAL_CTL 11
#define BLE_NODE_CENTRAL_STATE 12
#define BLE_NODE_CENTRAL_GATT_DIR 13
#define BLE_NODE_CENTRAL_SVC_DIR 14
#define BLE_NODE_CENTRAL_CHR_DIR 15
#define BLE_NODE_CENTRAL_PROPS 16
#define BLE_NODE_CENTRAL_VALUE 17
#define BLE_NODE_CENTRAL_CMD 18
#define BLE_NODE_CENTRAL_NOTIFY 19
#define BLE_NODE_L2CAP_DIR 20
#define BLE_NODE_L2CAP_CHAN 21

typedef struct ble_byte_queue_t {
    uint8_t *bytes;
    uint16_t *lens;
    size_t byteCap;
    size_t itemCap;
    size_t headByte;
    size_t usedBytes;
    size_t headItem;
    size_t count;
} ble_byte_queue_t;

typedef struct ble_chr_rt_t {
    ble_byte_queue_t rx;
    ble_byte_queue_t tx;
    uint8_t *value;
    uint16_t valueLen;
    bool hasRx;
    bool hasTx;
    bool hasValue;
    bool subNotify;
    bool subIndicate;
    uint32_t rxDropped;
} ble_chr_rt_t;

/* Outcome slot of the writer whose indication is in flight. */
typedef struct ble_ind_wait_t {
    bool done;
    int status;
} ble_ind_wait_t;

typedef struct ble_actions_t {
    bool stopAdv;
    bool startAdv;
    ble_adv_cfg_t advCfg;
    bool disconnect;
    bool pairReply;
    bool pairConfirm;
    bool centralDisconnect;
    bool centralPairCancel;
#ifdef CONFIG_WANTED_BLE_L2CAP
    uint8_t l2capDisc; /* bit per channel to disconnect */
#endif
} ble_actions_t;

#ifdef CONFIG_WANTED_BLE_SCAN
typedef struct ble_adv_entry_t {
    uint64_t tMs;
    uint8_t addr[BLE_ADDR_LEN];
    ble_addr_type_t addrType;
    int8_t rssi;
    ble_adv_kind_t kind;
    uint16_t len;
} ble_adv_entry_t;
#endif

#ifdef CONFIG_WANTED_BLE_L2CAP
typedef struct ble_l2cap_rt_t {
    char name[BLE_NAME_MAX + 1];
    uint16_t psm;
    ble_sec_t security;
    uint16_t maxSdu;
    uint16_t peerMtu; /* SDU size the central accepts, 0 while closed */
    const struct vfs_driver_ctx_t *owner;
    size_t openCount;
    bool open;
    bool rxStalled;   /* the backing holds an SDU until l2cap_rx_ready */
    const void *sock; /* the socket entry that holds the channel */
    bool sockListen;
    bool sockOpen; /* a listener is open, or a connect entry is running */
    bool claimed;  /* a connection descriptor holds the channel */
    uint64_t openedAtMs;
    ble_byte_queue_t rx;
} ble_l2cap_rt_t;
#endif

#ifdef CONFIG_WANTED_BLE_CENTRAL
typedef struct ble_csvc_t {
    uint16_t startHandle;
    uint16_t endHandle;
    wanted_ble_uuid_t uuid;
    char dirName[BLE_CENTRAL_DIR_NAME];
} ble_csvc_t;

typedef struct ble_cchr_t {
    uint16_t valHandle;
    uint16_t cccdHandle;
    uint8_t svcIdx;
    uint8_t props;
    wanted_ble_uuid_t uuid;
    char dirName[BLE_CENTRAL_DIR_NAME];
    bool notifyOpen;
    ble_byte_queue_t *notifyRx; /* pool entry while notifyOpen */
} ble_cchr_t;

typedef struct ble_central_t {
    const struct vfs_driver_ctx_t *owner;
    size_t openCount;
    ble_central_state_t state;
    uint32_t connGen;
    uint8_t addr[BLE_ADDR_LEN];
    ble_addr_type_t addrType;
    uint16_t mtu;
    ble_central_sec_t security;
    uint64_t connDeadlineMs;
    bool connTimedOut;
    bool discFailed;

    uint8_t pairWaitKind;
    uint32_t pairCode;
    uint64_t pairDeadlineMs;
    bool hasPairResult;
    bool pairOk;
    bool pairTimedOut; /* drop the backing's late result for that pairing */
    char pairFailReason[BLE_REASON_MAX];
    uint8_t attErr;
    char connErr[BLE_REASON_MAX];
    uint32_t notifyDropped;

    ble_csvc_t svcs[BLE_CENTRAL_MAX_SVCS];
    size_t svcCount;
    ble_cchr_t chrs[BLE_CENTRAL_MAX_CHRS];
    size_t chrCount;

    bool attPending;
    bool attOrphan; /* no waiter: the slot frees itself on completion */
    uint8_t attOp;
    uint32_t attGen;
    bool attDone;
    int attStatus;
    uint8_t attOpErr;
    uint8_t readBuf[BLE_GATT_MAX_LEN];
    size_t readLen;
    uint64_t attDeadlineMs;
} ble_central_t;
#endif

static struct {
    platform_mutex_t *lock;
    void *opsCtx;
    const struct vfs_driver_ctx_t *gattOwner;
    size_t gattOpenCount;
    uint64_t windowDeadlineMs;
    uint64_t connPairDeadlineMs;
    uint64_t pairDeadlineMs;
    size_t bondCount;
    ble_ind_wait_t *indWait; /* NULL once its writer has left */
    uint64_t indDeadlineMs;
#ifdef CONFIG_WANTED_BLE_SCAN
    const struct vfs_driver_ctx_t *scanOwner;
    size_t scanGrants; /* drivers granted scan; the ring lives while >0 */
    size_t scanOpenCount;
    ble_adv_entry_t *advRing;
    uint8_t *advData;
    size_t advHead;
    size_t advCount;
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    size_t centralGrants; /* drivers granted central; the pool lives while >0 */
#endif
    size_t waiterCount;
    plat_ready_t *waiters[CONFIG_WANTED_MAX_WAPPS];

    ble_gatt_table_t table;
    ble_bond_t bonds[CONFIG_WANTED_BLE_MAX_BONDS];
    ble_gatt_svc_t svcs[CONFIG_WANTED_BLE_GATT_MAX_SVCS];
#ifdef CONFIG_WANTED_BLE_CENTRAL
    ble_byte_queue_t notifyPool[CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES];
#endif
    ble_backing_ops_t ops;
    ble_gatt_chr_t chrs[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
#ifdef CONFIG_WANTED_BLE_L2CAP
    ble_l2cap_rt_t l2cap[CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS];
#endif
    ble_chr_rt_t chrRt[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
#ifdef CONFIG_WANTED_BLE_CENTRAL
    ble_central_t central;
#endif

    uint32_t advDropped;
    uint32_t pairCode;
    uint16_t mtu;
    uint16_t indChr;

    bool hasBacking;
    bool controllerReady;
    uint8_t advSets;
    bool extScan;
#ifdef CONFIG_WANTED_BLE_CENTRAL
    uint8_t notifyPoolUsed; /* bit i: notifyPool[i] is taken */
#endif
    bool tableValid;
    uint8_t svcCount;
    uint8_t chrCount;
    bool connected;
    bool encrypted;
    bool bondedLink;
    bool advRunning;
    bool advWithName;
    bool advFilterAccept;
    bool windowOpen;
    bool connNeedsPair;
    bool pairWaiting;
    bool indPending;
#ifdef CONFIG_WANTED_BLE_SCAN
    bool scanRunning;
    bool scanWanted; /* owner's last scan start, restarted after a reset */
    bool scanWantActive;
    ble_addr_filter_t scanWantFilter;
#endif
#ifdef CONFIG_WANTED_BLE_L2CAP
    uint8_t l2capCount;
#endif
    uint8_t peerAddr[BLE_ADDR_LEN];
    char namePrefix[BLE_PREFIX_MAX + 1];
    char chrNames[CONFIG_WANTED_BLE_GATT_MAX_CHRS][BLE_NAME_MAX + 1];
} core;

static volatile int peerStateSnap = BLE_PEER_OFF;
static volatile int peerWindowSnap = 0;

struct ble_fd_t {
    bool used;
    uint8_t node;
    uint8_t svcIdx;
    uint8_t chrIdx;
    bool nonblock;
    bool ownsGatt;
    bool ownsScan;
    bool ownsCentral;
    bool ownsL2cap;
    uint32_t connGen;
    int textSlot; /* -1 when the node is not a text file */
    size_t textLen;
    size_t offset;
};

struct vfs_driver_ctx_t {
    uint8_t grants;
    int wakeFd;
    plat_ready_t *ready;
    char *textPool; /* BLE_TEXT_SLOTS buffers of textCap bytes */
    size_t textCap;
    bool textUsed[BLE_TEXT_SLOTS];
    struct ble_fd_t fds[BLE_MAX_FDS];
};

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static void ensureLock(void) {
    if (core.lock == NULL)
        core.lock = PlatformMutexNew();
}

static uint64_t nowMs(void) {
    plat_timestamp_t ns = 0;
    if (PlatformClockGetTime(PLAT_CLOCKID_MONOTONIC, &ns) < 0)
        return 0;
    return ns / BLE_NS_PER_MS;
}

static uint64_t nowUtcSec(void) {
    plat_timestamp_t ns = 0;
    if (PlatformClockGetTime(PLAT_CLOCKID_REALTIME, &ns) < 0)
        return 0;
    uint64_t sec = ns / BLE_NS_PER_S;
    return sec >= BLE_UNIX_MIN ? sec : 0;
}

/* [A-Za-z0-9_-], 1..BLE_NAME_MAX characters. */
static bool validName(const char *s, size_t n) {
    if (n == 0 || n > BLE_NAME_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

static bool validPrefix(const char *s, size_t n) {
    if (n == 0 || n > BLE_PREFIX_MAX)
        return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20U || c > 0x7EU)
            return false;
    }
    return true;
}

static bool uuidIsZero(const wanted_ble_uuid_t *u) {
    if (!u->is128)
        return u->u16 == 0;
    for (size_t i = 0; i < sizeof(u->u128); i++) {
        if (u->u128[i] != 0)
            return false;
    }
    return true;
}

static int hexVal(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static int parseHexAddr(const char *s, size_t len, uint8_t out[BLE_ADDR_LEN]) {
    if (len != (size_t)BLE_ADDR_LEN * 2U)
        return -EINVAL;
    for (size_t i = 0; i < BLE_ADDR_LEN; i++) {
        int hi = hexVal(s[i * 2U]);
        int lo = hexVal(s[(i * 2U) + 1U]);
        if (hi < 0 || lo < 0)
            return -EINVAL;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

static void formatHexAddr(const uint8_t addr[BLE_ADDR_LEN], char out[13]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < BLE_ADDR_LEN; i++) {
        out[i * 2U] = hex[(addr[i] >> 4) & 0x0FU];
        out[(i * 2U) + 1U] = hex[addr[i] & 0x0FU];
    }
    out[(size_t)BLE_ADDR_LEN * 2U] = '\0';
}

static int parseUint(const char *s, size_t len, uint32_t *out) {
    if (len == 0 || len > 9)
        return -EINVAL;
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -EINVAL;
        v = v * 10U + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return 0;
}

/* ── Byte-ring queues ────────────────────────────────────────────────────── */

static int qInitExact(ble_byte_queue_t *q, size_t byteCap, size_t itemCap) {
    if (itemCap == 0)
        itemCap = 1;
    memset(q, 0, sizeof(*q));
    q->bytes = WantedMalloc(byteCap);
    q->lens = WantedMalloc(itemCap * sizeof(uint16_t));
    if (q->bytes == NULL || q->lens == NULL) {
        WantedFree(q->bytes);
        WantedFree(q->lens);
        memset(q, 0, sizeof(*q));
        return -ENOMEM;
    }
    q->byteCap = byteCap;
    q->itemCap = itemCap;
    return 0;
}

static int qInit(ble_byte_queue_t *q, size_t byteCap) {
    return qInitExact(q, byteCap, byteCap / BLE_QUEUE_MIN_ITEM);
}

static void qFree(ble_byte_queue_t *q) {
    WantedFree(q->bytes);
    WantedFree(q->lens);
    memset(q, 0, sizeof(*q));
}

static void qClear(ble_byte_queue_t *q) {
    q->headByte = 0;
    q->usedBytes = 0;
    q->headItem = 0;
    q->count = 0;
}

static void qDropOldest(ble_byte_queue_t *q) {
    if (q->count == 0)
        return;
    uint16_t len = q->lens[q->headItem];
    q->headByte = (q->headByte + len) % q->byteCap;
    q->usedBytes -= len;
    q->headItem = (q->headItem + 1) % q->itemCap;
    q->count--;
}

static void qCopyOut(const ble_byte_queue_t *q, uint8_t *dst, size_t len) {
    if (len == 0)
        return;
    size_t first = q->byteCap - q->headByte;
    if (len <= first) {
        memcpy(dst, q->bytes + q->headByte, len);
    } else {
        memcpy(dst, q->bytes + q->headByte, first);
        memcpy(dst + first, q->bytes, len - first);
    }
}

static void qCopyIn(ble_byte_queue_t *q, const uint8_t *src, size_t len) {
    if (len == 0)
        return;
    size_t wpos = (q->headByte + q->usedBytes) % q->byteCap;
    size_t first = q->byteCap - wpos;
    if (len <= first) {
        memcpy(q->bytes + wpos, src, len);
    } else {
        memcpy(q->bytes + wpos, src, first);
        memcpy(q->bytes, src + first, len - first);
    }
}

/* Pop one item. Returns 1 if popped, 0 if empty, -EINVAL if `outCap` < item. */
static int qPop(ble_byte_queue_t *q, uint8_t *out, size_t outCap,
                size_t *outLen) {
    if (q->count == 0)
        return 0;
    uint16_t len = q->lens[q->headItem];
    if (outCap < len)
        return -EINVAL;
    qCopyOut(q, out, len);
    q->headByte = (q->headByte + len) % q->byteCap;
    q->usedBytes -= len;
    q->headItem = (q->headItem + 1) % q->itemCap;
    q->count--;
    *outLen = len;
    return 1;
}

#ifdef CONFIG_WANTED_BLE_L2CAP
/* Copy up to `cap` bytes from the head, across item boundaries, and consume
 * them. */
static size_t qReadStream(ble_byte_queue_t *q, uint8_t *out, size_t cap) {
    size_t got = 0;
    while (got < cap && q->count > 0) {
        size_t len = q->lens[q->headItem];
        size_t rem = cap - got;
        bool whole = len <= rem;
        size_t take = whole ? len : rem;
        qCopyOut(q, out + got, take);
        q->headByte = (q->headByte + take) % q->byteCap;
        q->usedBytes -= take;
        if (whole) {
            q->headItem = (q->headItem + 1) % q->itemCap;
            q->count--;
        } else {
            q->lens[q->headItem] = (uint16_t)(len - take);
        }
        got += take;
    }
    return got;
}
#endif

static uint32_t qPushDrop(ble_byte_queue_t *q, const uint8_t *data,
                          size_t len) {
    uint32_t dropped = 0;
    if (len > q->byteCap)
        return 1;
    while (q->usedBytes + len > q->byteCap || q->count >= q->itemCap) {
        qDropOldest(q);
        dropped++;
    }
    qCopyIn(q, data, len);
    size_t slot = (q->headItem + q->count) % q->itemCap;
    q->lens[slot] = (uint16_t)len;
    q->usedBytes += len;
    q->count++;
    return dropped;
}

static int qPush(ble_byte_queue_t *q, const uint8_t *data, size_t len) {
    if (len > q->byteCap)
        return -EMSGSIZE;
    if (q->usedBytes + len > q->byteCap || q->count >= q->itemCap)
        return -EAGAIN;
    qCopyIn(q, data, len);
    size_t slot = (q->headItem + q->count) % q->itemCap;
    q->lens[slot] = (uint16_t)len;
    q->usedBytes += len;
    q->count++;
    return 0;
}

/* ── Waiter tracking ─────────────────────────────────────────────────────── */

static void waitAddLocked(plat_ready_t *r) {
    if (r == NULL)
        return;
    for (size_t i = 0; i < core.waiterCount; i++) {
        if (core.waiters[i] == r)
            return;
    }
    if (core.waiterCount < CONFIG_WANTED_MAX_WAPPS)
        core.waiters[core.waiterCount++] = r;
}

static void waitDelLocked(const plat_ready_t *r) {
    if (r == NULL)
        return;
    for (size_t i = 0; i < core.waiterCount; i++) {
        if (core.waiters[i] != r)
            continue;
        core.waiters[i] = core.waiters[--core.waiterCount];
        return;
    }
}

static void notifyWaitersLocked(void) {
    for (size_t i = 0; i < core.waiterCount; i++)
        PlatformReadyRaise(core.waiters[i]);
}

/* End the in-flight indication and hand `status` to its writer. */
static void finishIndicationLocked(int status) {
    if (!core.indPending)
        return;
    core.indPending = false;
    if (core.indWait != NULL) {
        core.indWait->done = true;
        core.indWait->status = status;
        core.indWait = NULL;
    }
    notifyWaitersLocked();
}

/* Sleep unlocked until notified, `timeoutMs` elapses (0 = forever), or stopped.
 */
static int waitEvent(plat_ready_t *ready, int wakeFd, uint64_t timeoutMs) {
    if (ready != NULL) {
        int64_t limit =
            timeoutMs == 0 ? -1 : (int64_t)(timeoutMs * BLE_NS_PER_MS);
        int rc = PlatformReadyWait(ready, limit);
        PlatformMutexLock(core.lock);
        waitDelLocked(ready);
        PlatformMutexUnlock(core.lock);
        return rc == -EINTR ? -EINTR : 0;
    }
    WappBurstWaitBegin();
    int rc = PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC, BLE_SLEEP_NS, 0);
    WappBurstWaitEnd();
    if (rc == -EINTR || PlatformWakeRaised(wakeFd))
        return -EINTR;
    return 0;
}

/* ── Peer state & advertising reconciliation ─────────────────────────────── */

static ble_peer_state_t computePeerStateLocked(void) {
    if (!core.controllerReady)
        return BLE_PEER_OFF;
    if (core.connected)
        return core.bondedLink ? BLE_PEER_BONDED : BLE_PEER_CONNECTED;
    if (core.advRunning)
        return BLE_PEER_ADVERTISING;
    return BLE_PEER_IDLE;
}

static void updateSnapshotsLocked(void) {
    peerStateSnap = (int)computePeerStateLocked();
    peerWindowSnap = core.windowOpen ? 1 : 0;
}

/* Compute backing advertising changes under lock; executed after unlock. */
static void reconcileAdvLocked(ble_actions_t *act) {
    bool centralBusy = false;
#if defined(CONFIG_WANTED_BLE_CENTRAL) &&                                      \
    (CONFIG_WANTED_BLE_MAX_CONNECTIONS == 1)
    centralBusy = core.central.state != BLE_CENTRAL_IDLE;
#endif
    bool hasPeerSvc = core.tableValid;
#ifdef CONFIG_WANTED_BLE_L2CAP
    hasPeerSvc = hasPeerSvc || core.l2capCount > 0;
#endif
    bool wantAdv = core.controllerReady && hasPeerSvc && !core.connected &&
                   !centralBusy && (core.bondCount > 0 || core.windowOpen);
    bool wantWithName = core.windowOpen;
    bool wantFilterAccept = !core.windowOpen;

    if (!wantAdv) {
        if (core.advRunning) {
            act->stopAdv = true;
            core.advRunning = false;
        }
        updateSnapshotsLocked();
        return;
    }

    bool restart = !core.advRunning || core.advWithName != wantWithName ||
                   core.advFilterAccept != wantFilterAccept;
    if (restart) {
        if (core.advRunning)
            act->stopAdv = true;
        act->startAdv = true;
        act->advCfg.privAddr = true;
        act->advCfg.withName = wantWithName;
        act->advCfg.filterAccept = wantFilterAccept;
        act->advCfg.intervalMs = core.table.advIntervalMs;
        act->advCfg.namePrefix = core.namePrefix;
        act->advCfg.primarySvcUuid = core.svcs[0].uuid;
        act->advCfg.hasPrimarySvc = core.svcCount > 0;
        core.advRunning = true;
        core.advWithName = wantWithName;
        core.advFilterAccept = wantFilterAccept;
    }
    updateSnapshotsLocked();
}

static void execActions(const ble_actions_t *act) {
    if (!core.hasBacking)
        return;
    if (act->pairReply && core.ops.pair_reply != NULL)
        (void)core.ops.pair_reply(core.opsCtx, act->pairConfirm);
    if (act->centralPairCancel && core.ops.central_pair_cancel != NULL)
        (void)core.ops.central_pair_cancel(core.opsCtx);
    if (act->centralDisconnect && core.ops.central_disconnect != NULL)
        (void)core.ops.central_disconnect(core.opsCtx);
    if (act->disconnect && core.ops.disconnect != NULL)
        (void)core.ops.disconnect(core.opsCtx);
#ifdef CONFIG_WANTED_BLE_L2CAP
    for (uint8_t i = 0; i < CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS &&
                        core.ops.l2cap_disconnect != NULL;
         i++) {
        if (act->l2capDisc & (1U << i))
            (void)core.ops.l2cap_disconnect(core.opsCtx, i);
    }
#endif
    if (act->stopAdv && core.ops.peer_adv_stop != NULL)
        (void)core.ops.peer_adv_stop(core.opsCtx);
    if (act->startAdv && core.ops.peer_adv_start != NULL) {
        int rc = core.ops.peer_adv_start(core.opsCtx, &act->advCfg);
        if (rc < 0) {
            PlatformMutexLock(core.lock);
            if (!core.connected && core.advRunning &&
                core.advWithName == act->advCfg.withName &&
                core.advFilterAccept == act->advCfg.filterAccept) {
                core.advRunning = false;
                updateSnapshotsLocked();
            }
            PlatformMutexUnlock(core.lock);
        }
    }
}

#ifdef CONFIG_WANTED_BLE_CENTRAL
/* A link exists and pairing prompts can arrive. */
static bool centralLinkUpLocked(void) {
    return core.central.state == BLE_CENTRAL_DISCOVERING ||
           core.central.state == BLE_CENTRAL_READY;
}

static ble_byte_queue_t *notifyQTakeLocked(void) {
    for (size_t i = 0; i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES; i++) {
        uint8_t bit = (uint8_t)(1U << i);
        if (!(core.notifyPoolUsed & bit) && core.notifyPool[i].bytes != NULL) {
            core.notifyPoolUsed |= bit;
            qClear(&core.notifyPool[i]);
            return &core.notifyPool[i];
        }
    }
    return NULL;
}

static void notifyQGiveLocked(ble_byte_queue_t *q) {
    for (size_t i = 0; i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES; i++) {
        if (q == &core.notifyPool[i]) {
            qClear(q);
            core.notifyPoolUsed &= (uint8_t)~(1U << i);
        }
    }
}

static void copyReasonStr(char dst[BLE_REASON_MAX], const char *src) {
    if (src == NULL || src[0] == '\0') {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, BLE_REASON_MAX, "%s", src);
}

static void centralSetAttDoneLocked(int status, uint8_t attErr) {
    if (!core.central.attPending || core.central.attDone)
        return;
    core.central.attDone = true;
    core.central.attStatus = status;
    core.central.attOpErr = attErr;
    if (attErr != 0)
        core.central.attErr = attErr;
    if (core.central.attOrphan) {
        core.central.attPending = false;
        core.central.attOrphan = false;
    }
    notifyWaitersLocked();
}

static void centralClearDiscoveryLocked(void) {
    for (size_t i = 0; i < core.central.chrCount; i++) {
        if (core.central.chrs[i].notifyRx != NULL)
            notifyQGiveLocked(core.central.chrs[i].notifyRx);
        core.central.chrs[i].notifyRx = NULL;
        core.central.chrs[i].notifyOpen = false;
    }
    core.central.svcCount = 0;
    core.central.chrCount = 0;
    core.central.pairWaitKind = BLE_CENTRAL_PAIR_NONE;
    core.central.pairTimedOut = false;
    core.central.security = BLE_CENTRAL_SEC_NONE;
    core.central.mtu = 0;
}

static void centralEnterIdleLocked(const char *reason, ble_actions_t *act) {
    core.central.state = BLE_CENTRAL_IDLE;
    core.central.connGen++;
    centralClearDiscoveryLocked();
    centralSetAttDoneLocked(-ENOTCONN, 0);
    if (reason != NULL)
        copyReasonStr(core.central.connErr, reason);
    reconcileAdvLocked(act);
    notifyWaitersLocked();
}
#endif

/* An open window with room for a bond keeps bonded phones off the link. */
static bool windowWantsNewLocked(void) {
    return core.windowOpen && core.bondCount < CONFIG_WANTED_BLE_MAX_BONDS;
}

/* A bonded phone's link goes while the window is open, so a new phone can
 * find the device; it reconnects once the window closes. */
static void openWindowLocked(uint32_t secs, ble_actions_t *act) {
    core.windowOpen = true;
    core.windowDeadlineMs = nowMs() + (uint64_t)secs * BLE_MS_PER_S;
    if (core.connected && core.bondedLink && windowWantsNewLocked())
        act->disconnect = true;
    reconcileAdvLocked(act);
}

/* Advance pairing window, comparison, and ATT indication deadlines. */
static void checkTimersLocked(uint64_t now, ble_actions_t *act) {
    if (core.windowOpen && now >= core.windowDeadlineMs) {
        core.windowOpen = false;
        if (core.pairWaiting) {
            core.pairWaiting = false;
            act->pairReply = true;
            act->pairConfirm = false;
        }
        if (core.connected && !core.bondedLink) {
            core.connNeedsPair = false;
            act->disconnect = true;
        }
        reconcileAdvLocked(act);
    }

    if (core.pairWaiting && now >= core.pairDeadlineMs) {
        core.pairWaiting = false;
        act->pairReply = true;
        act->pairConfirm = false;
        if (core.connected && !core.bondedLink && core.windowOpen) {
            core.connNeedsPair = true;
            core.connPairDeadlineMs = now + BLE_PAIR_TIMEOUT_MS;
        }
        updateSnapshotsLocked();
    }

    if (core.connected && !core.bondedLink && core.connNeedsPair &&
        now >= core.connPairDeadlineMs) {
        core.connNeedsPair = false;
        act->disconnect = true;
    }

    if (core.indPending && now >= core.indDeadlineMs)
        finishIndicationLocked(-ETIMEDOUT);

#ifdef CONFIG_WANTED_BLE_L2CAP
    /* A channel the central opened for a running connect entry waits for a
     * claim only so long. */
    for (uint8_t i = 0; i < core.l2capCount; i++) {
        ble_l2cap_rt_t *rt = &core.l2cap[i];
        if (rt->open && !rt->claimed && rt->sock != NULL && !rt->sockListen &&
            now - rt->openedAtMs >= BLE_L2CAP_CLAIM_HOLD_MS) {
            rt->open = false;
            rt->peerMtu = 0;
            rt->rxStalled = false;
            qClear(&rt->rx);
            act->l2capDisc |= (uint8_t)(1U << i);
            notifyWaitersLocked();
        }
    }
#endif

#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.central.state == BLE_CENTRAL_CONNECTING &&
        now >= core.central.connDeadlineMs) {
        core.central.connTimedOut = true;
        act->centralDisconnect = true;
        centralEnterIdleLocked("timeout", act);
    }
    if (core.central.pairWaitKind != BLE_CENTRAL_PAIR_NONE &&
        now >= core.central.pairDeadlineMs) {
        core.central.pairWaitKind = BLE_CENTRAL_PAIR_NONE;
        core.central.hasPairResult = true;
        core.central.pairOk = false;
        core.central.pairTimedOut = true;
        copyReasonStr(core.central.pairFailReason, "timeout");
        act->centralPairCancel = true;
        notifyWaitersLocked();
    }
    if (core.central.attPending && !core.central.attDone &&
        now >= core.central.attDeadlineMs) {
        centralSetAttDoneLocked(-ETIMEDOUT, 0);
        if (core.central.state != BLE_CENTRAL_IDLE) {
            act->centralDisconnect = true;
            core.central.state = BLE_CENTRAL_IDLE;
            core.central.connGen++;
            centralClearDiscoveryLocked();
            copyReasonStr(core.central.connErr, "att_timeout");
            reconcileAdvLocked(act);
        }
        notifyWaitersLocked();
    }
#endif
}

static int findBondLocked(const uint8_t addr[BLE_ADDR_LEN]) {
    for (size_t i = 0; i < core.bondCount; i++) {
        if (memcmp(core.bonds[i].addr, addr, BLE_ADDR_LEN) == 0)
            return (int)i;
    }
    return -1;
}

static void upsertBondLocked(const uint8_t addr[BLE_ADDR_LEN],
                             uint64_t lastSeen) {
    int idx = findBondLocked(addr);
    if (idx >= 0) {
        if (lastSeen > 0)
            core.bonds[idx].lastSeen = lastSeen;
        return;
    }
    if (core.bondCount < CONFIG_WANTED_BLE_MAX_BONDS) {
        memcpy(core.bonds[core.bondCount].addr, addr, BLE_ADDR_LEN);
        core.bonds[core.bondCount].lastSeen = lastSeen;
        core.bondCount++;
    }
}

/* ── Board registration & lifecycle ──────────────────────────────────────── */

static void freeAllChrBuffersLocked(void) {
    for (size_t i = 0; i < CONFIG_WANTED_BLE_GATT_MAX_CHRS; i++) {
        ble_chr_rt_t *rt = &core.chrRt[i];
        if (rt->hasRx)
            qFree(&rt->rx);
        if (rt->hasTx)
            qFree(&rt->tx);
        WantedFree(rt->value);
        memset(rt, 0, sizeof(*rt));
    }
}

static int validateGattTable(const ble_gatt_table_t *t, uint8_t *totalChrs) {
    if (t == NULL) {
        LOG_ERROR("ble: null GATT table");
        return -EINVAL;
    }
    if (t->namePrefix == NULL ||
        !validPrefix(t->namePrefix, strlen(t->namePrefix))) {
        LOG_ERROR("ble: invalid advertised name prefix");
        return -EINVAL;
    }
    if (t->advIntervalMs < BLE_ADV_INTERVAL_MIN_MS ||
        t->advIntervalMs > BLE_ADV_INTERVAL_MAX_MS) {
        LOG_ERROR("ble: invalid advertising interval %u ms", t->advIntervalMs);
        return -EINVAL;
    }
    if (t->svcCount == 0 || t->svcs == NULL) {
        LOG_ERROR("ble: GATT table has no services");
        return -EINVAL;
    }
    if (t->svcCount > CONFIG_WANTED_BLE_GATT_MAX_SVCS) {
        LOG_ERROR("ble: GATT service count %u exceeds max %d", t->svcCount,
                  CONFIG_WANTED_BLE_GATT_MAX_SVCS);
        return -ENOSPC;
    }

    uint8_t chrTotal = 0;
    const char *seen[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
    for (uint8_t s = 0; s < t->svcCount; s++) {
        const ble_gatt_svc_t *svc = &t->svcs[s];
        if (uuidIsZero(&svc->uuid)) {
            LOG_ERROR("ble: service %u has zero UUID", s);
            return -EINVAL;
        }
        if (svc->chrCount == 0 || svc->chrs == NULL) {
            LOG_ERROR("ble: service %u has no characteristics", s);
            return -EINVAL;
        }
        if ((uint16_t)chrTotal + svc->chrCount >
            CONFIG_WANTED_BLE_GATT_MAX_CHRS) {
            LOG_ERROR("ble: GATT characteristic count exceeds max %d",
                      CONFIG_WANTED_BLE_GATT_MAX_CHRS);
            return -ENOSPC;
        }
        for (uint8_t c = 0; c < svc->chrCount; c++) {
            const ble_gatt_chr_t *ch = &svc->chrs[c];
            if (ch->name == NULL || !validName(ch->name, strlen(ch->name))) {
                LOG_ERROR("ble: invalid characteristic name");
                return -EINVAL;
            }
            for (uint8_t prev = 0; prev < chrTotal; prev++) {
                if (strcmp(seen[prev], ch->name) == 0) {
                    LOG_ERROR("ble: duplicate characteristic name '%s'",
                              ch->name);
                    return -EINVAL;
                }
            }
            if (uuidIsZero(&ch->uuid)) {
                LOG_ERROR("ble: characteristic '%s' has zero UUID", ch->name);
                return -EINVAL;
            }
            if (ch->props == 0 || (ch->props & ~BLE_CHR_ALL_PROPS) != 0) {
                LOG_ERROR("ble: characteristic '%s' has invalid properties",
                          ch->name);
                return -EINVAL;
            }
            if (ch->security > BLE_SEC_BONDED) {
                LOG_ERROR("ble: characteristic '%s' has invalid security",
                          ch->name);
                return -EINVAL;
            }
            if ((ch->props & BLE_CHR_READ) && ch->readMode > BLE_READ_QUEUE) {
                LOG_ERROR("ble: characteristic '%s' has invalid read mode",
                          ch->name);
                return -EINVAL;
            }
            if (ch->maxLen == 0 || ch->maxLen > BLE_GATT_MAX_LEN) {
                LOG_ERROR("ble: characteristic '%s' has invalid max_len %u",
                          ch->name, ch->maxLen);
                return -EINVAL;
            }
            seen[chrTotal++] = ch->name;
        }
    }
    *totalChrs = chrTotal;
    return 0;
}

int BleRegisterGatt(const ble_gatt_table_t *table) {
    uint8_t chrTotal = 0;
    int rc = validateGattTable(table, &chrTotal);
    if (rc < 0)
        return rc;

    ensureLock();
    PlatformMutexLock(core.lock);
    freeAllChrBuffersLocked();
    core.tableValid = false;
    core.svcCount = 0;
    core.chrCount = 0;
    memset(core.svcs, 0, sizeof(core.svcs));
    memset(core.chrs, 0, sizeof(core.chrs));

    size_t plen = strlen(table->namePrefix);
    memcpy(core.namePrefix, table->namePrefix, plen + 1);
    core.table.namePrefix = core.namePrefix;
    core.table.advIntervalMs = table->advIntervalMs;
    core.table.svcCount = table->svcCount;
    core.table.svcs = core.svcs;
    core.svcCount = table->svcCount;

    uint8_t idx = 0;
    for (uint8_t s = 0; s < table->svcCount; s++) {
        const ble_gatt_svc_t *srcSvc = &table->svcs[s];
        core.svcs[s].uuid = srcSvc->uuid;
        core.svcs[s].chrCount = srcSvc->chrCount;
        core.svcs[s].chrs = &core.chrs[idx];
        for (uint8_t c = 0; c < srcSvc->chrCount; c++) {
            const ble_gatt_chr_t *srcChr = &srcSvc->chrs[c];
            size_t nlen = strlen(srcChr->name);
            memcpy(core.chrNames[idx], srcChr->name, nlen + 1);
            core.chrs[idx] = *srcChr;
            core.chrs[idx].name = core.chrNames[idx];

            ble_chr_rt_t *rt = &core.chrRt[idx];
            if (srcChr->props & (BLE_CHR_WRITE | BLE_CHR_WRITE_NR)) {
                if (qInit(&rt->rx, CONFIG_WANTED_BLE_GATT_RX_QUEUE) < 0) {
                    rc = -ENOMEM;
                    goto oom;
                }
                rt->hasRx = true;
            }
            if (srcChr->props & BLE_CHR_READ) {
                if (srcChr->readMode == BLE_READ_VALUE) {
                    rt->value = WantedMalloc(srcChr->maxLen);
                    if (rt->value == NULL) {
                        rc = -ENOMEM;
                        goto oom;
                    }
                    rt->hasValue = true;
                } else {
                    if (qInit(&rt->tx, CONFIG_WANTED_BLE_GATT_TX_QUEUE) < 0) {
                        rc = -ENOMEM;
                        goto oom;
                    }
                    rt->hasTx = true;
                }
            }
            idx++;
        }
    }

    core.chrCount = chrTotal;
    core.tableValid = true;
    PlatformMutexUnlock(core.lock);
    return 0;

oom:
    LOG_ERROR("ble: out of memory allocating GATT buffers");
    freeAllChrBuffersLocked();
    core.svcCount = 0;
    core.chrCount = 0;
    PlatformMutexUnlock(core.lock);
    return rc;
}

#ifdef CONFIG_WANTED_BLE_L2CAP
static void freeL2capLocked(void) {
    for (uint8_t i = 0; i < CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS; i++)
        qFree(&core.l2cap[i].rx);
    memset(core.l2cap, 0, sizeof(core.l2cap));
    core.l2capCount = 0;
}

static int validateL2cap(const ble_l2cap_chan_t *chans, uint8_t count) {
    if (chans == NULL || count == 0) {
        LOG_ERROR("ble: no L2CAP channels");
        return -EINVAL;
    }
    if (count > CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS) {
        LOG_ERROR("ble: L2CAP channel count %u exceeds max %d", count,
                  CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS);
        return -EINVAL;
    }
    for (uint8_t i = 0; i < count; i++) {
        const ble_l2cap_chan_t *c = &chans[i];
        if (c->name == NULL || !validName(c->name, strlen(c->name))) {
            LOG_ERROR("ble: invalid L2CAP channel name");
            return -EINVAL;
        }
        if (c->psm < BLE_L2CAP_PSM_MIN || c->psm > BLE_L2CAP_PSM_MAX) {
            LOG_ERROR("ble: L2CAP PSM 0x%04x outside 0x0080..0x00FF", c->psm);
            return -EINVAL;
        }
        if (c->security != BLE_SEC_OPEN && c->security != BLE_SEC_ENCRYPTED &&
            c->security != BLE_SEC_BONDED) {
            LOG_ERROR("ble: invalid L2CAP security level");
            return -EINVAL;
        }
        if (c->maxSdu != 0 && c->maxSdu < BLE_L2CAP_SDU_MIN) {
            LOG_ERROR("ble: L2CAP maximum SDU %u below %u", c->maxSdu,
                      BLE_L2CAP_SDU_MIN);
            return -EINVAL;
        }
        for (uint8_t j = 0; j < i; j++) {
            if (strcmp(chans[j].name, c->name) == 0 || chans[j].psm == c->psm) {
                LOG_ERROR("ble: duplicate L2CAP channel name or PSM");
                return -EINVAL;
            }
        }
    }
    return 0;
}

int BleRegisterL2cap(const ble_l2cap_chan_t *chans, uint8_t count) {
    int rc = validateL2cap(chans, count);
    if (rc < 0)
        return rc;

    ensureLock();
    PlatformMutexLock(core.lock);
    freeL2capLocked();
    for (uint8_t i = 0; i < count; i++) {
        ble_l2cap_rt_t *rt = &core.l2cap[i];
        size_t nlen = strlen(chans[i].name);
        memcpy(rt->name, chans[i].name, nlen + 1);
        rt->psm = chans[i].psm;
        rt->security = chans[i].security;
        rt->maxSdu =
            chans[i].maxSdu != 0 ? chans[i].maxSdu : BLE_L2CAP_SDU_DEFAULT;
        rc = qInitExact(&rt->rx,
                        (size_t)rt->maxSdu * CONFIG_WANTED_BLE_L2CAP_RX_SDUS,
                        CONFIG_WANTED_BLE_L2CAP_RX_ITEMS);
        if (rc < 0) {
            LOG_ERROR("ble: out of memory allocating L2CAP buffers");
            freeL2capLocked();
            PlatformMutexUnlock(core.lock);
            return rc;
        }
    }
    core.l2capCount = count;
    PlatformMutexUnlock(core.lock);
    return 0;
}

/* The link is gone: no channel stays open, received data stays queued. */
static void l2capLinkDownLocked(void) {
    for (uint8_t i = 0; i < core.l2capCount; i++) {
        core.l2cap[i].open = false;
        core.l2cap[i].peerMtu = 0;
        core.l2cap[i].rxStalled = false;
    }
}
#else
int BleRegisterL2cap(const ble_l2cap_chan_t *chans, uint8_t count) {
    (void)chans;
    (void)count;
    return -ENOTSUP;
}
#endif

int BleRegisterBacking(const ble_backing_ops_t *ops, void *ctx) {
    if (ops == NULL)
        return -EINVAL;
    ensureLock();
    PlatformMutexLock(core.lock);
    core.ops = *ops;
    core.opsCtx = ctx;
    core.hasBacking = true;
    PlatformMutexUnlock(core.lock);
    return 0;
}

int BleBoot(void) {
    ensureLock();
    PlatformMutexLock(core.lock);
    bool hasBacking = core.hasBacking;
    ble_backing_ops_t ops = core.ops;
    void *ctx = core.opsCtx;
    bool hasTable = core.tableValid;
    ble_gatt_table_t table = core.table;
#ifdef CONFIG_WANTED_BLE_L2CAP
    uint8_t l2capCount = core.l2capCount;
    ble_l2cap_chan_t l2cap[CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS];
    for (uint8_t i = 0; i < l2capCount; i++) {
        l2cap[i].name = core.l2cap[i].name;
        l2cap[i].psm = core.l2cap[i].psm;
        l2cap[i].security = core.l2cap[i].security;
        l2cap[i].maxSdu = core.l2cap[i].maxSdu;
    }
#endif
    PlatformMutexUnlock(core.lock);

    if (!hasBacking)
        return 0;
    if (hasTable && ops.gatt_register != NULL) {
        int rc = ops.gatt_register(ctx, &table);
        if (rc < 0) {
            LOG_ERROR("ble: backing gatt_register failed: %d", rc);
            return rc;
        }
    }
#ifdef CONFIG_WANTED_BLE_L2CAP
    for (uint8_t i = 0; i < l2capCount && ops.l2cap_listen != NULL; i++) {
        int rc = ops.l2cap_listen(ctx, i, l2cap[i].psm, l2cap[i].maxSdu,
                                  l2cap[i].security);
        if (rc < 0) {
            LOG_ERROR("ble: backing l2cap_listen failed: %d", rc);
            return rc;
        }
    }
#endif
    if (ops.init != NULL) {
        int rc = ops.init(ctx);
        if (rc < 0) {
            LOG_ERROR("ble: backing init failed: %d", rc);
            return rc;
        }
    }
    return 0;
}

void BleTick(void) {
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    checkTimersLocked(nowMs(), &act);
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

ble_peer_state_t BlePeerState(void) { return (ble_peer_state_t)peerStateSnap; }

bool BlePeerWindowOpen(void) { return peerWindowSnap != 0; }

void BleReset(void) {
    if (core.lock != NULL) {
        PlatformMutexLock(core.lock);
        freeAllChrBuffersLocked();
#ifdef CONFIG_WANTED_BLE_L2CAP
        freeL2capLocked();
#endif
#ifdef CONFIG_WANTED_BLE_SCAN
        WantedFree(core.advRing);
        WantedFree(core.advData);
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
        centralClearDiscoveryLocked();
        for (size_t i = 0; i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES; i++)
            qFree(&core.notifyPool[i]);
#endif
        PlatformMutexUnlock(core.lock);
        PlatformMutexFree(core.lock);
    }
    memset(&core, 0, sizeof(core));
    peerStateSnap = BLE_PEER_OFF;
    peerWindowSnap = 0;
}

/* ── Backing callbacks ───────────────────────────────────────────────────── */

void BleOnControllerReady(bool ready, uint8_t advSets, bool extScan) {
    ensureLock();
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    if (!ready) {
        PlatformMutexLock(core.lock);
        core.controllerReady = false;
        core.advSets = 0;
        core.extScan = false;
        core.advRunning = false;
        core.connected = false;
        core.encrypted = false;
        core.bondedLink = false;
        core.connNeedsPair = false;
        core.pairWaiting = false;
        core.mtu = 0;
#ifdef CONFIG_WANTED_BLE_SCAN
        core.scanRunning = false;
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
        if (core.central.state != BLE_CENTRAL_IDLE || core.central.attPending ||
            core.central.chrCount > 0) {
            core.central.state = BLE_CENTRAL_IDLE;
            core.central.connGen++;
            centralClearDiscoveryLocked();
            centralSetAttDoneLocked(-ENOTCONN, 0);
            copyReasonStr(core.central.connErr, "controller_reset");
        }
#endif
        for (uint8_t i = 0; i < core.chrCount; i++) {
            core.chrRt[i].subNotify = false;
            core.chrRt[i].subIndicate = false;
        }
#ifdef CONFIG_WANTED_BLE_L2CAP
        l2capLinkDownLocked();
#endif
        finishIndicationLocked(-ENOTCONN);
        updateSnapshotsLocked();
        notifyWaitersLocked();
        PlatformMutexUnlock(core.lock);
        return;
    }

    PlatformMutexLock(core.lock);
    bool hasBondList = core.hasBacking && core.ops.bond_list != NULL;
    int (*bondListFn)(void *, ble_bond_t *, size_t, size_t *) =
        core.ops.bond_list;
    void *ctx = core.opsCtx;
    PlatformMutexUnlock(core.lock);

    ble_bond_t listed[CONFIG_WANTED_BLE_MAX_BONDS];
    size_t listedCnt = 0;
    bool gotList = false;
    if (hasBondList) {
        if (bondListFn(ctx, listed, CONFIG_WANTED_BLE_MAX_BONDS, &listedCnt) ==
            0) {
            if (listedCnt > CONFIG_WANTED_BLE_MAX_BONDS)
                listedCnt = CONFIG_WANTED_BLE_MAX_BONDS;
            gotList = true;
        }
    }

    PlatformMutexLock(core.lock);
    core.controllerReady = true;
    core.advSets = advSets;
    core.extScan = extScan;
    if (gotList) {
        for (size_t i = 0; i < listedCnt; i++) {
            int oldIdx = findBondLocked(listed[i].addr);
            if (oldIdx >= 0 && listed[i].lastSeen == 0)
                listed[i].lastSeen = core.bonds[oldIdx].lastSeen;
        }
        memcpy(core.bonds, listed, sizeof(ble_bond_t) * listedCnt);
        core.bondCount = listedCnt;
    }
    reconcileAdvLocked(&act);
#ifdef CONFIG_WANTED_BLE_SCAN
    bool rescan = core.scanWanted && core.scanOwner != NULL &&
                  core.hasBacking && core.ops.scan_start != NULL;
    int (*startFn)(void *, bool, const ble_addr_filter_t *) =
        core.ops.scan_start;
    bool scanMode = core.scanWantActive;
    ble_addr_filter_t scanFilt = core.scanWantFilter;
#endif
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
#ifdef CONFIG_WANTED_BLE_SCAN
    /* The owner's scan stopped with the controller; resume it as it was. */
    if (rescan) {
        int rc = startFn(ctx, scanMode, &scanFilt);
        PlatformMutexLock(core.lock);
        core.scanRunning = rc == 0 && core.scanWanted && core.controllerReady;
        PlatformMutexUnlock(core.lock);
    }
#endif
}

void BleOnConnected(const uint8_t peerAddr[BLE_ADDR_LEN]) {
    if (core.lock == NULL || peerAddr == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    /* A bonded phone that reconnects at once would hold the link the window
     * opened for a new phone; drop it before it encrypts. */
    act.disconnect = windowWantsNewLocked() && findBondLocked(peerAddr) >= 0;
    core.connected = true;
    core.encrypted = false;
    core.bondedLink = false;
    core.advRunning = false;
    core.mtu = BLE_DEFAULT_MTU;
    memcpy(core.peerAddr, peerAddr, BLE_ADDR_LEN);
    core.pairWaiting = false;
    for (uint8_t i = 0; i < core.chrCount; i++) {
        core.chrRt[i].subNotify = false;
        core.chrRt[i].subIndicate = false;
    }
    if (core.windowOpen) {
        core.connNeedsPair = true;
        core.connPairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
    } else {
        core.connNeedsPair = false;
    }
    updateSnapshotsLocked();
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnDisconnected(void) {
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    core.connected = false;
    core.encrypted = false;
    core.bondedLink = false;
    core.connNeedsPair = false;
    core.pairWaiting = false;
    core.mtu = 0;
    for (uint8_t i = 0; i < core.chrCount; i++) {
        core.chrRt[i].subNotify = false;
        core.chrRt[i].subIndicate = false;
    }
#ifdef CONFIG_WANTED_BLE_L2CAP
    l2capLinkDownLocked();
#endif
    finishIndicationLocked(-ENOTCONN);
    reconcileAdvLocked(&act);
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnEncrypted(bool bonded, const uint8_t idAddr[BLE_ADDR_LEN]) {
    if (core.lock == NULL || idAddr == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    if (core.connected && bonded && windowWantsNewLocked()) {
        /* An open window is for a new phone; a bonded one waits. */
        act.disconnect = true;
    } else if (core.connected) {
        core.encrypted = true;
        core.connNeedsPair = false;
        if (bonded) {
            core.bondedLink = true;
            memcpy(core.peerAddr, idAddr, BLE_ADDR_LEN);
            upsertBondLocked(idAddr, nowUtcSec());
        }
        updateSnapshotsLocked();
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnMtu(uint16_t mtu) {
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.connected && mtu >= BLE_DEFAULT_MTU)
        core.mtu = mtu;
    PlatformMutexUnlock(core.lock);
}

void BleOnSubscribe(uint16_t chrIdx, bool notify, bool indicate) {
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (chrIdx < core.chrCount) {
        core.chrRt[chrIdx].subNotify = notify;
        core.chrRt[chrIdx].subIndicate = indicate;
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
}

void BleOnPairConfirm(uint32_t passkey) {
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    bool full = core.bondCount >= CONFIG_WANTED_BLE_MAX_BONDS &&
                findBondLocked(core.peerAddr) < 0;
    if (!core.connected || !core.windowOpen || full) {
        act.pairReply = true;
        act.pairConfirm = false;
    } else {
        core.pairWaiting = true;
        core.pairCode = passkey;
        core.connNeedsPair = false;
        core.pairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
        updateSnapshotsLocked();
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnPairResult(bool ok, bool bonded, const uint8_t idAddr[BLE_ADDR_LEN]) {
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    core.pairWaiting = false;
    if (ok && bonded && idAddr != NULL) {
        upsertBondLocked(idAddr, nowUtcSec());
        if (core.connected) {
            core.bondedLink = true;
            core.encrypted = true;
            core.connNeedsPair = false;
            memcpy(core.peerAddr, idAddr, BLE_ADDR_LEN);
        }
        core.windowOpen = false;
        reconcileAdvLocked(&act);
    } else if (core.connected && !core.bondedLink && core.windowOpen) {
        core.connNeedsPair = true;
        core.connPairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
    }
    updateSnapshotsLocked();
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnGattWrite(uint16_t chrIdx, const uint8_t *data, size_t len) {
    if (core.lock == NULL)
        return;
    if (len > 0 && data == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (chrIdx < core.chrCount && core.chrRt[chrIdx].hasRx &&
        len <= core.chrs[chrIdx].maxLen) {
        ble_chr_rt_t *rt = &core.chrRt[chrIdx];
        rt->rxDropped += qPushDrop(&rt->rx, data, len);
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
}

int BleOnGattRead(uint16_t chrIdx, uint8_t *buf, size_t *len) {
    if (core.lock == NULL || buf == NULL || len == NULL)
        return -EINVAL;
    PlatformMutexLock(core.lock);
    if (chrIdx >= core.chrCount || !(core.chrs[chrIdx].props & BLE_CHR_READ)) {
        PlatformMutexUnlock(core.lock);
        return -EINVAL;
    }
    ble_chr_rt_t *rt = &core.chrRt[chrIdx];
    int rc = 0;
    if (core.chrs[chrIdx].readMode == BLE_READ_VALUE) {
        if (rt->valueLen > *len) {
            rc = -ENOSPC;
        } else {
            if (rt->valueLen > 0)
                memcpy(buf, rt->value, rt->valueLen);
            *len = rt->valueLen;
        }
    } else {
        size_t itemLen = 0;
        int popRc = qPop(&rt->tx, buf, *len, &itemLen);
        if (popRc < 0) {
            rc = popRc;
        } else if (popRc == 0) {
            *len = 0;
        } else {
            *len = itemLen;
            notifyWaitersLocked();
        }
    }
    PlatformMutexUnlock(core.lock);
    return rc;
}

void BleOnIndicateDone(uint16_t chrIdx, int status) {
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.indPending && core.indChr == chrIdx)
        finishIndicationLocked(status);
    PlatformMutexUnlock(core.lock);
}

void BleOnTxAvailable(void) {
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
}

#ifdef CONFIG_WANTED_BLE_L2CAP
bool BleOnL2capOpened(uint8_t chan, uint16_t mtu) {
    if (core.lock == NULL)
        return false;
    PlatformMutexLock(core.lock);
    bool accept =
        chan < core.l2capCount && !core.l2cap[chan].open &&
        !core.l2cap[chan].claimed &&
        (core.l2cap[chan].owner != NULL ||
         (core.l2cap[chan].sock != NULL && core.l2cap[chan].sockOpen));
    if (accept) {
        ble_l2cap_rt_t *rt = &core.l2cap[chan];
        rt->open = true;
        rt->openedAtMs = nowMs();
        rt->peerMtu = mtu;
        rt->rxStalled = false;
        qClear(&rt->rx);
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
    return accept;
}

void BleOnL2capClosed(uint8_t chan) {
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (chan < core.l2capCount) {
        core.l2cap[chan].open = false;
        core.l2cap[chan].peerMtu = 0;
        core.l2cap[chan].rxStalled = false;
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
}

int BleOnL2capData(uint8_t chan, const uint8_t *data, size_t len) {
    if (core.lock == NULL)
        return -ENOTCONN;
    PlatformMutexLock(core.lock);
    int rc = -ENOTCONN;
    if (chan < core.l2capCount && core.l2cap[chan].open) {
        ble_l2cap_rt_t *rt = &core.l2cap[chan];
        rc = len > rt->maxSdu ? -EMSGSIZE : qPush(&rt->rx, data, len);
        if (rc == -EAGAIN)
            rt->rxStalled = true;
        else if (rc == 0)
            notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
    return rc;
}
#else
bool BleOnL2capOpened(uint8_t chan, uint16_t mtu) {
    (void)chan;
    (void)mtu;
    return false;
}

void BleOnL2capClosed(uint8_t chan) { (void)chan; }

int BleOnL2capData(uint8_t chan, const uint8_t *data, size_t len) {
    (void)chan;
    (void)data;
    (void)len;
    return -ENOTCONN;
}
#endif

void BleOnAdvReport(const uint8_t addr[BLE_ADDR_LEN], ble_addr_type_t addrType,
                    int8_t rssi, ble_adv_kind_t kind, const uint8_t *data,
                    size_t len) {
#ifdef CONFIG_WANTED_BLE_SCAN
    if (core.lock == NULL || addr == NULL || (len > 0 && data == NULL))
        return;
    PlatformMutexLock(core.lock);
    if (!core.scanRunning || core.advRing == NULL || core.advData == NULL) {
        PlatformMutexUnlock(core.lock);
        return;
    }
    if (len > BLE_ADV_SLOT_MAX) {
        core.advDropped++;
        PlatformMutexUnlock(core.lock);
        return;
    }
    if (core.advCount >= CONFIG_WANTED_BLE_ADV_QUEUE) {
        core.advHead = (core.advHead + 1U) % CONFIG_WANTED_BLE_ADV_QUEUE;
        core.advCount--;
        core.advDropped++;
    }
    size_t slot = (core.advHead + core.advCount) % CONFIG_WANTED_BLE_ADV_QUEUE;
    ble_adv_entry_t *e = &core.advRing[slot];
    e->tMs = nowMs();
    memcpy(e->addr, addr, BLE_ADDR_LEN);
    e->addrType = addrType;
    e->rssi = rssi;
    e->kind = kind;
    e->len = (uint16_t)len;
    if (len > 0)
        memcpy(core.advData + (slot * BLE_ADV_SLOT_MAX), data, len);
    core.advCount++;
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
#else
    (void)addr;
    (void)addrType;
    (void)rssi;
    (void)kind;
    (void)data;
    (void)len;
#endif
}

void BleOnAdvDropped(void) {
#ifdef CONFIG_WANTED_BLE_SCAN
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.scanRunning)
        core.advDropped++;
    PlatformMutexUnlock(core.lock);
#endif
}

#ifdef CONFIG_WANTED_BLE_CENTRAL
static bool centralUuidEqual(const wanted_ble_uuid_t *a,
                             const wanted_ble_uuid_t *b) {
    if (a->is128 != b->is128)
        return false;
    return a->is128 ? memcmp(a->u128, b->u128, sizeof(a->u128)) == 0
                    : a->u16 == b->u16;
}

static void centralFormatUuid(const wanted_ble_uuid_t *u, char *out,
                              size_t cap) {
    if (!u->is128) {
        snprintf(out, cap, "%04x", (unsigned)u->u16);
        return;
    }
    const uint8_t *b = u->u128;
    snprintf(out, cap,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%"
             "02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
             b[11], b[12], b[13], b[14], b[15]);
}

#endif

bool BleOnCentralConnected(uint16_t mtu) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return false;
    bool expected = false;
    bool runDisc = false;
    int (*discFn)(void *) = NULL;
    void *ctx = NULL;
    PlatformMutexLock(core.lock);
    if (core.central.state == BLE_CENTRAL_CONNECTING) {
        expected = true;
        core.central.state = BLE_CENTRAL_DISCOVERING;
        core.central.mtu = mtu >= BLE_DEFAULT_MTU ? mtu : BLE_DEFAULT_MTU;
        runDisc = core.hasBacking && core.ops.gattc_discover != NULL;
        discFn = core.ops.gattc_discover;
        ctx = core.opsCtx;
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
    if (runDisc) {
        int rc = discFn(ctx);
        if (rc < 0) {
            ble_actions_t act;
            memset(&act, 0, sizeof(act));
            PlatformMutexLock(core.lock);
            if (core.central.state == BLE_CENTRAL_DISCOVERING) {
                core.central.discFailed = true;
                act.centralDisconnect = true;
                centralEnterIdleLocked("discovery_failed", &act);
            }
            PlatformMutexUnlock(core.lock);
            execActions(&act);
        }
    }
    return expected;
#else
    (void)mtu;
    return false;
#endif
}

void BleOnCentralConnectFailed(const char *reason) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    if (core.central.state != BLE_CENTRAL_IDLE) {
        /* The stack's own connect timeout ends the wait as the core's does. */
        if (reason != NULL && strcmp(reason, "timeout") == 0)
            core.central.connTimedOut = true;
        centralEnterIdleLocked(
            (reason != NULL && reason[0] != '\0') ? reason : "connect_failed",
            &act);
    }
    PlatformMutexUnlock(core.lock);
    execActions(&act);
#else
    (void)reason;
#endif
}

void BleOnCentralDisconnected(const char *reason) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    if (core.central.state != BLE_CENTRAL_IDLE) {
        centralEnterIdleLocked(
            (reason != NULL && reason[0] != '\0') ? reason : "disconnected",
            &act);
    } else {
        /* Peer advertising may have waited for the ACL teardown to finish. */
        reconcileAdvLocked(&act);
    }
    PlatformMutexUnlock(core.lock);
    execActions(&act);
#else
    (void)reason;
#endif
}

void BleOnCentralMtu(uint16_t mtu) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.state != BLE_CENTRAL_IDLE && mtu >= BLE_DEFAULT_MTU)
        core.central.mtu = mtu;
    PlatformMutexUnlock(core.lock);
#else
    (void)mtu;
#endif
}

void BleOnCentralDiscSvc(uint16_t startHandle, uint16_t endHandle,
                         const wanted_ble_uuid_t *uuid) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL || uuid == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.state == BLE_CENTRAL_DISCOVERING &&
        core.central.svcCount < BLE_CENTRAL_MAX_SVCS) {
        unsigned dup = 1;
        for (size_t i = 0; i < core.central.svcCount; i++) {
            if (centralUuidEqual(&core.central.svcs[i].uuid, uuid))
                dup++;
        }
        ble_csvc_t *s = &core.central.svcs[core.central.svcCount++];
        s->startHandle = startHandle;
        s->endHandle = endHandle;
        s->uuid = *uuid;
        char base[38];
        centralFormatUuid(uuid, base, sizeof(base));
        if (dup == 1)
            snprintf(s->dirName, sizeof(s->dirName), "%s", base);
        else
            snprintf(s->dirName, sizeof(s->dirName), "%s.%u", base, dup);
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)startHandle;
    (void)endHandle;
    (void)uuid;
#endif
}

void BleOnCentralDiscChr(uint16_t svcStartHandle, uint16_t valHandle,
                         uint16_t cccdHandle, uint8_t props,
                         const wanted_ble_uuid_t *uuid) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL || uuid == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.state == BLE_CENTRAL_DISCOVERING &&
        core.central.chrCount < BLE_CENTRAL_MAX_CHRS) {
        int svcIdx = -1;
        for (size_t i = 0; i < core.central.svcCount; i++) {
            if (core.central.svcs[i].startHandle == svcStartHandle) {
                svcIdx = (int)i;
                break;
            }
        }
        if (svcIdx >= 0) {
            unsigned dup = 1;
            for (size_t i = 0; i < core.central.chrCount; i++) {
                if (core.central.chrs[i].svcIdx == (uint8_t)svcIdx &&
                    centralUuidEqual(&core.central.chrs[i].uuid, uuid))
                    dup++;
            }
            ble_cchr_t *c = &core.central.chrs[core.central.chrCount++];
            memset(c, 0, sizeof(*c));
            c->valHandle = valHandle;
            c->cccdHandle = cccdHandle;
            c->svcIdx = (uint8_t)svcIdx;
            c->props = props;
            c->uuid = *uuid;
            char base[38];
            centralFormatUuid(uuid, base, sizeof(base));
            if (dup == 1)
                snprintf(c->dirName, sizeof(c->dirName), "%s", base);
            else
                snprintf(c->dirName, sizeof(c->dirName), "%s.%u", base, dup);
        }
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)svcStartHandle;
    (void)valHandle;
    (void)cccdHandle;
    (void)props;
    (void)uuid;
#endif
}

void BleOnCentralDiscDone(int status) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    if (core.central.state == BLE_CENTRAL_DISCOVERING) {
        if (status == 0) {
            core.central.state = BLE_CENTRAL_READY;
            notifyWaitersLocked();
        } else {
            core.central.discFailed = true;
            act.centralDisconnect = true;
            centralEnterIdleLocked("discovery_failed", &act);
        }
    }
    PlatformMutexUnlock(core.lock);
    execActions(&act);
#else
    (void)status;
#endif
}

void BleOnCentralReadDone(int status, uint8_t attErr, const uint8_t *data,
                          size_t len) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.attPending && !core.central.attDone &&
        core.central.attOp == BLE_ATT_OP_READ) {
        if (status == 0 && attErr == 0) {
            if (len > BLE_GATT_MAX_LEN) {
                centralSetAttDoneLocked(-EMSGSIZE, 0);
            } else {
                if (len > 0 && data != NULL)
                    memcpy(core.central.readBuf, data, len);
                core.central.readLen = len;
                centralSetAttDoneLocked(0, 0);
            }
        } else {
            centralSetAttDoneLocked(status < 0 ? status : -EIO, attErr);
        }
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)status;
    (void)attErr;
    (void)data;
    (void)len;
#endif
}

void BleOnCentralWriteDone(int status, uint8_t attErr) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.attPending && !core.central.attDone &&
        core.central.attOp == BLE_ATT_OP_WRITE) {
        int st = 0;
        if (status < 0)
            st = status;
        else if (status != 0 || attErr != 0)
            st = -EIO;
        centralSetAttDoneLocked(st, attErr);
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)status;
    (void)attErr;
#endif
}

void BleOnCentralSubscribeDone(int status, uint8_t attErr) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.attPending && !core.central.attDone &&
        core.central.attOp == BLE_ATT_OP_SUB) {
        int st = 0;
        if (status < 0)
            st = status;
        else if (status != 0 || attErr != 0)
            st = -EIO;
        centralSetAttDoneLocked(st, attErr);
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)status;
    (void)attErr;
#endif
}

void BleOnCentralNotify(uint16_t valHandle, const uint8_t *data, size_t len) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL || (len > 0 && data == NULL))
        return;
    PlatformMutexLock(core.lock);
    if (core.central.state == BLE_CENTRAL_READY && len <= BLE_GATT_MAX_LEN) {
        for (size_t i = 0; i < core.central.chrCount; i++) {
            ble_cchr_t *c = &core.central.chrs[i];
            if (c->valHandle == valHandle && c->notifyOpen) {
                core.central.notifyDropped += qPushDrop(c->notifyRx, data, len);
                notifyWaitersLocked();
                break;
            }
        }
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)valHandle;
    (void)data;
    (void)len;
#endif
}

void BleOnCentralPairCompare(uint32_t passkey) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (centralLinkUpLocked()) {
        core.central.pairWaitKind = BLE_CENTRAL_PAIR_COMPARE;
        core.central.pairTimedOut = false;
        core.central.pairCode = passkey;
        core.central.pairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)passkey;
#endif
}

void BleOnCentralPairDisplay(uint32_t passkey) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (centralLinkUpLocked()) {
        core.central.pairWaitKind = BLE_CENTRAL_PAIR_DISPLAY;
        core.central.pairTimedOut = false;
        core.central.pairCode = passkey;
        core.central.pairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
#else
    (void)passkey;
#endif
}

void BleOnCentralPairPasskey(void) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (centralLinkUpLocked()) {
        core.central.pairWaitKind = BLE_CENTRAL_PAIR_PASSKEY;
        core.central.pairTimedOut = false;
        core.central.pairCode = 0;
        core.central.pairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
#endif
}

void BleOnCentralPairResult(bool ok, ble_central_sec_t sec,
                            const char *reason) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.central.pairTimedOut) {
        core.central.pairTimedOut = false;
        PlatformMutexUnlock(core.lock);
        return;
    }
    core.central.pairWaitKind = BLE_CENTRAL_PAIR_NONE;
    core.central.hasPairResult = true;
    core.central.pairOk = ok;
    if (ok) {
        core.central.security = sec;
        core.central.pairFailReason[0] = '\0';
    } else {
        copyReasonStr(core.central.pairFailReason,
                      (reason != NULL && reason[0] != '\0') ? reason
                                                            : "failed");
    }
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
#else
    (void)ok;
    (void)sec;
    (void)reason;
#endif
}

/* ── Grant & path parsing ────────────────────────────────────────────────── */

static int parseGrant(const char *options, uint8_t *outGrants) {
    *outGrants = 0;
    if (options == NULL || options[0] == '\0')
        return 0;

    const char *p = options;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
        if (len == 0)
            return -EINVAL;

        uint8_t flag = 0;
        bool built = false;
        bool tableMissing = false;
        if (len == 4 && strncmp(p, "scan", 4) == 0) {
            flag = BLE_GRANT_SCAN;
#ifdef CONFIG_WANTED_BLE_SCAN
            built = true;
#endif
        } else if (len == 4 && strncmp(p, "gatt", 4) == 0) {
            flag = BLE_GRANT_GATT;
#ifdef CONFIG_WANTED_BLE_GATT
            built = true;
#endif
            tableMissing = !core.tableValid;
        } else if (len == 6 && strncmp(p, "beacon", 6) == 0) {
            flag = BLE_GRANT_BEACON;
        } else if (len == 7 && strncmp(p, "central", 7) == 0) {
            flag = BLE_GRANT_CENTRAL;
#ifdef CONFIG_WANTED_BLE_CENTRAL
            built = true;
#endif
        } else if (len == 5 && strncmp(p, "l2cap", 5) == 0) {
            flag = BLE_GRANT_L2CAP;
#ifdef CONFIG_WANTED_BLE_L2CAP
            built = true;
            tableMissing = core.l2capCount == 0;
#endif
        } else {
            return -EINVAL;
        }

        if (*outGrants & flag)
            return -EINVAL;
        if (!built)
            return -ENOTSUP;
        if (tableMissing)
            return -ENODEV;
        *outGrants |= flag;
        if (comma == NULL)
            break;
        p = comma + 1;
        if (*p == '\0')
            return -EINVAL;
    }
    return 0;
}

static bool hasPeerGrant(const struct vfs_driver_ctx_t *d) {
    return (d->grants & (BLE_GRANT_GATT | BLE_GRANT_L2CAP)) != 0;
}

#ifdef CONFIG_WANTED_BLE_CENTRAL
static int resolveCentral(const char *sub, uint8_t *node, uint8_t *svcIdx,
                          uint8_t *chrIdx) {
    if (*sub == '\0') {
        *node = BLE_NODE_CENTRAL_DIR;
        return 0;
    }
    if (strcmp(sub, "ctl") == 0) {
        *node = BLE_NODE_CENTRAL_CTL;
        return 0;
    }
    if (strcmp(sub, "state") == 0) {
        *node = BLE_NODE_CENTRAL_STATE;
        return 0;
    }
    if (strncmp(sub, "gatt", 4) != 0 || (sub[4] != '\0' && sub[4] != '/'))
        return -ENOENT;

    const char *p = sub + 4;
    while (*p == '/')
        p++;

    int rc = -ENOENT;
    PlatformMutexLock(core.lock);
    if (core.central.state != BLE_CENTRAL_READY)
        goto out;
    if (*p == '\0') {
        *node = BLE_NODE_CENTRAL_GATT_DIR;
        rc = 0;
        goto out;
    }

    const char *slash = strchr(p, '/');
    size_t slen = slash != NULL ? (size_t)(slash - p) : strlen(p);
    int si = -1;
    for (size_t i = 0; i < core.central.svcCount; i++) {
        if (strlen(core.central.svcs[i].dirName) == slen &&
            strncmp(core.central.svcs[i].dirName, p, slen) == 0) {
            si = (int)i;
            break;
        }
    }
    if (si < 0)
        goto out;
    *svcIdx = (uint8_t)si;

    if (slash == NULL) {
        *node = BLE_NODE_CENTRAL_SVC_DIR;
        rc = 0;
        goto out;
    }
    p = slash + 1;
    while (*p == '/')
        p++;
    if (*p == '\0') {
        *node = BLE_NODE_CENTRAL_SVC_DIR;
        rc = 0;
        goto out;
    }

    const char *cslash = strchr(p, '/');
    size_t clen = cslash != NULL ? (size_t)(cslash - p) : strlen(p);
    int ci = -1;
    for (size_t i = 0; i < core.central.chrCount; i++) {
        if (core.central.chrs[i].svcIdx == (uint8_t)si &&
            strlen(core.central.chrs[i].dirName) == clen &&
            strncmp(core.central.chrs[i].dirName, p, clen) == 0) {
            ci = (int)i;
            break;
        }
    }
    if (ci < 0)
        goto out;
    *chrIdx = (uint8_t)ci;

    if (cslash == NULL) {
        *node = BLE_NODE_CENTRAL_CHR_DIR;
        rc = 0;
        goto out;
    }
    p = cslash + 1;
    while (*p == '/')
        p++;
    if (*p == '\0') {
        *node = BLE_NODE_CENTRAL_CHR_DIR;
        rc = 0;
        goto out;
    }

    uint8_t props = core.central.chrs[ci].props;
    if (strcmp(p, "props") == 0) {
        *node = BLE_NODE_CENTRAL_PROPS;
        rc = 0;
    } else if (strcmp(p, "value") == 0 &&
               (props & (BLE_CENTRAL_PROP_READ | BLE_CENTRAL_PROP_WRITE))) {
        *node = BLE_NODE_CENTRAL_VALUE;
        rc = 0;
    } else if (strcmp(p, "cmd") == 0 && (props & BLE_CENTRAL_PROP_WRITE_NR)) {
        *node = BLE_NODE_CENTRAL_CMD;
        rc = 0;
    } else if (strcmp(p, "notify") == 0 &&
               (props &
                (BLE_CENTRAL_PROP_NOTIFY | BLE_CENTRAL_PROP_INDICATE))) {
        *node = BLE_NODE_CENTRAL_NOTIFY;
        rc = 0;
    }
out:
    PlatformMutexUnlock(core.lock);
    return rc;
}
#endif

static int resolve(const struct vfs_driver_ctx_t *d, const char *path,
                   uint8_t *node, uint8_t *svcIdx, uint8_t *chrIdx) {
    const char *p = path != NULL ? path : "";
    while (*p == '/')
        p++;
    *svcIdx = 0;
    *chrIdx = 0;

    if (*p == '\0') {
        *node = BLE_NODE_ROOT;
        return 0;
    }
    if (strcmp(p, "state") == 0) {
        *node = BLE_NODE_STATE;
        return 0;
    }
    if (strcmp(p, "ctl") == 0) {
        if (!(d->grants & BLE_GRANT_SCAN))
            return -ENOENT;
        *node = BLE_NODE_SCAN_CTL;
        return 0;
    }
    if (strcmp(p, "adv") == 0) {
        if (!(d->grants & BLE_GRANT_SCAN))
            return -ENOENT;
        *node = BLE_NODE_SCAN_ADV;
        return 0;
    }
    if (strncmp(p, "peer", 4) == 0 && (p[4] == '\0' || p[4] == '/')) {
        if (!hasPeerGrant(d))
            return -ENOENT;
        const char *sub = p + 4;
        while (*sub == '/')
            sub++;
        if (*sub == '\0') {
            *node = BLE_NODE_PEER_DIR;
            return 0;
        }
        if (strcmp(sub, "state") == 0) {
            *node = BLE_NODE_PEER_STATE;
            return 0;
        }
        if (strcmp(sub, "ctl") == 0) {
            *node = BLE_NODE_PEER_CTL;
            return 0;
        }
        if (strcmp(sub, "bonds") == 0) {
            *node = BLE_NODE_PEER_BONDS;
            return 0;
        }
        return -ENOENT;
    }
    if (strncmp(p, "gatt", 4) == 0 && (p[4] == '\0' || p[4] == '/')) {
        if (!(d->grants & BLE_GRANT_GATT))
            return -ENOENT;
        const char *sub = p + 4;
        while (*sub == '/')
            sub++;
        if (*sub == '\0') {
            *node = BLE_NODE_GATT_DIR;
            return 0;
        }
        if (strchr(sub, '/') != NULL)
            return -ENOENT;
        for (uint8_t i = 0; i < core.chrCount; i++) {
            if (strcmp(core.chrs[i].name, sub) == 0) {
                *node = BLE_NODE_GATT_CHR;
                *chrIdx = i;
                return 0;
            }
        }
        return -ENOENT;
    }
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (strncmp(p, "l2cap", 5) == 0 && (p[5] == '\0' || p[5] == '/')) {
        if (!(d->grants & BLE_GRANT_L2CAP))
            return -ENOENT;
        const char *sub = p + 5;
        while (*sub == '/')
            sub++;
        if (*sub == '\0') {
            *node = BLE_NODE_L2CAP_DIR;
            return 0;
        }
        if (strchr(sub, '/') != NULL)
            return -ENOENT;
        for (uint8_t i = 0; i < core.l2capCount; i++) {
            if (strcmp(core.l2cap[i].name, sub) == 0) {
                *node = BLE_NODE_L2CAP_CHAN;
                *chrIdx = i;
                return 0;
            }
        }
        return -ENOENT;
    }
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (strncmp(p, "central", 7) == 0 && (p[7] == '\0' || p[7] == '/')) {
        if (!(d->grants & BLE_GRANT_CENTRAL))
            return -ENOENT;
        const char *sub = p + 7;
        while (*sub == '/')
            sub++;
        return resolveCentral(sub, node, svcIdx, chrIdx);
    }
#endif
    return -ENOENT;
}

/* ── Text snapshots ──────────────────────────────────────────────────────── */

static const char *peerStateStr(ble_peer_state_t s) {
    switch (s) {
    case BLE_PEER_IDLE:
        return "idle";
    case BLE_PEER_ADVERTISING:
        return "advertising";
    case BLE_PEER_CONNECTED:
        return "connected";
    case BLE_PEER_BONDED:
        return "bonded";
    default:
        return "off";
    }
}

/* Appends whole lines; once one does not fit, later ones are dropped. */
typedef struct ble_text_t {
    char *out;
    size_t cap;
    size_t len;
    bool full;
} ble_text_t;

static void textAppend(ble_text_t *t, const char *fmt, ...) {
    if (t->full)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t->out + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= t->cap - t->len) {
        t->out[t->len] = '\0';
        t->full = true;
        return;
    }
    t->len += (size_t)n;
}

static void formatRoles(char *out, size_t cap) {
    static const char *const names[] = {
#ifdef CONFIG_WANTED_BLE_SCAN
        "scan",
#endif
#ifdef CONFIG_WANTED_BLE_GATT
        "gatt",
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
        "central",
#endif
#ifdef CONFIG_WANTED_BLE_L2CAP
        "l2cap",
#endif
        NULL,
    };
    size_t pos = 0;
    out[0] = '\0';
    for (size_t i = 0; names[i] != NULL; i++) {
        int n =
            snprintf(out + pos, cap - pos, "%s%s", i > 0 ? "," : "", names[i]);
        if (n < 0 || (size_t)n >= cap - pos)
            break;
        pos += (size_t)n;
    }
}

static size_t renderBleState(char *out, size_t cap) {
    char roles[48];
    formatRoles(roles, sizeof(roles));
    ble_text_t t = {out, cap, 0, false};
    PlatformMutexLock(core.lock);
    textAppend(&t,
               "controller=%s\nadv_sets=%u\next_scan=%d\n"
               "adv_dropped=%lu\nroles=%s\n",
               core.controllerReady ? "ready" : "absent",
               (unsigned)core.advSets, core.extScan ? 1 : 0,
               (unsigned long)core.advDropped, roles);
    PlatformMutexUnlock(core.lock);
    return t.len;
}

static size_t renderPeerState(char *out, size_t cap) {
    ble_text_t t = {out, cap, 0, false};
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    uint64_t now = nowMs();
    checkTimersLocked(now, &act);
    textAppend(&t, "state=%s\nwindow=%s\n",
               peerStateStr(computePeerStateLocked()),
               core.windowOpen ? "open" : "closed");
    if (core.windowOpen) {
        uint64_t remMs =
            core.windowDeadlineMs > now ? core.windowDeadlineMs - now : 0;
        textAppend(&t, "window_s=%lu\n",
                   (unsigned long)((remMs + BLE_MS_PER_S - 1) / BLE_MS_PER_S));
    }
    if (core.pairWaiting)
        textAppend(&t, "pairing=%06lu\n", (unsigned long)core.pairCode);
    textAppend(&t, "bonds=%lu/%d\n", (unsigned long)core.bondCount,
               CONFIG_WANTED_BLE_MAX_BONDS);
    if (core.connected)
        textAppend(&t, "mtu=%u\n", (unsigned)core.mtu);
    for (uint8_t i = 0; i < core.chrCount; i++) {
        const ble_chr_rt_t *rt = &core.chrRt[i];
        const char *name = core.chrs[i].name;
        textAppend(&t, "gatt.%s.sub=%d\n", name,
                   (rt->subNotify || rt->subIndicate) ? 1 : 0);
        textAppend(&t, "gatt.%s.rx_dropped=%lu\n", name,
                   (unsigned long)rt->rxDropped);
        textAppend(&t, "gatt.%s.tx_values=%lu\n", name,
                   (unsigned long)(rt->hasTx ? rt->tx.count : 0));
    }
    PlatformMutexUnlock(core.lock);
    execActions(&act);
    return t.len;
}

static size_t renderPeerBonds(char *out, size_t cap) {
    ble_text_t t = {out, cap, 0, false};
    PlatformMutexLock(core.lock);
    for (size_t i = 0; i < core.bondCount; i++) {
        char addrHex[13];
        formatHexAddr(core.bonds[i].addr, addrHex);
        textAppend(&t, "addr=%s last=%llu\n", addrHex,
                   (unsigned long long)core.bonds[i].lastSeen);
    }
    PlatformMutexUnlock(core.lock);
    return t.len;
}

/* ── peer/ctl command handling ───────────────────────────────────────────── */

static int cmdForgetAll(void) {
    PlatformMutexLock(core.lock);
    bool hasFn = core.hasBacking && core.ops.bond_delete_all != NULL;
    int (*delAllFn)(void *) = core.ops.bond_delete_all;
    void *ctx = core.opsCtx;
    PlatformMutexUnlock(core.lock);

    if (hasFn) {
        int rc = delAllFn(ctx);
        if (rc < 0)
            return rc;
    }

    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    core.bondCount = 0;
    if (core.connected && core.bondedLink)
        act.disconnect = true;
    reconcileAdvLocked(&act);
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
    return 0;
}

static int cmdForgetAddr(const uint8_t addr[BLE_ADDR_LEN]) {
    PlatformMutexLock(core.lock);
    int idx = findBondLocked(addr);
    bool hasFn = core.hasBacking && core.ops.bond_delete != NULL;
    int (*delFn)(void *, const uint8_t[BLE_ADDR_LEN]) = core.ops.bond_delete;
    void *ctx = core.opsCtx;
    PlatformMutexUnlock(core.lock);

    if (idx < 0)
        return -ENOENT;
    if (hasFn) {
        int rc = delFn(ctx, addr);
        if (rc < 0 && rc != -ENOENT)
            return rc;
    }

    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    idx = findBondLocked(addr);
    if (idx >= 0) {
        for (size_t i = (size_t)idx; i + 1 < core.bondCount; i++)
            core.bonds[i] = core.bonds[i + 1];
        core.bondCount--;
    }
    if (core.connected && core.bondedLink &&
        memcmp(core.peerAddr, addr, BLE_ADDR_LEN) == 0)
        act.disconnect = true;
    reconcileAdvLocked(&act);
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
    return 0;
}

static int writePeerCtl(const void *raw, size_t nbyte) {
    if (raw == NULL || nbyte == 0 || nbyte >= BLE_CTL_MAX)
        return -EINVAL;
    char buf[BLE_CTL_MAX];
    memcpy(buf, raw, nbyte);
    size_t len = nbyte;
    if (buf[len - 1] == '\n')
        len--;
    if (len == 0)
        return -EINVAL;
    buf[len] = '\0';

    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    uint64_t now = nowMs();
    checkTimersLocked(now, &act);
    PlatformMutexUnlock(core.lock);
    execActions(&act);
    memset(&act, 0, sizeof(act));

    if (strcmp(buf, "pair open") == 0) {
        PlatformMutexLock(core.lock);
        openWindowLocked(BLE_WINDOW_DEFAULT_S, &act);
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return (int)nbyte;
    }
    if (strncmp(buf, "pair open ", 10) == 0) {
        uint32_t secs = 0;
        if (parseUint(buf + 10, len - 10, &secs) < 0 ||
            secs < BLE_WINDOW_MIN_S || secs > BLE_WINDOW_MAX_S)
            return -EINVAL;
        PlatformMutexLock(core.lock);
        openWindowLocked(secs, &act);
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return (int)nbyte;
    }
    if (strcmp(buf, "pair close") == 0) {
        PlatformMutexLock(core.lock);
        core.windowOpen = false;
        if (core.pairWaiting) {
            core.pairWaiting = false;
            act.pairReply = true;
            act.pairConfirm = false;
        }
        if (core.connected && !core.bondedLink) {
            core.connNeedsPair = false;
            act.disconnect = true;
        }
        reconcileAdvLocked(&act);
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return (int)nbyte;
    }
    if (strcmp(buf, "pair confirm") == 0 || strcmp(buf, "pair reject") == 0) {
        bool confirm = strcmp(buf, "pair confirm") == 0;
        PlatformMutexLock(core.lock);
        if (!core.pairWaiting) {
            PlatformMutexUnlock(core.lock);
            return -EINVAL;
        }
        core.pairWaiting = false;
        act.pairReply = true;
        act.pairConfirm = confirm;
        if (!confirm && core.connected && !core.bondedLink && core.windowOpen) {
            core.connNeedsPair = true;
            core.connPairDeadlineMs = nowMs() + BLE_PAIR_TIMEOUT_MS;
        }
        updateSnapshotsLocked();
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return (int)nbyte;
    }
    if (strcmp(buf, "forget all") == 0) {
        int rc = cmdForgetAll();
        return rc < 0 ? rc : (int)nbyte;
    }
    if (strncmp(buf, "forget ", 7) == 0) {
        uint8_t addr[BLE_ADDR_LEN];
        if (parseHexAddr(buf + 7, len - 7, addr) < 0)
            return -EINVAL;
        int rc = cmdForgetAddr(addr);
        return rc < 0 ? rc : (int)nbyte;
    }
    return -EINVAL;
}

/* ── Scan control & report I/O ───────────────────────────────────────────── */

#ifdef CONFIG_WANTED_BLE_SCAN
static const char *advKindStr(ble_adv_kind_t k) {
    switch (k) {
    case BLE_ADV_IND:
        return "ind";
    case BLE_ADV_NONCONN:
        return "nonconn";
    case BLE_ADV_SCAN_IND:
        return "scan_ind";
    case BLE_ADV_DIRECT:
        return "direct";
    case BLE_ADV_RSP:
        return "rsp";
    case BLE_ADV_EXT:
        return "ext";
    default:
        return "ind";
    }
}

static size_t advFormatHdr(const ble_adv_entry_t *e, char *hdr, size_t cap) {
    char addrHex[13];
    formatHexAddr(e->addr, addrHex);
    const char *atype =
        e->addrType == WANTED_BLE_ADDR_RANDOM ? "random" : "public";
    int n = snprintf(hdr, cap, "t=%llu addr=%s type=%s rssi=%d kind=%s data=",
                     (unsigned long long)e->tMs, addrHex, atype, (int)e->rssi,
                     advKindStr(e->kind));
    return n > 0 ? (size_t)n : 0;
}

static int parseScanStart(const char *buf, bool *active,
                          ble_addr_filter_t *filter) {
    *active = false;
    memset(filter, 0, sizeof(*filter));
    if (strcmp(buf, "scan start") == 0)
        return 0;
    if (strncmp(buf, "scan start ", 11) != 0)
        return -EINVAL;
    const char *p = buf + 11;
    if (strcmp(p, "active") == 0) {
        *active = true;
        return 0;
    }
    if (strncmp(p, "active ", 7) == 0) {
        *active = true;
        p += 7;
    }
    if (strncmp(p, "addr=", 5) != 0)
        return -EINVAL;
    if (parseHexAddr(p + 5, strlen(p + 5), filter->addr) < 0)
        return -EINVAL;
    filter->enabled = true;
    return 0;
}

static int writeScanCtl(const void *raw, size_t nbyte) {
    if (raw == NULL || nbyte == 0 || nbyte >= BLE_CTL_MAX)
        return -EINVAL;
    char buf[BLE_CTL_MAX];
    memcpy(buf, raw, nbyte);
    size_t len = nbyte;
    if (buf[len - 1] == '\n')
        len--;
    if (len == 0)
        return -EINVAL;
    buf[len] = '\0';

    if (strcmp(buf, "scan stop") == 0) {
        PlatformMutexLock(core.lock);
        bool running = core.scanRunning;
        bool hasStop = core.hasBacking && core.ops.scan_stop != NULL;
        int (*stopFn)(void *) = core.ops.scan_stop;
        void *ctx = core.opsCtx;
        core.scanRunning = false;
        core.scanWanted = false;
        PlatformMutexUnlock(core.lock);
        if (running && hasStop) {
            int rc = stopFn(ctx);
            if (rc < 0)
                return rc;
        }
        return (int)nbyte;
    }

    bool active = false;
    ble_addr_filter_t filter;
    if (parseScanStart(buf, &active, &filter) < 0)
        return -EINVAL;

    PlatformMutexLock(core.lock);
    if (!core.controllerReady) {
        PlatformMutexUnlock(core.lock);
        return -EIO;
    }
    bool wasRunning = core.scanRunning;
    bool hasStop = core.hasBacking && core.ops.scan_stop != NULL;
    int (*stopFn)(void *) = core.ops.scan_stop;
    bool hasStart = core.hasBacking && core.ops.scan_start != NULL;
    int (*startFn)(void *, bool, const ble_addr_filter_t *) =
        core.ops.scan_start;
    void *ctx = core.opsCtx;
    PlatformMutexUnlock(core.lock);

    if (!hasStart)
        return -ENOSYS;
    if (wasRunning && hasStop)
        (void)stopFn(ctx);
    int rc = startFn(ctx, active, &filter);

    PlatformMutexLock(core.lock);
    core.scanRunning =
        (rc == 0) && core.controllerReady && core.scanOwner != NULL;
    core.scanWanted = core.scanRunning;
    core.scanWantActive = active;
    core.scanWantFilter = filter;
    PlatformMutexUnlock(core.lock);
    return rc < 0 ? rc : (int)nbyte;
}

static int readScanAdv(vfs_driver_ctx_t d, const struct ble_fd_t *f, void *buf,
                       size_t nbyte) {
    static const char hex[] = "0123456789abcdef";
    for (;;) {
        PlatformMutexLock(core.lock);
        if (core.advCount > 0 && core.advRing != NULL && core.advData != NULL) {
            const ble_adv_entry_t *e = &core.advRing[core.advHead];
            char hdr[96];
            size_t hdrLen = advFormatHdr(e, hdr, sizeof(hdr));
            size_t total = hdrLen + ((size_t)e->len * 2U) + 1U;
            if (nbyte < total) {
                PlatformMutexUnlock(core.lock);
                return -EINVAL;
            }
            uint8_t *dst = buf;
            memcpy(dst, hdr, hdrLen);
            const uint8_t *src =
                core.advData + (core.advHead * BLE_ADV_SLOT_MAX);
            for (size_t i = 0; i < e->len; i++) {
                dst[hdrLen + (i * 2U)] = hex[(src[i] >> 4) & 0x0FU];
                dst[hdrLen + (i * 2U) + 1U] = hex[src[i] & 0x0FU];
            }
            dst[total - 1U] = '\n';
            core.advHead = (core.advHead + 1U) % CONFIG_WANTED_BLE_ADV_QUEUE;
            core.advCount--;
            PlatformMutexUnlock(core.lock);
            return (int)total;
        }
        if (f->nonblock) {
            PlatformMutexUnlock(core.lock);
            return -EAGAIN;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}
#endif

/* ── GATT characteristic I/O ─────────────────────────────────────────────── */

static bool secMetLocked(const ble_gatt_chr_t *chr) {
    if (chr->security == BLE_SEC_OPEN)
        return true;
    if (chr->security == BLE_SEC_ENCRYPTED)
        return core.encrypted;
    return core.bondedLink;
}

static bool subMetLocked(const ble_gatt_chr_t *chr, const ble_chr_rt_t *rt) {
    if ((chr->props & BLE_CHR_NOTIFY) && rt->subNotify)
        return true;
    if ((chr->props & BLE_CHR_INDICATE) && rt->subIndicate)
        return true;
    return false;
}

static int readGattChr(vfs_driver_ctx_t d, const struct ble_fd_t *f, void *buf,
                       size_t nbyte) {
    uint8_t chrIdx = f->chrIdx;
    if (!(core.chrs[chrIdx].props & (BLE_CHR_WRITE | BLE_CHR_WRITE_NR)))
        return -EPERM;

    for (;;) {
        PlatformMutexLock(core.lock);
        ble_chr_rt_t *rt = &core.chrRt[chrIdx];
        size_t len = 0;
        int popRc = qPop(&rt->rx, buf, nbyte, &len);
        if (popRc < 0) {
            PlatformMutexUnlock(core.lock);
            return popRc;
        }
        if (popRc > 0) {
            PlatformMutexUnlock(core.lock);
            return (int)len;
        }
        if (f->nonblock) {
            PlatformMutexUnlock(core.lock);
            return -EAGAIN;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}

static int sendNotify(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                      uint8_t chrIdx, const uint8_t *data, size_t nbyte) {
    for (;;) {
        PlatformMutexLock(core.lock);
        const ble_gatt_chr_t *chr = &core.chrs[chrIdx];
        const ble_chr_rt_t *rt = &core.chrRt[chrIdx];
        if (!core.controllerReady || !core.connected || !secMetLocked(chr) ||
            !rt->subNotify) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        bool hasFn = core.hasBacking && core.ops.notify != NULL;
        int (*notifyFn)(void *, uint16_t, const uint8_t *, size_t) =
            core.ops.notify;
        void *ctx = core.opsCtx;
        PlatformMutexUnlock(core.lock);

        if (!hasFn)
            return -ENOSYS;
        int rc = notifyFn(ctx, chrIdx, data, nbyte);
        if (rc != -EAGAIN)
            return rc < 0 ? rc : (int)nbyte;
        if (f->nonblock)
            return -EAGAIN;

        /* A full buffer pool raises no event when another user frees it. */
        PlatformMutexLock(core.lock);
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, BLE_TX_RETRY_MS);
        if (wrc < 0)
            return wrc;
    }
}

static int sendIndicate(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                        uint8_t chrIdx, const uint8_t *data, size_t nbyte) {
    ble_ind_wait_t wait = {false, 0};
    int (*indFn)(void *, uint16_t, const uint8_t *, size_t) = NULL;
    void *ctx = NULL;

    for (;;) {
        ble_actions_t act;
        memset(&act, 0, sizeof(act));

        PlatformMutexLock(core.lock);
        uint64_t now = nowMs();
        checkTimersLocked(now, &act);
        const ble_gatt_chr_t *chr = &core.chrs[chrIdx];
        const ble_chr_rt_t *rt = &core.chrRt[chrIdx];
        if (!core.controllerReady || !core.connected || !secMetLocked(chr) ||
            !rt->subIndicate) {
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return -ENOTCONN;
        }
        if (!core.indPending) {
            if (!core.hasBacking || core.ops.indicate == NULL) {
                PlatformMutexUnlock(core.lock);
                execActions(&act);
                return -ENOSYS;
            }
            core.indPending = true;
            core.indChr = chrIdx;
            core.indWait = &wait;
            core.indDeadlineMs = now + BLE_ATT_TIMEOUT_MS;
            indFn = core.ops.indicate;
            ctx = core.opsCtx;
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            break;
        }
        if (f->nonblock) {
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return -EAGAIN;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);
        execActions(&act);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }

    int rc = indFn(ctx, chrIdx, data, nbyte);
    if (rc < 0) {
        PlatformMutexLock(core.lock);
        if (core.indWait == &wait) {
            core.indWait = NULL;
            finishIndicationLocked(rc);
        }
        PlatformMutexUnlock(core.lock);
        return wait.done ? wait.status : rc;
    }

    for (;;) {
        ble_actions_t act;
        memset(&act, 0, sizeof(act));

        PlatformMutexLock(core.lock);
        uint64_t now = nowMs();
        checkTimersLocked(now, &act);
        if (wait.done) {
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return wait.status == 0 ? (int)nbyte : wait.status;
        }
        uint64_t remMs =
            core.indDeadlineMs > now ? core.indDeadlineMs - now : 1;
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);
        execActions(&act);

        int wrc = waitEvent(d->ready, d->wakeFd, remMs);
        if (wrc < 0) {
            PlatformMutexLock(core.lock);
            if (core.indWait == &wait)
                core.indWait = NULL;
            PlatformMutexUnlock(core.lock);
            return wrc;
        }
    }
}

static int pushTxQueue(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                       uint8_t chrIdx, const uint8_t *data, size_t nbyte) {
    for (;;) {
        PlatformMutexLock(core.lock);
        ble_chr_rt_t *rt = &core.chrRt[chrIdx];
        int rc = qPush(&rt->tx, data, nbyte);
        if (rc != -EAGAIN) {
            PlatformMutexUnlock(core.lock);
            return rc < 0 ? rc : (int)nbyte;
        }
        if (f->nonblock) {
            PlatformMutexUnlock(core.lock);
            return -EAGAIN;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}

static int writeGattChr(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                        const void *buf, size_t nbyte) {
    if (nbyte > 0 && buf == NULL)
        return -EINVAL;
    uint8_t chrIdx = f->chrIdx;

    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    checkTimersLocked(nowMs(), &act);
    const ble_gatt_chr_t *chr = &core.chrs[chrIdx];
    bool hasRead = (chr->props & BLE_CHR_READ) != 0;
    bool hasPush = (chr->props & (BLE_CHR_NOTIFY | BLE_CHR_INDICATE)) != 0;
    ble_read_mode_t rmode = chr->readMode;
    uint16_t maxLen = chr->maxLen;

    if (!hasRead && !hasPush) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EACCES;
    }
    if (nbyte > maxLen) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EMSGSIZE;
    }

    if (hasRead && rmode == BLE_READ_VALUE) {
        ble_chr_rt_t *rt = &core.chrRt[chrIdx];
        bool subscribed = hasPush && core.controllerReady && core.connected &&
                          secMetLocked(chr) && subMetLocked(chr, rt);
        if (subscribed) {
            if (nbyte == 0) {
                PlatformMutexUnlock(core.lock);
                execActions(&act);
                return -EINVAL;
            }
            if (core.mtu <= BLE_ATT_HDR_LEN ||
                nbyte > (size_t)(core.mtu - BLE_ATT_HDR_LEN)) {
                PlatformMutexUnlock(core.lock);
                execActions(&act);
                return -EMSGSIZE;
            }
        }
        if (nbyte > 0)
            memcpy(rt->value, buf, nbyte);
        rt->valueLen = (uint16_t)nbyte;
        if (!subscribed) {
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return (int)nbyte;
        }
        bool useInd = (chr->props & BLE_CHR_INDICATE) && rt->subIndicate;
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return useInd ? sendIndicate(d, f, chrIdx, buf, nbyte)
                      : sendNotify(d, f, chrIdx, buf, nbyte);
    }

    if (hasRead && rmode == BLE_READ_QUEUE) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return pushTxQueue(d, f, chrIdx, buf, nbyte);
    }

    /* Pure NOTIFY / INDICATE characteristic. */
    if (nbyte == 0) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EINVAL;
    }
    const ble_chr_rt_t *rt = &core.chrRt[chrIdx];
    if (!core.controllerReady || !core.connected || !secMetLocked(chr) ||
        !subMetLocked(chr, rt)) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -ENOTCONN;
    }
    if (core.mtu <= BLE_ATT_HDR_LEN ||
        nbyte > (size_t)(core.mtu - BLE_ATT_HDR_LEN)) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EMSGSIZE;
    }
    bool useInd = (chr->props & BLE_CHR_INDICATE) && rt->subIndicate;
    PlatformMutexUnlock(core.lock);
    execActions(&act);
    return useInd ? sendIndicate(d, f, chrIdx, buf, nbyte)
                  : sendNotify(d, f, chrIdx, buf, nbyte);
}

#ifdef CONFIG_WANTED_BLE_L2CAP
static int readL2cap(vfs_driver_ctx_t d, const struct ble_fd_t *f, void *buf,
                     size_t nbyte) {
    uint8_t idx = f->chrIdx;
    for (;;) {
        PlatformMutexLock(core.lock);
        ble_l2cap_rt_t *rt = &core.l2cap[idx];
        size_t len = 0;
        int popRc = qPop(&rt->rx, buf, nbyte, &len);
        if (popRc != 0) {
            bool kick = popRc > 0 && rt->rxStalled && core.hasBacking &&
                        core.ops.l2cap_rx_ready != NULL;
            int (*readyFn)(void *, uint8_t) = core.ops.l2cap_rx_ready;
            void *ctx = core.opsCtx;
            if (kick)
                rt->rxStalled = false;
            PlatformMutexUnlock(core.lock);
            if (kick)
                (void)readyFn(ctx, idx);
            return popRc < 0 ? popRc : (int)len;
        }
        if (f->nonblock) {
            PlatformMutexUnlock(core.lock);
            return -EAGAIN;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}

static int writeL2cap(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                      const void *buf, size_t nbyte) {
    if (nbyte > 0 && buf == NULL)
        return -EINVAL;
    uint8_t idx = f->chrIdx;
    for (;;) {
        PlatformMutexLock(core.lock);
        const ble_l2cap_rt_t *rt = &core.l2cap[idx];
        size_t limit = rt->maxSdu;
        if (rt->peerMtu != 0 && rt->peerMtu < limit)
            limit = rt->peerMtu;
        int (*sendFn)(void *, uint8_t, const uint8_t *, size_t) =
            core.ops.l2cap_send;
        void *ctx = core.opsCtx;
        int err = 0;
        if (nbyte > limit)
            err = -EMSGSIZE;
        else if (!rt->open || !core.controllerReady || !core.connected)
            err = -ENOTCONN;
        else if (!core.hasBacking || sendFn == NULL)
            err = -ENOTSUP;
        if (err < 0 || nbyte == 0) {
            PlatformMutexUnlock(core.lock);
            return err;
        }
        if (!f->nonblock)
            waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int rc = sendFn(ctx, idx, buf, nbyte);
        if (rc != -EAGAIN) {
            if (!f->nonblock)
                BleL2capWatch(d->ready, false);
            return rc == 0 ? (int)nbyte : rc;
        }
        if (f->nonblock)
            return -EAGAIN;
        int wrc = waitEvent(d->ready, d->wakeFd, BLE_TX_RETRY_MS);
        if (wrc < 0)
            return wrc;
    }
}

/* The owner left: refuse further opens and end the channel if it is open. */
static void releaseL2capOwner(const struct vfs_driver_ctx_t *d, uint8_t idx) {
    PlatformMutexLock(core.lock);
    if (idx >= core.l2capCount || core.l2cap[idx].owner != d) {
        PlatformMutexUnlock(core.lock);
        return;
    }
    ble_l2cap_rt_t *rt = &core.l2cap[idx];
    bool wasOpen = rt->open;
    int (*discFn)(void *, uint8_t) = core.ops.l2cap_disconnect;
    void *ctx = core.opsCtx;
    bool canDisc = core.hasBacking && discFn != NULL;
    rt->owner = NULL;
    rt->openCount = 0;
    rt->open = false;
    rt->peerMtu = 0;
    rt->rxStalled = false;
    qClear(&rt->rx);
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    if (wasOpen && canDisc)
        (void)discFn(ctx, idx);
}

/* ── Socket view of the channels ─────────────────────────────────────────── */

/* End a channel's connection, keep its holder. Returns whether the backing
 * has a link to drop. */
static bool dropConnectionLocked(ble_l2cap_rt_t *rt) {
    bool wasOpen = rt->open;
    rt->claimed = false;
    rt->open = false;
    rt->peerMtu = 0;
    rt->rxStalled = false;
    qClear(&rt->rx);
    notifyWaitersLocked();
    return wasOpen && core.hasBacking && core.ops.l2cap_disconnect != NULL;
}

static void disconnectChan(uint8_t idx, bool drop) {
    if (drop)
        (void)core.ops.l2cap_disconnect(core.opsCtx, idx);
}

static ble_l2cap_rt_t *sockChanLocked(uint8_t chan, const void *token) {
    if (chan >= core.l2capCount || token == NULL ||
        core.l2cap[chan].sock != token)
        return NULL;
    return &core.l2cap[chan];
}

int BleL2capSockAttach(const char *name, bool listen, const void *token) {
    if (name == NULL || token == NULL)
        return -EINVAL;
    ensureLock();
    PlatformMutexLock(core.lock);
    int rc = core.l2capCount == 0 ? -ENODEV : -ENOENT;
    for (uint8_t i = 0; i < core.l2capCount; i++) {
        ble_l2cap_rt_t *rt = &core.l2cap[i];
        if (strcmp(rt->name, name) != 0)
            continue;
        if (rt->owner != NULL || rt->sock != NULL) {
            rc = -EBUSY;
            break;
        }
        rt->sock = token;
        rt->sockListen = listen;
        rt->sockOpen = !listen;
        rt->claimed = false;
        rc = i;
        break;
    }
    PlatformMutexUnlock(core.lock);
    return rc;
}

void BleL2capSockDetach(uint8_t chan, const void *token) {
    PlatformMutexLock(core.lock);
    ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
    bool drop = false;
    if (rt != NULL) {
        drop = dropConnectionLocked(rt);
        rt->sock = NULL;
        rt->sockOpen = false;
        rt->sockListen = false;
    }
    PlatformMutexUnlock(core.lock);
    disconnectChan(chan, drop);
}

void BleL2capSockListen(uint8_t chan, const void *token, bool on) {
    PlatformMutexLock(core.lock);
    ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
    bool drop = false;
    if (rt != NULL) {
        rt->sockOpen = on;
        if (!on)
            drop = dropConnectionLocked(rt);
    }
    PlatformMutexUnlock(core.lock);
    disconnectChan(chan, drop);
}

void BleL2capSockRelease(uint8_t chan, const void *token) {
    PlatformMutexLock(core.lock);
    ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
    bool drop = rt != NULL && dropConnectionLocked(rt);
    PlatformMutexUnlock(core.lock);
    disconnectChan(chan, drop);
}

int BleL2capSockClaim(uint8_t chan, const void *token, bool wait,
                      const ble_l2cap_io_t *io) {
    for (;;) {
        PlatformMutexLock(core.lock);
        ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
        if (rt == NULL) {
            PlatformMutexUnlock(core.lock);
            return -EBADF;
        }
        if (rt->claimed) {
            PlatformMutexUnlock(core.lock);
            return 0;
        }
        if (rt->open) {
            rt->claimed = true;
            PlatformMutexUnlock(core.lock);
            return 0;
        }
        if (!wait || io->nonblock) {
            PlatformMutexUnlock(core.lock);
            return wait ? -EAGAIN : -ECONNREFUSED;
        }
        waitAddLocked(io->ready);
        PlatformMutexUnlock(core.lock);
        int wrc = waitEvent(io->ready, io->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}

int BleL2capSockRead(uint8_t chan, const void *token, void *buf, size_t nbyte,
                     const ble_l2cap_io_t *io) {
    for (;;) {
        PlatformMutexLock(core.lock);
        ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
        if (rt == NULL || !rt->claimed) {
            PlatformMutexUnlock(core.lock);
            return rt == NULL ? -EBADF : -ENOTCONN;
        }
        size_t got = qReadStream(&rt->rx, buf, nbyte);
        if (got > 0 || nbyte == 0 || !rt->open) {
            bool kick = got > 0 && rt->rxStalled && core.hasBacking &&
                        core.ops.l2cap_rx_ready != NULL;
            if (kick)
                rt->rxStalled = false;
            PlatformMutexUnlock(core.lock);
            if (kick)
                (void)core.ops.l2cap_rx_ready(core.opsCtx, chan);
            return (int)got; /* 0 with the channel closed is end of file */
        }
        if (io->nonblock) {
            PlatformMutexUnlock(core.lock);
            return -EAGAIN;
        }
        waitAddLocked(io->ready);
        PlatformMutexUnlock(core.lock);
        int wrc = waitEvent(io->ready, io->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}

int BleL2capSockWrite(uint8_t chan, const void *token, const void *buf,
                      size_t nbyte, const ble_l2cap_io_t *io) {
    if (nbyte > 0 && buf == NULL)
        return -EINVAL;
    const uint8_t *src = buf;
    size_t done = 0;
    bool armed = false;
    while (done < nbyte) {
        PlatformMutexLock(core.lock);
        const ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
        int err = 0;
        size_t limit = 0;
        if (rt == NULL)
            err = -EBADF;
        else if (!rt->claimed || !rt->open || !core.controllerReady ||
                 !core.connected)
            err = -ENOTCONN;
        else if (!core.hasBacking || core.ops.l2cap_send == NULL)
            err = -ENOTSUP;
        else
            limit = rt->peerMtu != 0 && rt->peerMtu < rt->maxSdu ? rt->peerMtu
                                                                 : rt->maxSdu;
        if (err < 0) {
            if (armed)
                waitDelLocked(io->ready);
            PlatformMutexUnlock(core.lock);
            return done > 0 ? (int)done : err;
        }
        size_t n = nbyte - done < limit ? nbyte - done : limit;
        int (*sendFn)(void *, uint8_t, const uint8_t *, size_t) =
            core.ops.l2cap_send;
        void *ctx = core.opsCtx;
        if (!io->nonblock && !armed) {
            waitAddLocked(io->ready);
            armed = true;
        }
        PlatformMutexUnlock(core.lock);

        int rc = sendFn(ctx, chan, src + done, n);
        if (rc == 0) {
            done += n;
            continue;
        }
        if (rc != -EAGAIN) {
            if (armed)
                BleL2capWatch(io->ready, false);
            return done > 0 ? (int)done : rc;
        }
        if (io->nonblock)
            return done > 0 ? (int)done : -EAGAIN;
        int wrc = waitEvent(io->ready, io->wakeFd, BLE_TX_RETRY_MS);
        armed = false;
        if (wrc < 0)
            return done > 0 ? (int)done : wrc;
    }
    if (armed)
        BleL2capWatch(io->ready, false);
    return (int)done;
}

int BleL2capSockPoll(uint8_t chan, const void *token, bool listener,
                     uint32_t *avail) {
    PlatformMutexLock(core.lock);
    const ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
    int mask = 0;
    if (avail != NULL)
        *avail = 0;
    if (rt == NULL) {
        mask = -EBADF;
    } else if (listener) {
        if (rt->open && !rt->claimed)
            mask = VFS_POLL_IN;
    } else if (!rt->claimed) {
        mask = -ENOTCONN;
    } else {
        if (avail != NULL)
            *avail = (uint32_t)rt->rx.usedBytes;
        if (rt->rx.usedBytes > 0)
            mask |= VFS_POLL_IN;
        if (!rt->open)
            mask |= VFS_POLL_IN | VFS_POLL_HUP;
        else if (core.controllerReady && core.connected)
            mask |= VFS_POLL_OUT;
    }
    PlatformMutexUnlock(core.lock);
    return mask;
}

bool BleL2capSockConnected(uint8_t chan, const void *token) {
    PlatformMutexLock(core.lock);
    const ble_l2cap_rt_t *rt = sockChanLocked(chan, token);
    bool up = rt != NULL && rt->claimed && rt->open;
    PlatformMutexUnlock(core.lock);
    return up;
}

void BleL2capWatch(struct plat_ready_t *ready, bool arm) {
    if (ready == NULL || core.lock == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (arm)
        waitAddLocked(ready);
    else
        waitDelLocked(ready);
    PlatformMutexUnlock(core.lock);
}
#endif

/* ── Central role state, control, and GATT client I/O ───────────────────────
 */

#ifdef CONFIG_WANTED_BLE_CENTRAL
static const char *centralStateStr(ble_central_state_t s) {
    switch (s) {
    case BLE_CENTRAL_CONNECTING:
        return "connecting";
    case BLE_CENTRAL_DISCOVERING:
        return "discovering";
    case BLE_CENTRAL_READY:
        return "ready";
    default:
        return "idle";
    }
}

static const char *centralSecStr(ble_central_sec_t s) {
    switch (s) {
    case BLE_CENTRAL_SEC_ENCRYPTED:
        return "encrypted";
    case BLE_CENTRAL_SEC_AUTHENTICATED:
        return "authenticated";
    case BLE_CENTRAL_SEC_LESC:
        return "lesc";
    default:
        return "none";
    }
}

static size_t renderCentralState(char *out, size_t cap) {
    ble_text_t t = {out, cap, 0, false};
    ble_actions_t act;
    memset(&act, 0, sizeof(act));

    PlatformMutexLock(core.lock);
    checkTimersLocked(nowMs(), &act);
    textAppend(&t, "state=%s\n", centralStateStr(core.central.state));
    if (core.central.state != BLE_CENTRAL_IDLE) {
        char addrHex[13];
        formatHexAddr(core.central.addr, addrHex);
        textAppend(&t, "addr=%s\naddr_type=%s\n", addrHex,
                   core.central.addrType == WANTED_BLE_ADDR_RANDOM ? "random"
                                                                   : "public");
    }
    if (core.central.state == BLE_CENTRAL_READY)
        textAppend(&t, "mtu=%u\n", (unsigned)core.central.mtu);
    textAppend(&t, "security=%s\n", centralSecStr(core.central.security));
    if (core.central.pairWaitKind == BLE_CENTRAL_PAIR_COMPARE)
        textAppend(&t, "pairing=compare %06lu\n",
                   (unsigned long)core.central.pairCode);
    else if (core.central.pairWaitKind == BLE_CENTRAL_PAIR_PASSKEY)
        textAppend(&t, "pairing=passkey\n");
    else if (core.central.pairWaitKind == BLE_CENTRAL_PAIR_DISPLAY)
        textAppend(&t, "pairing=display %06lu\n",
                   (unsigned long)core.central.pairCode);
    if (core.central.hasPairResult) {
        if (core.central.pairOk)
            textAppend(&t, "pair_result=ok\n");
        else
            textAppend(&t, "pair_result=failed %s\n",
                       core.central.pairFailReason);
    }
    if (core.central.attErr != 0)
        textAppend(&t, "att_err=0x%02x\n", (unsigned)core.central.attErr);
    else
        textAppend(&t, "att_err=0\n");
    if (core.central.connErr[0] != '\0')
        textAppend(&t, "conn_err=%s\n", core.central.connErr);
    textAppend(&t, "notify_dropped=%lu\n",
               (unsigned long)core.central.notifyDropped);
    PlatformMutexUnlock(core.lock);
    execActions(&act);
    return t.len;
}

static size_t renderCentralProps(uint8_t chrIdx, char *out, size_t cap) {
    static const struct {
        uint8_t bit;
        const char *word;
    } map[] = {
        {BLE_CENTRAL_PROP_BROADCAST, "broadcast"},
        {BLE_CENTRAL_PROP_READ, "read"},
        {BLE_CENTRAL_PROP_WRITE_NR, "write_nr"},
        {BLE_CENTRAL_PROP_WRITE, "write"},
        {BLE_CENTRAL_PROP_NOTIFY, "notify"},
        {BLE_CENTRAL_PROP_INDICATE, "indicate"},
        {BLE_CENTRAL_PROP_AUTH_WRITE, "auth_write"},
        {BLE_CENTRAL_PROP_EXT, "ext"},
    };
    PlatformMutexLock(core.lock);
    uint8_t props =
        chrIdx < core.central.chrCount ? core.central.chrs[chrIdx].props : 0;
    PlatformMutexUnlock(core.lock);

    size_t pos = 0;
    out[0] = '\0';
    bool first = true;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!(props & map[i].bit))
            continue;
        int n = snprintf(out + pos, cap - pos, "%s%s", first ? "" : " ",
                         map[i].word);
        if (n < 0 || (size_t)n >= cap - pos)
            break;
        pos += (size_t)n;
        first = false;
    }
    if (pos + 1U < cap) {
        out[pos++] = '\n';
        out[pos] = '\0';
    }
    return pos;
}

static int mapAttErr(uint8_t attErr) {
    switch (attErr) {
    case 0x02:
    case 0x03:
    case 0x05:
    case 0x08:
    case 0x0F:
        return -EACCES;
    case 0x0D:
        return -EMSGSIZE;
    default:
        return -EIO;
    }
}

static int parseConnectCmd(const char *buf, uint8_t addr[BLE_ADDR_LEN],
                           ble_addr_type_t *addrType, uint32_t *secs) {
    if (strncmp(buf, "connect ", 8) != 0)
        return -EINVAL;
    const char *p = buf + 8;
    const char *sp = strchr(p, ' ');
    if (sp == NULL || parseHexAddr(p, (size_t)(sp - p), addr) < 0)
        return -EINVAL;
    p = sp + 1;
    const char *sp2 = strchr(p, ' ');
    size_t tlen = sp2 != NULL ? (size_t)(sp2 - p) : strlen(p);
    if (tlen == 6 && strncmp(p, "public", 6) == 0)
        *addrType = WANTED_BLE_ADDR_PUBLIC;
    else if (tlen == 6 && strncmp(p, "random", 6) == 0)
        *addrType = WANTED_BLE_ADDR_RANDOM;
    else
        return -EINVAL;

    *secs = BLE_CENTRAL_CONN_DEFAULT_S;
    if (sp2 != NULL) {
        const char *num = sp2 + 1;
        if (parseUint(num, strlen(num), secs) < 0 ||
            *secs < BLE_CENTRAL_CONN_MIN_S || *secs > BLE_CENTRAL_CONN_MAX_S)
            return -EINVAL;
    }
    return 0;
}

static int centralConnectCmd(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                             const char *buf, size_t nbyte) {
    uint8_t addr[BLE_ADDR_LEN];
    ble_addr_type_t addrType = WANTED_BLE_ADDR_PUBLIC;
    uint32_t secs = 0;
    if (parseConnectCmd(buf, addr, &addrType, &secs) < 0)
        return -EINVAL;
    if (f->nonblock)
        return -EAGAIN;

    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    checkTimersLocked(nowMs(), &act);
    if (!core.controllerReady) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EIO;
    }
    if (core.central.state != BLE_CENTRAL_IDLE) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EISCONN;
    }
#if CONFIG_WANTED_BLE_MAX_CONNECTIONS == 1
    if (core.connected) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -EBUSY;
    }
#endif
    if (!core.hasBacking || core.ops.central_connect == NULL) {
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return -ENOSYS;
    }

    int (*connFn)(void *, const uint8_t[BLE_ADDR_LEN], ble_addr_type_t,
                  uint16_t) = core.ops.central_connect;
    void *ctx = core.opsCtx;
    centralClearDiscoveryLocked();
    core.central.hasPairResult = false;
    core.central.pairFailReason[0] = '\0';
    core.central.attErr = 0;
    core.central.connErr[0] = '\0';
    core.central.connTimedOut = false;
    core.central.discFailed = false;
    core.central.notifyDropped = 0;
    memcpy(core.central.addr, addr, BLE_ADDR_LEN);
    core.central.addrType = addrType;
    core.central.state = BLE_CENTRAL_CONNECTING;
    uint32_t myGen = ++core.central.connGen;
    core.central.connDeadlineMs = nowMs() + ((uint64_t)secs * BLE_MS_PER_S);
    reconcileAdvLocked(&act);
    PlatformMutexUnlock(core.lock);
    execActions(&act);

    int rc = connFn(ctx, addr, addrType, (uint16_t)(secs * BLE_MS_PER_S));
    if (rc < 0) {
        memset(&act, 0, sizeof(act));
        PlatformMutexLock(core.lock);
        if (core.central.state == BLE_CENTRAL_CONNECTING &&
            core.central.connGen == myGen)
            centralEnterIdleLocked("connect_failed", &act);
        PlatformMutexUnlock(core.lock);
        execActions(&act);
        return rc;
    }

    for (;;) {
        memset(&act, 0, sizeof(act));
        PlatformMutexLock(core.lock);
        uint64_t now = nowMs();
        checkTimersLocked(now, &act);
        bool done = core.central.connGen != myGen ||
                    core.central.state == BLE_CENTRAL_READY ||
                    core.central.state == BLE_CENTRAL_IDLE;
        int outRc = 0;
        uint64_t remMs = 1;
        if (done) {
            if (core.central.state == BLE_CENTRAL_READY &&
                core.central.connGen == myGen)
                outRc = (int)nbyte;
            else if (core.central.connTimedOut)
                outRc = -ETIMEDOUT;
            else
                outRc = -EIO;
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return outRc;
        }
        if (core.central.state == BLE_CENTRAL_CONNECTING &&
            core.central.connDeadlineMs > now)
            remMs = core.central.connDeadlineMs - now;
        else if (core.central.state == BLE_CENTRAL_DISCOVERING)
            remMs = BLE_ATT_TIMEOUT_MS;
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);
        execActions(&act);

        int wrc = waitEvent(d->ready, d->wakeFd, remMs);
        if (wrc < 0)
            return wrc;
    }
}

static int writeCentralCtl(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                           const void *raw, size_t nbyte) {
    if (raw == NULL || nbyte == 0 || nbyte >= BLE_CTL_MAX)
        return -EINVAL;
    char buf[BLE_CTL_MAX];
    memcpy(buf, raw, nbyte);
    size_t len = nbyte;
    if (buf[len - 1] == '\n')
        len--;
    if (len == 0)
        return -EINVAL;
    buf[len] = '\0';

    if (strncmp(buf, "connect ", 8) == 0 || strcmp(buf, "connect") == 0)
        return centralConnectCmd(d, f, buf, nbyte);

    if (strcmp(buf, "disconnect") == 0) {
        ble_actions_t act;
        memset(&act, 0, sizeof(act));
        PlatformMutexLock(core.lock);
        bool active = core.central.state != BLE_CENTRAL_IDLE;
        bool hasFn = core.hasBacking && core.ops.central_disconnect != NULL;
        int (*discFn)(void *) = core.ops.central_disconnect;
        void *ctx = core.opsCtx;
        if (active)
            centralEnterIdleLocked("local", &act);
        PlatformMutexUnlock(core.lock);
        if (active && hasFn)
            (void)discFn(ctx);
        execActions(&act);
        return (int)nbyte;
    }

    if (strcmp(buf, "pair") == 0) {
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            core.central.pairWaitKind != BLE_CENTRAL_PAIR_NONE) {
            PlatformMutexUnlock(core.lock);
            return -EINVAL;
        }
        bool hasFn = core.hasBacking && core.ops.central_pair != NULL;
        int (*pairFn)(void *) = core.ops.central_pair;
        void *ctx = core.opsCtx;
        core.central.hasPairResult = false;
        core.central.pairTimedOut = false;
        core.central.pairFailReason[0] = '\0';
        PlatformMutexUnlock(core.lock);
        if (!hasFn)
            return -ENOSYS;
        int rc = pairFn(ctx);
        return rc < 0 ? rc : (int)nbyte;
    }

    if (strcmp(buf, "pair confirm") == 0 || strcmp(buf, "pair reject") == 0) {
        bool confirm = strcmp(buf, "pair confirm") == 0;
        PlatformMutexLock(core.lock);
        if (!centralLinkUpLocked() ||
            core.central.pairWaitKind != BLE_CENTRAL_PAIR_COMPARE) {
            PlatformMutexUnlock(core.lock);
            return -EINVAL;
        }
        bool hasFn = core.hasBacking && core.ops.central_pair_reply != NULL;
        int (*replyFn)(void *, bool) = core.ops.central_pair_reply;
        void *ctx = core.opsCtx;
        core.central.pairWaitKind = BLE_CENTRAL_PAIR_NONE;
        notifyWaitersLocked();
        PlatformMutexUnlock(core.lock);
        if (!hasFn)
            return -ENOSYS;
        int rc = replyFn(ctx, confirm);
        return rc < 0 ? rc : (int)nbyte;
    }

    if (strncmp(buf, "passkey ", 8) == 0) {
        const char *digits = buf + 8;
        uint32_t code = 0;
        if (strlen(digits) != 6 || parseUint(digits, 6, &code) < 0)
            return -EINVAL;
        PlatformMutexLock(core.lock);
        if (!centralLinkUpLocked() ||
            core.central.pairWaitKind != BLE_CENTRAL_PAIR_PASSKEY) {
            PlatformMutexUnlock(core.lock);
            return -EINVAL;
        }
        bool hasFn = core.hasBacking && core.ops.central_passkey != NULL;
        int (*pkFn)(void *, uint32_t) = core.ops.central_passkey;
        void *ctx = core.opsCtx;
        core.central.pairWaitKind = BLE_CENTRAL_PAIR_NONE;
        notifyWaitersLocked();
        PlatformMutexUnlock(core.lock);
        if (!hasFn)
            return -ENOSYS;
        int rc = pkFn(ctx, code);
        return rc < 0 ? rc : (int)nbyte;
    }

    return -EINVAL;
}

/* The waiter leaves a request it started. One the stack still holds keeps the
 * slot until it completes, so its late answer cannot reach the next request. */
static void centralAttLeaveLocked(uint32_t attGen) {
    if (!core.central.attPending || core.central.attGen != attGen)
        return;
    if (core.central.attDone)
        core.central.attPending = false;
    else
        core.central.attOrphan = true;
    notifyWaitersLocked();
}

/* Runs one ATT request, waiting for the slot first. With detach, returns once
 * the request is sent; the slot frees itself when the stack completes it. */
static int centralRunAtt(vfs_driver_ctx_t d, uint32_t connGen, uint8_t op,
                         uint16_t handle, const uint8_t *wbuf, size_t wlen,
                         ble_sub_mode_t subMode, uint8_t *rbuf, size_t rcap,
                         size_t *rlen, bool detach) {
    int (*readFn)(void *, uint16_t) = NULL;
    int (*writeFn)(void *, uint16_t, const uint8_t *, size_t) = NULL;
    int (*subFn)(void *, uint16_t, ble_sub_mode_t) = NULL;
    void *ctx = NULL;
    uint32_t myAttGen = 0;

    for (;;) {
        ble_actions_t act;
        memset(&act, 0, sizeof(act));
        PlatformMutexLock(core.lock);
        uint64_t now = nowMs();
        checkTimersLocked(now, &act);
        if (core.central.state != BLE_CENTRAL_READY ||
            core.central.connGen != connGen) {
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return -ENOTCONN;
        }
        if (!core.central.attPending) {
            if (!core.hasBacking) {
                PlatformMutexUnlock(core.lock);
                execActions(&act);
                return -ENOSYS;
            }
            readFn = core.ops.gattc_read;
            writeFn = core.ops.gattc_write;
            subFn = core.ops.gattc_subscribe;
            ctx = core.opsCtx;
            if ((op == BLE_ATT_OP_READ && readFn == NULL) ||
                (op == BLE_ATT_OP_WRITE && writeFn == NULL) ||
                (op == BLE_ATT_OP_SUB && subFn == NULL)) {
                PlatformMutexUnlock(core.lock);
                execActions(&act);
                return -ENOSYS;
            }
            core.central.attPending = true;
            core.central.attOrphan = false;
            core.central.attOp = op;
            myAttGen = ++core.central.attGen;
            core.central.attDone = false;
            core.central.attStatus = 0;
            core.central.attOpErr = 0;
            core.central.readLen = 0;
            core.central.attDeadlineMs = now + BLE_ATT_TIMEOUT_MS;
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            break;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);
        execActions(&act);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }

    int rc = 0;
    if (op == BLE_ATT_OP_READ)
        rc = readFn(ctx, handle);
    else if (op == BLE_ATT_OP_WRITE)
        rc = writeFn(ctx, handle, wbuf, wlen);
    else
        rc = subFn(ctx, handle, subMode);

    if (rc < 0) {
        PlatformMutexLock(core.lock);
        /* A disconnect may already have completed this request. */
        if (core.central.attPending && core.central.attGen == myAttGen) {
            core.central.attPending = false;
            notifyWaitersLocked();
        }
        PlatformMutexUnlock(core.lock);
        return rc;
    }
    if (detach) {
        PlatformMutexLock(core.lock);
        centralAttLeaveLocked(myAttGen);
        PlatformMutexUnlock(core.lock);
        return 0;
    }

    for (;;) {
        ble_actions_t act;
        memset(&act, 0, sizeof(act));
        PlatformMutexLock(core.lock);
        uint64_t now = nowMs();
        checkTimersLocked(now, &act);
        if (core.central.attGen == myAttGen && core.central.attDone) {
            int st = core.central.attStatus;
            uint8_t attErr = core.central.attOpErr;
            size_t got = core.central.readLen;
            int outRc = 0;
            if (attErr != 0) {
                outRc = mapAttErr(attErr);
            } else if (st < 0) {
                outRc = st;
            } else if (op == BLE_ATT_OP_READ) {
                if (rcap < got) {
                    outRc = -EINVAL;
                } else {
                    if (got > 0 && rbuf != NULL)
                        memcpy(rbuf, core.central.readBuf, got);
                    if (rlen != NULL)
                        *rlen = got;
                }
            }
            core.central.attPending = false;
            notifyWaitersLocked();
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return outRc;
        }
        if (core.central.state != BLE_CENTRAL_READY ||
            core.central.connGen != connGen) {
            if (core.central.attGen == myAttGen)
                core.central.attPending = false;
            notifyWaitersLocked();
            PlatformMutexUnlock(core.lock);
            execActions(&act);
            return -ENOTCONN;
        }
        uint64_t remMs = core.central.attDeadlineMs > now
                             ? core.central.attDeadlineMs - now
                             : 1;
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);
        execActions(&act);

        int wrc = waitEvent(d->ready, d->wakeFd, remMs);
        if (wrc < 0) {
            PlatformMutexLock(core.lock);
            centralAttLeaveLocked(myAttGen);
            PlatformMutexUnlock(core.lock);
            return wrc;
        }
    }
}

static int readCentralValue(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                            void *buf, size_t nbyte) {
    PlatformMutexLock(core.lock);
    if (core.central.state != BLE_CENTRAL_READY ||
        f->connGen != core.central.connGen ||
        f->chrIdx >= core.central.chrCount) {
        PlatformMutexUnlock(core.lock);
        return -ENOTCONN;
    }
    const ble_cchr_t *c = &core.central.chrs[f->chrIdx];
    if (!(c->props & BLE_CENTRAL_PROP_READ)) {
        PlatformMutexUnlock(core.lock);
        return -EPERM;
    }
    uint16_t valHandle = c->valHandle;
    PlatformMutexUnlock(core.lock);

    size_t got = 0;
    int rc = centralRunAtt(d, f->connGen, BLE_ATT_OP_READ, valHandle, NULL, 0,
                           BLE_SUB_NONE, buf, nbyte, &got, false);
    return rc < 0 ? rc : (int)got;
}

static int writeCentralValue(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                             const void *buf, size_t nbyte) {
    if (nbyte > 0 && buf == NULL)
        return -EINVAL;
    if (nbyte > BLE_GATT_MAX_LEN)
        return -EMSGSIZE;

    PlatformMutexLock(core.lock);
    if (core.central.state != BLE_CENTRAL_READY ||
        f->connGen != core.central.connGen ||
        f->chrIdx >= core.central.chrCount) {
        PlatformMutexUnlock(core.lock);
        return -ENOTCONN;
    }
    const ble_cchr_t *c = &core.central.chrs[f->chrIdx];
    if (!(c->props & BLE_CENTRAL_PROP_WRITE)) {
        PlatformMutexUnlock(core.lock);
        return -EACCES;
    }
    uint16_t valHandle = c->valHandle;
    PlatformMutexUnlock(core.lock);

    int rc = centralRunAtt(d, f->connGen, BLE_ATT_OP_WRITE, valHandle, buf,
                           nbyte, BLE_SUB_NONE, NULL, 0, NULL, false);
    return rc < 0 ? rc : (int)nbyte;
}

static int writeCentralCmd(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                           const void *buf, size_t nbyte) {
    if (nbyte > 0 && buf == NULL)
        return -EINVAL;
    for (;;) {
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            f->connGen != core.central.connGen ||
            f->chrIdx >= core.central.chrCount) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        const ble_cchr_t *c = &core.central.chrs[f->chrIdx];
        if (!(c->props & BLE_CENTRAL_PROP_WRITE_NR)) {
            PlatformMutexUnlock(core.lock);
            return -EACCES;
        }
        if (core.central.mtu <= BLE_ATT_HDR_LEN ||
            nbyte > (size_t)(core.central.mtu - BLE_ATT_HDR_LEN)) {
            PlatformMutexUnlock(core.lock);
            return -EMSGSIZE;
        }
        bool hasFn = core.hasBacking && core.ops.gattc_write_cmd != NULL;
        int (*cmdFn)(void *, uint16_t, const uint8_t *, size_t) =
            core.ops.gattc_write_cmd;
        void *ctx = core.opsCtx;
        uint16_t valHandle = c->valHandle;
        PlatformMutexUnlock(core.lock);

        if (!hasFn)
            return -ENOSYS;
        int rc = cmdFn(ctx, valHandle, buf, nbyte);
        if (rc != -EAGAIN)
            return rc < 0 ? rc : (int)nbyte;
        if (f->nonblock)
            return -EAGAIN;

        PlatformMutexLock(core.lock);
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, BLE_TX_RETRY_MS);
        if (wrc < 0)
            return wrc;
    }
}

static int readCentralNotify(vfs_driver_ctx_t d, const struct ble_fd_t *f,
                             void *buf, size_t nbyte) {
    for (;;) {
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            f->connGen != core.central.connGen ||
            f->chrIdx >= core.central.chrCount) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        ble_cchr_t *c = &core.central.chrs[f->chrIdx];
        size_t len = 0;
        int popRc = qPop(c->notifyRx, buf, nbyte, &len);
        if (popRc < 0) {
            PlatformMutexUnlock(core.lock);
            return popRc;
        }
        if (popRc > 0) {
            PlatformMutexUnlock(core.lock);
            return (int)len;
        }
        if (f->nonblock) {
            PlatformMutexUnlock(core.lock);
            return -EAGAIN;
        }
        waitAddLocked(d->ready);
        PlatformMutexUnlock(core.lock);

        int wrc = waitEvent(d->ready, d->wakeFd, 0);
        if (wrc < 0)
            return wrc;
    }
}
#endif

/* ── VFS operations ──────────────────────────────────────────────────────── */

static int _Destroy(struct vfs_driver_t *drv);
static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags);
static int _Close(vfs_driver_ctx_t d, int fd);
static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *s);
static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte);
static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte);
static void _SetWake(vfs_driver_ctx_t d, int fd);
static void _SetReady(vfs_driver_ctx_t d, struct plat_ready_t *ready);
static void _PollWatch(vfs_driver_ctx_t d, int fd, struct plat_ready_t *ready,
                       bool arm);
static int _Poll(vfs_driver_ctx_t d, int fd, uint32_t *avail);
static int _SetFlags(vfs_driver_ctx_t d, int fd, vfs_oflags_t flags);
static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed);

/* Role buffers are allocated at launch, never from a wapp's own call. */
static void detachRoleBuffers(uint8_t grants) {
    PlatformMutexLock(core.lock);
#ifdef CONFIG_WANTED_BLE_SCAN
    if ((grants & BLE_GRANT_SCAN) && core.scanGrants > 0)
        core.scanGrants--;
    if ((grants & BLE_GRANT_SCAN) && core.scanGrants == 0) {
        WantedFree(core.advRing);
        WantedFree(core.advData);
        core.advRing = NULL;
        core.advData = NULL;
        core.advHead = 0;
        core.advCount = 0;
    }
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if ((grants & BLE_GRANT_CENTRAL) && core.centralGrants > 0)
        core.centralGrants--;
    if ((grants & BLE_GRANT_CENTRAL) && core.centralGrants == 0) {
        for (size_t i = 0; i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES; i++)
            qFree(&core.notifyPool[i]);
        core.notifyPoolUsed = 0;
    }
#endif
    (void)grants;
    PlatformMutexUnlock(core.lock);
}

static int attachRoleBuffers(uint8_t grants) {
    int rc = 0;
    PlatformMutexLock(core.lock);
#ifdef CONFIG_WANTED_BLE_SCAN
    if (grants & BLE_GRANT_SCAN) {
        if (core.scanGrants == 0) {
            core.advRing = WantedMalloc(CONFIG_WANTED_BLE_ADV_QUEUE *
                                        sizeof(*core.advRing));
            core.advData = WantedMalloc((size_t)CONFIG_WANTED_BLE_ADV_QUEUE *
                                        BLE_ADV_SLOT_MAX);
            core.advHead = 0;
            core.advCount = 0;
        }
        core.scanGrants++;
        if (core.advRing == NULL || core.advData == NULL)
            rc = -ENOMEM;
    }
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (grants & BLE_GRANT_CENTRAL) {
        if (core.centralGrants == 0) {
            core.notifyPoolUsed = 0;
            for (size_t i = 0; i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES;
                 i++) {
                if (qInitExact(&core.notifyPool[i],
                               (size_t)CONFIG_WANTED_BLE_CENTRAL_NOTIFY_QUEUE *
                                   BLE_GATT_MAX_LEN,
                               CONFIG_WANTED_BLE_CENTRAL_NOTIFY_QUEUE) < 0)
                    rc = -ENOMEM;
            }
        }
        core.centralGrants++;
    }
#endif
    PlatformMutexUnlock(core.lock);
    /* cppcheck-suppress knownConditionTrueFalse ; fails only with scan/central
     */
    if (rc < 0)
        detachRoleBuffers(grants);
    return rc;
}

vfs_driver_t *VfsBleInit(const wapp_t *wapp, const char *options) {
    (void)wapp;
    uint8_t grants = 0;
    int rc = parseGrant(options, &grants);
    if (rc < 0) {
        errno = -rc;
        return NULL;
    }

    ensureLock();
    vfs_driver_t *driver = WantedMalloc(sizeof(*driver));
    struct vfs_driver_ctx_t *ctx = WantedMalloc(sizeof(*ctx));
    if (driver == NULL || ctx == NULL) {
        WantedFree(driver);
        WantedFree(ctx);
        errno = ENOMEM;
        return NULL;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->grants = grants;
    ctx->wakeFd = -1;
    size_t textCap = BLE_TEXT_HDR_MAX;
    if (hasPeerGrant(ctx) && BLE_TEXT_MAX > textCap)
        textCap = BLE_TEXT_MAX;
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if ((grants & BLE_GRANT_CENTRAL) && BLE_TEXT_CENTRAL_MAX > textCap)
        textCap = BLE_TEXT_CENTRAL_MAX;
#endif
    ctx->textCap = textCap;
    ctx->textPool = WantedMalloc(BLE_TEXT_SLOTS * ctx->textCap);
    /* cppcheck-suppress knownConditionTrueFalse ; fails only with scan/central
     */
    if (ctx->textPool == NULL || attachRoleBuffers(grants) < 0) {
        WantedFree(ctx->textPool);
        WantedFree(driver);
        WantedFree(ctx);
        errno = ENOMEM;
        return NULL;
    }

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
    driver->SetWake = _SetWake;
    driver->SetReady = _SetReady;
    driver->PollWatch = _PollWatch;
    driver->raisesReady = true;
    driver->Poll = _Poll;
    driver->SetFlags = _SetFlags;
    driver->ReadDir = _ReadDir;
    return driver;
}

static void releaseGattOwner(const struct vfs_driver_ctx_t *d) {
    PlatformMutexLock(core.lock);
    if (core.gattOwner == d) {
        core.gattOwner = NULL;
        core.gattOpenCount = 0;
        for (uint8_t i = 0; i < core.chrCount; i++) {
            ble_chr_rt_t *rt = &core.chrRt[i];
            if (rt->hasValue) {
                memset(rt->value, 0, core.chrs[i].maxLen);
                rt->valueLen = 0;
            }
            if (rt->hasTx)
                qClear(&rt->tx);
        }
        notifyWaitersLocked();
    }
    PlatformMutexUnlock(core.lock);
}

#ifdef CONFIG_WANTED_BLE_SCAN
static void releaseScanOwner(const struct vfs_driver_ctx_t *d) {
    PlatformMutexLock(core.lock);
    if (core.scanOwner != d) {
        PlatformMutexUnlock(core.lock);
        return;
    }
    bool running = core.scanRunning;
    bool hasStop = core.hasBacking && core.ops.scan_stop != NULL;
    int (*stopFn)(void *) = core.ops.scan_stop;
    void *ctx = core.opsCtx;
    core.scanRunning = false;
    core.scanWanted = false;
    core.scanOwner = NULL;
    core.scanOpenCount = 0;
    core.advHead = 0;
    core.advCount = 0;
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    if (running && hasStop)
        (void)stopFn(ctx);
}
#endif

#ifdef CONFIG_WANTED_BLE_CENTRAL
static void releaseCentralOwner(const struct vfs_driver_ctx_t *d) {
    ble_actions_t act;
    memset(&act, 0, sizeof(act));
    PlatformMutexLock(core.lock);
    if (core.central.owner != d) {
        PlatformMutexUnlock(core.lock);
        return;
    }
    bool active = core.central.state != BLE_CENTRAL_IDLE;
    bool hasDisc = core.hasBacking && core.ops.central_disconnect != NULL;
    int (*discFn)(void *) = core.ops.central_disconnect;
    void *ctx = core.opsCtx;
    core.central.owner = NULL;
    core.central.openCount = 0;
    if (active)
        centralEnterIdleLocked("local", &act);
    else
        notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    if (active && hasDisc)
        (void)discFn(ctx);
    execActions(&act);
}
#endif

static int _Destroy(struct vfs_driver_t *drv) {
    struct vfs_driver_ctx_t *ctx = drv->ctx;
    if (ctx != NULL) {
        bool hadGatt = false;
        bool hadScan = false;
        bool hadCentral = false;
        uint8_t l2capHeld = 0;
        for (int i = 0; i < BLE_MAX_FDS; i++) {
            if (ctx->fds[i].used && ctx->fds[i].ownsL2cap)
                l2capHeld |= (uint8_t)(1U << ctx->fds[i].chrIdx);
            if (ctx->fds[i].used && ctx->fds[i].ownsGatt)
                hadGatt = true;
            if (ctx->fds[i].used && ctx->fds[i].ownsScan)
                hadScan = true;
            if (ctx->fds[i].used && ctx->fds[i].ownsCentral)
                hadCentral = true;
            ctx->fds[i].used = false;
        }
        if (hadGatt)
            releaseGattOwner(ctx);
#ifdef CONFIG_WANTED_BLE_L2CAP
        for (uint8_t i = 0; i < 8; i++) {
            if (l2capHeld & (1U << i))
                releaseL2capOwner(ctx, i);
        }
#else
        (void)l2capHeld;
#endif
#ifdef CONFIG_WANTED_BLE_SCAN
        if (hadScan)
            releaseScanOwner(ctx);
#else
        (void)hadScan;
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
        if (hadCentral)
            releaseCentralOwner(ctx);
#else
        (void)hadCentral;
#endif
        if (ctx->ready != NULL && core.lock != NULL) {
            PlatformMutexLock(core.lock);
            waitDelLocked(ctx->ready);
            PlatformMutexUnlock(core.lock);
        }
        if (core.lock != NULL)
            detachRoleBuffers(ctx->grants);
        WantedFree(ctx->textPool);
    }
    WantedFree(ctx);
    WantedFree(drv);
    return 0;
}

static struct ble_fd_t *fdAt(vfs_driver_ctx_t d, int fd) {
    if (fd < 0 || fd >= BLE_MAX_FDS || !d->fds[fd].used)
        return NULL;
    return &d->fds[fd];
}

static char *textAt(vfs_driver_ctx_t d, int textSlot) {
    return d->textPool + ((size_t)textSlot * d->textCap);
}

static bool isTextNode(uint8_t node) {
    return node == BLE_NODE_STATE || node == BLE_NODE_PEER_STATE ||
           node == BLE_NODE_PEER_BONDS || node == BLE_NODE_CENTRAL_STATE ||
           node == BLE_NODE_CENTRAL_PROPS;
}

static bool isReadOnlyNode(uint8_t node) {
    return isTextNode(node) || node == BLE_NODE_SCAN_ADV ||
           node == BLE_NODE_CENTRAL_NOTIFY;
}

static bool isDirNode(uint8_t node) {
    return node == BLE_NODE_ROOT || node == BLE_NODE_PEER_DIR ||
           node == BLE_NODE_GATT_DIR || node == BLE_NODE_CENTRAL_DIR ||
           node == BLE_NODE_CENTRAL_GATT_DIR ||
           node == BLE_NODE_CENTRAL_SVC_DIR ||
           node == BLE_NODE_CENTRAL_CHR_DIR || node == BLE_NODE_L2CAP_DIR;
}

static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags) {
    uint8_t node = 0;
    uint8_t svcIdx = 0;
    uint8_t chrIdx = 0;
    int rc = resolve(d, path, &node, &svcIdx, &chrIdx);
    if (rc < 0)
        return rc;
    if (isReadOnlyNode(node) && VFS_O_IS_WRITE(flags))
        return -EACCES;

    int slot = -1;
    for (int i = 0; i < BLE_MAX_FDS && slot < 0; i++) {
        if (!d->fds[i].used)
            slot = i;
    }
    if (slot < 0)
        return -EMFILE;

    bool ownsGatt = node == BLE_NODE_GATT_CHR;
    if (ownsGatt) {
        PlatformMutexLock(core.lock);
        if (core.gattOwner != NULL && core.gattOwner != d) {
            PlatformMutexUnlock(core.lock);
            return -EBUSY;
        }
        core.gattOwner = d;
        core.gattOpenCount++;
        PlatformMutexUnlock(core.lock);
    }

    bool ownsL2cap = node == BLE_NODE_L2CAP_CHAN;
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (ownsL2cap) {
        PlatformMutexLock(core.lock);
        ble_l2cap_rt_t *rt = &core.l2cap[chrIdx];
        if ((rt->owner != NULL && rt->owner != d) || rt->sock != NULL) {
            PlatformMutexUnlock(core.lock);
            return -EBUSY;
        }
        rt->owner = d;
        rt->openCount++;
        PlatformMutexUnlock(core.lock);
    }
#endif

    bool ownsScan = node == BLE_NODE_SCAN_CTL || node == BLE_NODE_SCAN_ADV;
#ifdef CONFIG_WANTED_BLE_SCAN
    if (ownsScan) {
        PlatformMutexLock(core.lock);
        if (core.scanOwner != NULL && core.scanOwner != d) {
            PlatformMutexUnlock(core.lock);
            return -EBUSY;
        }
        if (core.advRing == NULL) {
            PlatformMutexUnlock(core.lock);
            return -ENOMEM;
        }
        core.scanOwner = d;
        core.scanOpenCount++;
        PlatformMutexUnlock(core.lock);
    }
#endif

    bool ownsCentral =
        node >= BLE_NODE_CENTRAL_DIR && node <= BLE_NODE_CENTRAL_NOTIFY;
    uint32_t connGen = 0;
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (ownsCentral) {
        PlatformMutexLock(core.lock);
        if (core.central.owner != NULL && core.central.owner != d) {
            PlatformMutexUnlock(core.lock);
            return -EBUSY;
        }
        if (node >= BLE_NODE_CENTRAL_GATT_DIR &&
            node <= BLE_NODE_CENTRAL_NOTIFY) {
            bool stale = core.central.state != BLE_CENTRAL_READY;
            if (node == BLE_NODE_CENTRAL_SVC_DIR &&
                svcIdx >= core.central.svcCount)
                stale = true;
            if (node >= BLE_NODE_CENTRAL_CHR_DIR &&
                chrIdx >= core.central.chrCount)
                stale = true;
            if (stale) {
                PlatformMutexUnlock(core.lock);
                return -ENOTCONN;
            }
        }
        if (node == BLE_NODE_CENTRAL_VALUE) {
            uint8_t props = core.central.chrs[chrIdx].props;
            if (VFS_O_IS_WRITE(flags) && !(props & BLE_CENTRAL_PROP_WRITE)) {
                PlatformMutexUnlock(core.lock);
                return -EACCES;
            }
            if ((flags & 3) == VFS_O_RDONLY &&
                !(props & BLE_CENTRAL_PROP_READ)) {
                PlatformMutexUnlock(core.lock);
                return -EACCES;
            }
        }
        if (node == BLE_NODE_CENTRAL_NOTIFY) {
            ble_cchr_t *c = &core.central.chrs[chrIdx];
            if (c->notifyOpen) {
                PlatformMutexUnlock(core.lock);
                return -EBUSY;
            }
            if (c->cccdHandle == 0) {
                PlatformMutexUnlock(core.lock);
                return -EIO;
            }
            c->notifyRx = notifyQTakeLocked();
            if (c->notifyRx == NULL) {
                PlatformMutexUnlock(core.lock);
                return -EMFILE;
            }
            c->notifyOpen = true;
            uint16_t cccdHandle = c->cccdHandle;
            ble_sub_mode_t mode = (c->props & BLE_CENTRAL_PROP_INDICATE)
                                      ? BLE_SUB_INDICATE
                                      : BLE_SUB_NOTIFY;
            connGen = core.central.connGen;
            core.central.owner = d;
            core.central.openCount++;
            PlatformMutexUnlock(core.lock);

            int subRc = centralRunAtt(d, connGen, BLE_ATT_OP_SUB, cccdHandle,
                                      NULL, 0, mode, NULL, 0, NULL, false);
            if (subRc < 0) {
                PlatformMutexLock(core.lock);
                if (chrIdx < core.central.chrCount &&
                    core.central.connGen == connGen) {
                    ble_cchr_t *fc = &core.central.chrs[chrIdx];
                    fc->notifyOpen = false;
                    notifyQGiveLocked(fc->notifyRx);
                    fc->notifyRx = NULL;
                }
                bool dropOwner = false;
                if (core.central.owner == d && core.central.openCount > 0) {
                    core.central.openCount--;
                    dropOwner = core.central.openCount == 0;
                }
                PlatformMutexUnlock(core.lock);
                if (dropOwner)
                    releaseCentralOwner(d);
                return subRc;
            }
        } else {
            connGen = core.central.connGen;
            core.central.owner = d;
            core.central.openCount++;
            PlatformMutexUnlock(core.lock);
        }
    }
#endif

    int textSlot = -1;
    size_t textLen = 0;
    if (isTextNode(node)) {
        for (int i = 0; i < BLE_TEXT_SLOTS && textSlot < 0; i++) {
            if (!d->textUsed[i])
                textSlot = i;
        }
        if (textSlot < 0) {
            if (ownsGatt) {
                PlatformMutexLock(core.lock);
                if (core.gattOwner == d && core.gattOpenCount > 0) {
                    core.gattOpenCount--;
                    if (core.gattOpenCount == 0)
                        core.gattOwner = NULL;
                }
                PlatformMutexUnlock(core.lock);
            }
#ifdef CONFIG_WANTED_BLE_CENTRAL
            if (ownsCentral) {
                bool dropOwner = false;
                PlatformMutexLock(core.lock);
                if (core.central.owner == d && core.central.openCount > 0) {
                    core.central.openCount--;
                    dropOwner = core.central.openCount == 0;
                }
                PlatformMutexUnlock(core.lock);
                if (dropOwner)
                    releaseCentralOwner(d);
            }
#endif
            return -EMFILE;
        }
        d->textUsed[textSlot] = true;
        char *text = textAt(d, textSlot);
        if (node == BLE_NODE_STATE)
            textLen = renderBleState(text, d->textCap);
        else if (node == BLE_NODE_PEER_STATE)
            textLen = renderPeerState(text, d->textCap);
        else if (node == BLE_NODE_PEER_BONDS)
            textLen = renderPeerBonds(text, d->textCap);
#ifdef CONFIG_WANTED_BLE_CENTRAL
        else if (node == BLE_NODE_CENTRAL_STATE)
            textLen = renderCentralState(text, d->textCap);
        else
            textLen = renderCentralProps(chrIdx, text, d->textCap);
#endif
    }

    struct ble_fd_t *f = &d->fds[slot];
    memset(f, 0, sizeof(*f));
    f->used = true;
    f->node = node;
    f->svcIdx = svcIdx;
    f->chrIdx = chrIdx;
    f->nonblock = (flags & VFS_O_NONBLOCK) != 0;
    f->ownsGatt = ownsGatt;
    f->ownsScan = ownsScan;
    f->ownsCentral = ownsCentral;
    f->ownsL2cap = ownsL2cap;
    f->connGen = connGen;
    f->textSlot = textSlot;
    f->textLen = textLen;
    return slot;
}

static int _Close(vfs_driver_ctx_t d, int fd) {
    struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    bool releaseGatt = false;
    bool releaseScan = false;
    bool releaseCentral = false;
    bool releaseL2cap = false;
    uint8_t l2capIdx = f->chrIdx;
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (f->ownsL2cap) {
        PlatformMutexLock(core.lock);
        if (l2capIdx < core.l2capCount && core.l2cap[l2capIdx].owner == d &&
            core.l2cap[l2capIdx].openCount > 0) {
            core.l2cap[l2capIdx].openCount--;
            releaseL2cap = core.l2cap[l2capIdx].openCount == 0;
        }
        PlatformMutexUnlock(core.lock);
    }
#endif
    if (f->ownsGatt) {
        PlatformMutexLock(core.lock);
        if (core.gattOwner == d && core.gattOpenCount > 0) {
            core.gattOpenCount--;
            releaseGatt = core.gattOpenCount == 0;
        }
        PlatformMutexUnlock(core.lock);
    }
#ifdef CONFIG_WANTED_BLE_SCAN
    if (f->ownsScan) {
        PlatformMutexLock(core.lock);
        if (core.scanOwner == d && core.scanOpenCount > 0) {
            core.scanOpenCount--;
            releaseScan = core.scanOpenCount == 0;
        }
        PlatformMutexUnlock(core.lock);
    }
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    uint16_t unsubHandle = 0;
    if (f->node == BLE_NODE_CENTRAL_NOTIFY) {
        PlatformMutexLock(core.lock);
        if (core.central.state == BLE_CENTRAL_READY &&
            f->connGen == core.central.connGen &&
            f->chrIdx < core.central.chrCount) {
            ble_cchr_t *c = &core.central.chrs[f->chrIdx];
            if (c->notifyOpen) {
                c->notifyOpen = false;
                notifyQGiveLocked(c->notifyRx);
                c->notifyRx = NULL;
                unsubHandle = c->cccdHandle;
            }
        }
        PlatformMutexUnlock(core.lock);
        /* Tracked like any request, so the next one waits for its answer. */
        if (unsubHandle != 0)
            (void)centralRunAtt(d, f->connGen, BLE_ATT_OP_SUB, unsubHandle,
                                NULL, 0, BLE_SUB_NONE, NULL, 0, NULL, true);
    }
    if (f->ownsCentral) {
        PlatformMutexLock(core.lock);
        if (core.central.owner == d && core.central.openCount > 0) {
            core.central.openCount--;
            releaseCentral = core.central.openCount == 0;
        }
        PlatformMutexUnlock(core.lock);
    }
#endif
    if (f->textSlot >= 0)
        d->textUsed[f->textSlot] = false;
    memset(f, 0, sizeof(*f));
    if (releaseGatt)
        releaseGattOwner(d);
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (releaseL2cap)
        releaseL2capOwner(d, l2capIdx);
#else
    (void)releaseL2cap;
    (void)l2capIdx;
#endif
#ifdef CONFIG_WANTED_BLE_SCAN
    if (releaseScan)
        releaseScanOwner(d);
#else
    (void)releaseScan;
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (releaseCentral)
        releaseCentralOwner(d);
#else
    (void)releaseCentral;
#endif
    return 0;
}

static int _Stat(vfs_driver_ctx_t d, int fd, vfs_stat_t *s) {
    const struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    memset(s, 0, sizeof(*s));
    s->dev = *(const uint32_t *)(id);
    s->filetype = isDirNode(f->node) ? VFS_FILETYPE_DIRECTORY
                                     : VFS_FILETYPE_CHARACTER_DEVICE;
    return 0;
}

static int _Read(vfs_driver_ctx_t d, int fd, void *buf, size_t nbyte) {
    struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    if (isDirNode(f->node))
        return -EISDIR;
    if (f->node == BLE_NODE_PEER_CTL || f->node == BLE_NODE_SCAN_CTL ||
        f->node == BLE_NODE_CENTRAL_CTL || f->node == BLE_NODE_CENTRAL_CMD)
        return -EPERM;
#ifdef CONFIG_WANTED_BLE_SCAN
    if (f->node == BLE_NODE_SCAN_ADV)
        return readScanAdv(d, f, buf, nbyte);
#endif
    if (f->node == BLE_NODE_GATT_CHR)
        return readGattChr(d, f, buf, nbyte);
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (f->node == BLE_NODE_L2CAP_CHAN)
        return readL2cap(d, f, buf, nbyte);
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (f->node == BLE_NODE_CENTRAL_PROPS) {
        PlatformMutexLock(core.lock);
        bool dead = core.central.state != BLE_CENTRAL_READY ||
                    f->connGen != core.central.connGen;
        PlatformMutexUnlock(core.lock);
        if (dead)
            return -ENOTCONN;
    }
    if (f->node == BLE_NODE_CENTRAL_VALUE)
        return readCentralValue(d, f, buf, nbyte);
    if (f->node == BLE_NODE_CENTRAL_NOTIFY)
        return readCentralNotify(d, f, buf, nbyte);
#endif

    if (f->offset >= f->textLen)
        return 0;
    size_t n = f->textLen - f->offset;
    if (n > nbyte)
        n = nbyte;
    if (n > 0)
        memcpy(buf, textAt(d, f->textSlot) + f->offset, n);
    f->offset += n;
    return (int)n;
}

static int _Write(vfs_driver_ctx_t d, int fd, const void *buf, size_t nbyte) {
    const struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    if (isDirNode(f->node))
        return -EISDIR;
    if (isReadOnlyNode(f->node))
        return -EACCES;
    if (f->node == BLE_NODE_PEER_CTL)
        return writePeerCtl(buf, nbyte);
#ifdef CONFIG_WANTED_BLE_SCAN
    if (f->node == BLE_NODE_SCAN_CTL)
        return writeScanCtl(buf, nbyte);
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (f->node == BLE_NODE_CENTRAL_CTL)
        return writeCentralCtl(d, f, buf, nbyte);
    if (f->node == BLE_NODE_CENTRAL_VALUE)
        return writeCentralValue(d, f, buf, nbyte);
    if (f->node == BLE_NODE_CENTRAL_CMD)
        return writeCentralCmd(d, f, buf, nbyte);
#endif
    if (f->node == BLE_NODE_GATT_CHR)
        return writeGattChr(d, f, buf, nbyte);
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (f->node == BLE_NODE_L2CAP_CHAN)
        return writeL2cap(d, f, buf, nbyte);
#endif
    return -EACCES;
}

static void _SetWake(vfs_driver_ctx_t d, int fd) { d->wakeFd = fd; }

static void _SetReady(vfs_driver_ctx_t d, struct plat_ready_t *ready) {
    d->ready = ready;
}

static void _PollWatch(vfs_driver_ctx_t d, int fd, struct plat_ready_t *ready,
                       bool arm) {
    const struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL || ready == NULL ||
        (f->node != BLE_NODE_GATT_CHR && f->node != BLE_NODE_SCAN_ADV &&
         f->node != BLE_NODE_L2CAP_CHAN && f->node != BLE_NODE_CENTRAL_NOTIFY &&
         f->node != BLE_NODE_CENTRAL_CMD))
        return;
    PlatformMutexLock(core.lock);
    if (arm)
        waitAddLocked(ready);
    else
        waitDelLocked(ready);
    PlatformMutexUnlock(core.lock);
}

static int _Poll(vfs_driver_ctx_t d, int fd, uint32_t *avail) {
    const struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    *avail = 0;
#ifdef CONFIG_WANTED_BLE_SCAN
    if (f->node == BLE_NODE_SCAN_ADV) {
        int mask = 0;
        PlatformMutexLock(core.lock);
        if (core.advCount > 0 && core.advRing != NULL) {
            const ble_adv_entry_t *e = &core.advRing[core.advHead];
            char hdr[96];
            size_t hdrLen = advFormatHdr(e, hdr, sizeof(hdr));
            *avail = (uint32_t)(hdrLen + ((size_t)e->len * 2U) + 1U);
            mask |= VFS_POLL_IN;
        }
        PlatformMutexUnlock(core.lock);
        return mask;
    }
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (f->node >= BLE_NODE_CENTRAL_GATT_DIR &&
        f->node <= BLE_NODE_CENTRAL_NOTIFY) {
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            f->connGen != core.central.connGen) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        int mask = 0;
        if (f->node == BLE_NODE_CENTRAL_NOTIFY) {
            const ble_cchr_t *c = &core.central.chrs[f->chrIdx];
            if (c->notifyRx != NULL && c->notifyRx->count > 0) {
                *avail = c->notifyRx->lens[c->notifyRx->headItem];
                mask |= VFS_POLL_IN;
            }
        } else if (f->node == BLE_NODE_CENTRAL_CMD) {
            mask = VFS_POLL_OUT;
        } else if (f->node == BLE_NODE_CENTRAL_VALUE) {
            uint8_t props = core.central.chrs[f->chrIdx].props;
            if (props & BLE_CENTRAL_PROP_READ)
                mask |= VFS_POLL_IN;
            if (props & BLE_CENTRAL_PROP_WRITE)
                mask |= VFS_POLL_OUT;
        } else {
            mask = VFS_POLL_IN | VFS_POLL_OUT;
        }
        PlatformMutexUnlock(core.lock);
        return mask;
    }
#endif
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (f->node == BLE_NODE_L2CAP_CHAN) {
        int mask = 0;
        PlatformMutexLock(core.lock);
        const ble_l2cap_rt_t *rt = &core.l2cap[f->chrIdx];
        if (rt->rx.count > 0) {
            *avail = rt->rx.lens[rt->rx.headItem];
            mask |= VFS_POLL_IN;
        }
        if (rt->open && core.controllerReady && core.connected)
            mask |= VFS_POLL_OUT;
        PlatformMutexUnlock(core.lock);
        return mask;
    }
#endif
    if (f->node != BLE_NODE_GATT_CHR)
        return VFS_POLL_IN | VFS_POLL_OUT;

    int mask = 0;
    PlatformMutexLock(core.lock);
    const ble_gatt_chr_t *chr = &core.chrs[f->chrIdx];
    const ble_chr_rt_t *rt = &core.chrRt[f->chrIdx];
    if (rt->hasRx && rt->rx.count > 0) {
        *avail = rt->rx.lens[rt->rx.headItem];
        mask |= VFS_POLL_IN;
    }
    if ((chr->props & BLE_CHR_READ) && chr->readMode == BLE_READ_VALUE) {
        mask |= VFS_POLL_OUT;
    } else if (rt->hasTx) {
        if (rt->tx.usedBytes < rt->tx.byteCap && rt->tx.count < rt->tx.itemCap)
            mask |= VFS_POLL_OUT;
    } else if ((chr->props & (BLE_CHR_NOTIFY | BLE_CHR_INDICATE)) &&
               core.controllerReady && core.connected && secMetLocked(chr) &&
               subMetLocked(chr, rt)) {
        bool useInd = (chr->props & BLE_CHR_INDICATE) && rt->subIndicate;
        if (!useInd || !core.indPending)
            mask |= VFS_POLL_OUT;
    }
    PlatformMutexUnlock(core.lock);
    return mask;
}

static int _SetFlags(vfs_driver_ctx_t d, int fd, vfs_oflags_t flags) {
    struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;
    f->nonblock = (flags & VFS_O_NONBLOCK) != 0;
    return 0;
}

static int _ReadDir(vfs_driver_ctx_t d, int fd, void *buf, size_t bufLen,
                    uint64_t *cookie, size_t *bufUsed) {
    const struct ble_fd_t *f = fdAt(d, fd);
    if (f == NULL)
        return -EBADF;

    if (f->node == BLE_NODE_ROOT) {
        vfs_dir_entry_t entries[7];
        size_t count = 0;
        entries[count].name = "state";
        entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        if (d->grants & BLE_GRANT_SCAN) {
            entries[count].name = "ctl";
            entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
            entries[count].name = "adv";
            entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        }
        if (hasPeerGrant(d)) {
            entries[count].name = "peer";
            entries[count++].type = VFS_FILETYPE_DIRECTORY;
        }
        if (d->grants & BLE_GRANT_GATT) {
            entries[count].name = "gatt";
            entries[count++].type = VFS_FILETYPE_DIRECTORY;
        }
        if (d->grants & BLE_GRANT_CENTRAL) {
            entries[count].name = "central";
            entries[count++].type = VFS_FILETYPE_DIRECTORY;
        }
        if (d->grants & BLE_GRANT_L2CAP) {
            entries[count].name = "l2cap";
            entries[count++].type = VFS_FILETYPE_DIRECTORY;
        }
        return VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
    }
    if (f->node == BLE_NODE_PEER_DIR) {
        static const vfs_dir_entry_t entries[] = {
            {"state", VFS_FILETYPE_CHARACTER_DEVICE},
            {"ctl", VFS_FILETYPE_CHARACTER_DEVICE},
            {"bonds", VFS_FILETYPE_CHARACTER_DEVICE},
        };
        return VfsFlatDirReadDir(entries, 3, buf, bufLen, cookie, bufUsed);
    }
    if (f->node == BLE_NODE_GATT_DIR) {
        vfs_dir_entry_t entries[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
        PlatformMutexLock(core.lock);
        uint8_t count = core.chrCount;
        for (uint8_t i = 0; i < count; i++) {
            entries[i].name = core.chrs[i].name;
            entries[i].type = VFS_FILETYPE_CHARACTER_DEVICE;
        }
        int rc =
            VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
        PlatformMutexUnlock(core.lock);
        return rc;
    }
#ifdef CONFIG_WANTED_BLE_L2CAP
    if (f->node == BLE_NODE_L2CAP_DIR) {
        vfs_dir_entry_t entries[CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS];
        PlatformMutexLock(core.lock);
        uint8_t count = core.l2capCount;
        for (uint8_t i = 0; i < count; i++) {
            entries[i].name = core.l2cap[i].name;
            entries[i].type = VFS_FILETYPE_CHARACTER_DEVICE;
        }
        int rc =
            VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
        PlatformMutexUnlock(core.lock);
        return rc;
    }
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    if (f->node == BLE_NODE_CENTRAL_DIR) {
        vfs_dir_entry_t entries[3];
        size_t count = 0;
        entries[count].name = "ctl";
        entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        entries[count].name = "state";
        entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        PlatformMutexLock(core.lock);
        if (core.central.state == BLE_CENTRAL_READY) {
            entries[count].name = "gatt";
            entries[count++].type = VFS_FILETYPE_DIRECTORY;
        }
        PlatformMutexUnlock(core.lock);
        return VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
    }
    if (f->node == BLE_NODE_CENTRAL_GATT_DIR) {
        vfs_dir_entry_t entries[BLE_CENTRAL_MAX_SVCS];
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            f->connGen != core.central.connGen) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        size_t count = core.central.svcCount;
        for (size_t i = 0; i < count; i++) {
            entries[i].name = core.central.svcs[i].dirName;
            entries[i].type = VFS_FILETYPE_DIRECTORY;
        }
        int rc =
            VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
        PlatformMutexUnlock(core.lock);
        return rc;
    }
    if (f->node == BLE_NODE_CENTRAL_SVC_DIR) {
        vfs_dir_entry_t entries[BLE_CENTRAL_MAX_CHRS];
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            f->connGen != core.central.connGen) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        size_t count = 0;
        for (size_t i = 0; i < core.central.chrCount; i++) {
            if (core.central.chrs[i].svcIdx == f->svcIdx) {
                entries[count].name = core.central.chrs[i].dirName;
                entries[count++].type = VFS_FILETYPE_DIRECTORY;
            }
        }
        int rc =
            VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
        PlatformMutexUnlock(core.lock);
        return rc;
    }
    if (f->node == BLE_NODE_CENTRAL_CHR_DIR) {
        vfs_dir_entry_t entries[4];
        size_t count = 0;
        PlatformMutexLock(core.lock);
        if (core.central.state != BLE_CENTRAL_READY ||
            f->connGen != core.central.connGen ||
            f->chrIdx >= core.central.chrCount) {
            PlatformMutexUnlock(core.lock);
            return -ENOTCONN;
        }
        uint8_t props = core.central.chrs[f->chrIdx].props;
        entries[count].name = "props";
        entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        if (props & (BLE_CENTRAL_PROP_READ | BLE_CENTRAL_PROP_WRITE)) {
            entries[count].name = "value";
            entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        }
        if (props & BLE_CENTRAL_PROP_WRITE_NR) {
            entries[count].name = "cmd";
            entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        }
        if (props & (BLE_CENTRAL_PROP_NOTIFY | BLE_CENTRAL_PROP_INDICATE)) {
            entries[count].name = "notify";
            entries[count++].type = VFS_FILETYPE_CHARACTER_DEVICE;
        }
        PlatformMutexUnlock(core.lock);
        return VfsFlatDirReadDir(entries, count, buf, bufLen, cookie, bufUsed);
    }
#endif
    return -ENOTDIR;
}
