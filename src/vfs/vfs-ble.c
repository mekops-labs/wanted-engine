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

#define BLE_ADV_SLOT_MAX BLE_ADV_LEGACY_MAX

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

static struct {
    platform_mutex_t *lock;
    ble_backing_ops_t ops;
    void *opsCtx;
    bool hasBacking;

    bool controllerReady;
    uint8_t advSets;
    bool extScan;
    uint32_t advDropped;

    bool tableValid;
    ble_gatt_table_t table;
    ble_gatt_svc_t svcs[CONFIG_WANTED_BLE_GATT_MAX_SVCS];
    ble_gatt_chr_t chrs[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
    char chrNames[CONFIG_WANTED_BLE_GATT_MAX_CHRS][BLE_NAME_MAX + 1];
    char namePrefix[BLE_PREFIX_MAX + 1];
    uint8_t svcCount;
    uint8_t chrCount;
    ble_chr_rt_t chrRt[CONFIG_WANTED_BLE_GATT_MAX_CHRS];

    const struct vfs_driver_ctx_t *gattOwner;
    size_t gattOpenCount;

    bool connected;
    bool encrypted;
    bool bondedLink;
    uint8_t peerAddr[BLE_ADDR_LEN];
    uint16_t mtu;

    bool advRunning;
    bool advWithName;
    bool advFilterAccept;

    bool windowOpen;
    uint64_t windowDeadlineMs;
    bool connNeedsPair;
    uint64_t connPairDeadlineMs;
    bool pairWaiting;
    uint32_t pairCode;
    uint64_t pairDeadlineMs;

    ble_bond_t bonds[CONFIG_WANTED_BLE_MAX_BONDS];
    size_t bondCount;

    bool indPending;
    uint16_t indChr;
    ble_ind_wait_t *indWait; /* NULL once its writer has left */
    uint64_t indDeadlineMs;

#ifdef CONFIG_WANTED_BLE_SCAN
    const struct vfs_driver_ctx_t *scanOwner;
    size_t scanOpenCount;
    bool scanRunning;
    ble_adv_entry_t *advRing;
    uint8_t *advData;
    size_t advHead;
    size_t advCount;
#endif

    plat_ready_t *waiters[CONFIG_WANTED_MAX_WAPPS];
    size_t waiterCount;
} core;

static volatile int peerStateSnap = BLE_PEER_OFF;
static volatile int peerWindowSnap = 0;

struct ble_fd_t {
    bool used;
    uint8_t node;
    uint8_t chrIdx;
    bool nonblock;
    bool ownsGatt;
    bool ownsScan;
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

static int qInit(ble_byte_queue_t *q, size_t byteCap) {
    size_t itemCap = byteCap / BLE_QUEUE_MIN_ITEM;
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
    bool wantAdv = core.controllerReady && core.tableValid && !core.connected &&
                   (core.bondCount > 0 || core.windowOpen);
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
    if (act->disconnect && core.ops.disconnect != NULL)
        (void)core.ops.disconnect(core.opsCtx);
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
#ifdef CONFIG_WANTED_BLE_SCAN
        WantedFree(core.advRing);
        WantedFree(core.advData);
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
        for (uint8_t i = 0; i < core.chrCount; i++) {
            core.chrRt[i].subNotify = false;
            core.chrRt[i].subIndicate = false;
        }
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
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnConnected(const uint8_t peerAddr[BLE_ADDR_LEN]) {
    if (core.lock == NULL || peerAddr == NULL)
        return;
    PlatformMutexLock(core.lock);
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
    finishIndicationLocked(-ENOTCONN);
    reconcileAdvLocked(&act);
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    execActions(&act);
}

void BleOnEncrypted(bool bonded, const uint8_t idAddr[BLE_ADDR_LEN]) {
    if (core.lock == NULL || idAddr == NULL)
        return;
    PlatformMutexLock(core.lock);
    if (core.connected) {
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
        } else if (len == 5 && strncmp(p, "l2cap", 5) == 0) {
            flag = BLE_GRANT_L2CAP;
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

static int resolve(const struct vfs_driver_ctx_t *d, const char *path,
                   uint8_t *node, uint8_t *chrIdx) {
    const char *p = path != NULL ? path : "";
    while (*p == '/')
        p++;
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
    char roles[32];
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
        core.windowOpen = true;
        core.windowDeadlineMs =
            nowMs() + (uint64_t)BLE_WINDOW_DEFAULT_S * BLE_MS_PER_S;
        reconcileAdvLocked(&act);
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
        core.windowOpen = true;
        core.windowDeadlineMs = nowMs() + (uint64_t)secs * BLE_MS_PER_S;
        reconcileAdvLocked(&act);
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
    const char *atype = e->addrType == BLE_ADDR_RANDOM ? "random" : "public";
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
    ctx->textCap = hasPeerGrant(ctx) ? BLE_TEXT_MAX : BLE_TEXT_HDR_MAX;
    ctx->textPool = WantedMalloc(BLE_TEXT_SLOTS * ctx->textCap);
    if (ctx->textPool == NULL) {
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
    core.scanOwner = NULL;
    core.scanOpenCount = 0;
    core.advHead = 0;
    core.advCount = 0;
    WantedFree(core.advRing);
    WantedFree(core.advData);
    core.advRing = NULL;
    core.advData = NULL;
    notifyWaitersLocked();
    PlatformMutexUnlock(core.lock);
    if (running && hasStop)
        (void)stopFn(ctx);
}
#endif

static int _Destroy(struct vfs_driver_t *drv) {
    struct vfs_driver_ctx_t *ctx = drv->ctx;
    if (ctx != NULL) {
        bool hadGatt = false;
        bool hadScan = false;
        for (int i = 0; i < BLE_MAX_FDS; i++) {
            if (ctx->fds[i].used && ctx->fds[i].ownsGatt)
                hadGatt = true;
            if (ctx->fds[i].used && ctx->fds[i].ownsScan)
                hadScan = true;
            ctx->fds[i].used = false;
        }
        if (hadGatt)
            releaseGattOwner(ctx);
#ifdef CONFIG_WANTED_BLE_SCAN
        if (hadScan)
            releaseScanOwner(ctx);
#else
        (void)hadScan;
#endif
        if (ctx->ready != NULL && core.lock != NULL) {
            PlatformMutexLock(core.lock);
            waitDelLocked(ctx->ready);
            PlatformMutexUnlock(core.lock);
        }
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
           node == BLE_NODE_PEER_BONDS;
}

static bool isReadOnlyNode(uint8_t node) {
    return isTextNode(node) || node == BLE_NODE_SCAN_ADV;
}

static bool isDirNode(uint8_t node) {
    return node == BLE_NODE_ROOT || node == BLE_NODE_PEER_DIR ||
           node == BLE_NODE_GATT_DIR;
}

static int _Open(vfs_driver_ctx_t d, const char *path, vfs_oflags_t flags) {
    uint8_t node = 0;
    uint8_t chrIdx = 0;
    int rc = resolve(d, path, &node, &chrIdx);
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

    bool ownsScan = node == BLE_NODE_SCAN_CTL || node == BLE_NODE_SCAN_ADV;
#ifdef CONFIG_WANTED_BLE_SCAN
    if (ownsScan) {
        PlatformMutexLock(core.lock);
        if (core.scanOwner != NULL && core.scanOwner != d) {
            PlatformMutexUnlock(core.lock);
            return -EBUSY;
        }
        if (core.scanOpenCount == 0 && core.advRing == NULL) {
            core.advRing = WantedMalloc(CONFIG_WANTED_BLE_ADV_QUEUE *
                                        sizeof(*core.advRing));
            core.advData =
                WantedMalloc(CONFIG_WANTED_BLE_ADV_QUEUE * BLE_ADV_SLOT_MAX);
            if (core.advRing == NULL || core.advData == NULL) {
                WantedFree(core.advRing);
                WantedFree(core.advData);
                core.advRing = NULL;
                core.advData = NULL;
                PlatformMutexUnlock(core.lock);
                return -ENOMEM;
            }
            core.advHead = 0;
            core.advCount = 0;
        }
        core.scanOwner = d;
        core.scanOpenCount++;
        PlatformMutexUnlock(core.lock);
    }
#endif

    int textSlot = -1;
    size_t textLen = 0;
    if (isTextNode(node)) {
        for (int i = 0; i < BLE_TEXT_SLOTS && textSlot < 0; i++) {
            if (!d->textUsed[i])
                textSlot = i;
        }
        if (textSlot < 0)
            return -EMFILE;
        d->textUsed[textSlot] = true;
        char *text = textAt(d, textSlot);
        if (node == BLE_NODE_STATE)
            textLen = renderBleState(text, d->textCap);
        else if (node == BLE_NODE_PEER_STATE)
            textLen = renderPeerState(text, d->textCap);
        else
            textLen = renderPeerBonds(text, d->textCap);
    }

    struct ble_fd_t *f = &d->fds[slot];
    memset(f, 0, sizeof(*f));
    f->used = true;
    f->node = node;
    f->chrIdx = chrIdx;
    f->nonblock = (flags & VFS_O_NONBLOCK) != 0;
    f->ownsGatt = ownsGatt;
    f->ownsScan = ownsScan;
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
    if (f->textSlot >= 0)
        d->textUsed[f->textSlot] = false;
    memset(f, 0, sizeof(*f));
    if (releaseGatt)
        releaseGattOwner(d);
#ifdef CONFIG_WANTED_BLE_SCAN
    if (releaseScan)
        releaseScanOwner(d);
#else
    (void)releaseScan;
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
    if (f->node == BLE_NODE_PEER_CTL || f->node == BLE_NODE_SCAN_CTL)
        return -EPERM;
#ifdef CONFIG_WANTED_BLE_SCAN
    if (f->node == BLE_NODE_SCAN_ADV)
        return readScanAdv(d, f, buf, nbyte);
#endif
    if (f->node == BLE_NODE_GATT_CHR)
        return readGattChr(d, f, buf, nbyte);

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
    if (f->node == BLE_NODE_GATT_CHR)
        return writeGattChr(d, f, buf, nbyte);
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
        (f->node != BLE_NODE_GATT_CHR && f->node != BLE_NODE_SCAN_ADV))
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
        vfs_dir_entry_t entries[6];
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
    return -ENOTDIR;
}
