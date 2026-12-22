/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <dummy-fs.h>
#include <platform.h>
#include <vfs-ble.h>
#include <vfs-devfs.h>
#include <vfs-drivers.h>
#include <vfs-netfs.h>
#include <vfs-procfs.h>
#include <vfs.h>
#include <vfs/vfs-internal.h>
#include <wanted-autoconf.h>
#include <wanted-vfs-api.h>

#define SEC_NS 1000000000ULL
#define MS_NS 1000000ULL

static const uint8_t PEER_A[BLE_ADDR_LEN] = {0xAA, 0xBB, 0xCC,
                                             0xDD, 0xEE, 0x01};
static const uint8_t PEER_B[BLE_ADDR_LEN] = {0xAA, 0xBB, 0xCC,
                                             0xDD, 0xEE, 0x02};
static const uint8_t PEER_C[BLE_ADDR_LEN] = {0xAA, 0xBB, 0xCC,
                                             0xDD, 0xEE, 0x03};
static const uint8_t PEER_D[BLE_ADDR_LEN] = {0xAA, 0xBB, 0xCC,
                                             0xDD, 0xEE, 0x04};

static const wanted_ble_uuid_t UUID_SVC_PRIMARY = {
    true,
    0,
    {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0x12, 0x34, 0x56, 0x78,
     0x9A, 0xBC, 0x00, 0x01}};
static const wanted_ble_uuid_t UUID_CHR_RX = {false, 0xFFF1, {0}};
static const wanted_ble_uuid_t UUID_CHR_TX = {false, 0xFFF2, {0}};
static const wanted_ble_uuid_t UUID_CHR_IND = {false, 0xFFF3, {0}};
static const wanted_ble_uuid_t UUID_CHR_VAL = {false, 0xFFF4, {0}};
static const wanted_ble_uuid_t UUID_CHR_QUE = {false, 0xFFF5, {0}};
static const wanted_ble_uuid_t UUID_CHR_RW = {false, 0xFFF6, {0}};
static const wanted_ble_uuid_t UUID_CHR_BOTH = {false, 0xFFF7, {0}};
static const wanted_ble_uuid_t UUID_CHR_ENC = {false, 0xFFF8, {0}};

typedef struct fake_ble_t {
    int initCalls;
    int gattRegCalls;
    int advStartCalls;
    int advStopCalls;
    int disconnectCalls;
    int notifyCalls;
    int indicateCalls;
    int pairReplyCalls;
    int bondDeleteCalls;
    int bondDeleteAllCalls;

    ble_adv_cfg_t lastAdv;
    bool lastPairConfirm;
    uint8_t lastDeletedAddr[BLE_ADDR_LEN];

    uint16_t lastChrIdx;
    uint8_t lastSent[BLE_GATT_MAX_LEN];
    size_t lastSentLen;

    int notifyRc;
    int indicateRc;
    void (*indicateHook)(void);

    int scanStartCalls;
    int scanStopCalls;
    bool lastScanActive;
    ble_addr_filter_t lastScanFilter;
    int scanStartRc;
    int scanStopRc;

    int centralConnectCalls;
    int centralDisconnectCalls;
    int gattcDiscCalls;
    int gattcReadCalls;
    int gattcWriteCalls;
    int gattcWriteCmdCalls;
    int gattcSubCalls;
    int centralPairCalls;
    int centralPairReplyCalls;
    int centralPasskeyCalls;
    int centralPairCancelCalls;
    uint8_t lastCentralAddr[BLE_ADDR_LEN];
    ble_addr_type_t lastCentralAddrType;
    uint32_t lastCentralTimeoutMs;
    uint16_t lastCentralHandle;
    ble_sub_mode_t lastSubMode;
    uint8_t lastCentralWData[BLE_GATT_MAX_LEN];
    size_t lastCentralWLen;
    bool lastCentralPairConfirm;
    uint32_t lastCentralPasskey;
    int centralConnectRc;
    int gattcDiscRc;
    int gattcReadRc;
    int gattcWriteRc;
    int gattcWriteCmdRc;
    int gattcSubRc;
    int centralPairRc;
    bool autoSubOk;
    bool holdSubNone; /* leave an unsubscribe unanswered */
    void (*centralConnectHook)(void);
    void (*gattcDiscHook)(void);
    void (*gattcReadHook)(void);
    void (*gattcWriteHook)(void);

    int l2capListenCalls;
    uint8_t lastListenChan;
    uint16_t lastListenPsm;
    uint16_t lastListenMtu;
    ble_sec_t lastListenSec;
    int l2capSendCalls;
    uint8_t lastL2capChan;
    uint8_t lastL2capData[BLE_GATT_MAX_LEN];
    size_t lastL2capLen;
    int l2capSendRc;
    int l2capDiscCalls;
    uint8_t lastDiscChan;
    int l2capRxReadyCalls;

    ble_bond_t bonds[CONFIG_WANTED_BLE_MAX_BONDS];
    size_t bondCount;
} fake_ble_t;

static fake_ble_t fake;

static int fInit(void *ctx) {
    (void)ctx;
    fake.initCalls++;
    return 0;
}

static int fPeerAdvStart(void *ctx, const ble_adv_cfg_t *cfg) {
    (void)ctx;
    fake.advStartCalls++;
    fake.lastAdv = *cfg;
    return 0;
}

static int fPeerAdvStop(void *ctx) {
    (void)ctx;
    fake.advStopCalls++;
    return 0;
}

static int fDisconnect(void *ctx) {
    (void)ctx;
    fake.disconnectCalls++;
    return 0;
}

static int fGattRegister(void *ctx, const ble_gatt_table_t *table) {
    (void)ctx;
    (void)table;
    fake.gattRegCalls++;
    return 0;
}

static int fNotify(void *ctx, uint16_t chrIdx, const uint8_t *data,
                   size_t len) {
    (void)ctx;
    fake.notifyCalls++;
    fake.lastChrIdx = chrIdx;
    if (fake.notifyRc < 0)
        return fake.notifyRc;
    memcpy(fake.lastSent, data, len);
    fake.lastSentLen = len;
    return 0;
}

static int fIndicate(void *ctx, uint16_t chrIdx, const uint8_t *data,
                     size_t len) {
    (void)ctx;
    fake.indicateCalls++;
    fake.lastChrIdx = chrIdx;
    int rc = fake.indicateRc;
    if (rc == 0) {
        memcpy(fake.lastSent, data, len);
        fake.lastSentLen = len;
    }
    if (fake.indicateHook != NULL)
        fake.indicateHook();
    return rc;
}

static int fPairReply(void *ctx, bool confirm) {
    (void)ctx;
    fake.pairReplyCalls++;
    fake.lastPairConfirm = confirm;
    return 0;
}

static int fBondList(void *ctx, ble_bond_t *out, size_t cap, size_t *count) {
    (void)ctx;
    size_t n = fake.bondCount < cap ? fake.bondCount : cap;
    if (n > 0)
        memcpy(out, fake.bonds, sizeof(ble_bond_t) * n);
    *count = n;
    return 0;
}

static int fBondDelete(void *ctx, const uint8_t addr[BLE_ADDR_LEN]) {
    (void)ctx;
    fake.bondDeleteCalls++;
    memcpy(fake.lastDeletedAddr, addr, BLE_ADDR_LEN);
    for (size_t i = 0; i < fake.bondCount; i++) {
        if (memcmp(fake.bonds[i].addr, addr, BLE_ADDR_LEN) == 0) {
            for (size_t j = i; j + 1 < fake.bondCount; j++)
                fake.bonds[j] = fake.bonds[j + 1];
            fake.bondCount--;
            return 0;
        }
    }
    return -ENOENT;
}

static int fBondDeleteAll(void *ctx) {
    (void)ctx;
    fake.bondDeleteAllCalls++;
    fake.bondCount = 0;
    return 0;
}

static int fScanStart(void *ctx, bool active, const ble_addr_filter_t *filter) {
    (void)ctx;
    fake.scanStartCalls++;
    fake.lastScanActive = active;
    if (filter != NULL)
        fake.lastScanFilter = *filter;
    else
        memset(&fake.lastScanFilter, 0, sizeof(fake.lastScanFilter));
    return fake.scanStartRc;
}

static int fScanStop(void *ctx) {
    (void)ctx;
    fake.scanStopCalls++;
    return fake.scanStopRc;
}

static int fCentralConnect(void *ctx, const uint8_t addr[BLE_ADDR_LEN],
                           ble_addr_type_t addrType, uint16_t timeoutMs) {
    (void)ctx;
    fake.centralConnectCalls++;
    memcpy(fake.lastCentralAddr, addr, BLE_ADDR_LEN);
    fake.lastCentralAddrType = addrType;
    fake.lastCentralTimeoutMs = timeoutMs;
    if (fake.centralConnectHook != NULL)
        fake.centralConnectHook();
    return fake.centralConnectRc;
}

static int fCentralDisconnect(void *ctx) {
    (void)ctx;
    fake.centralDisconnectCalls++;
    return 0;
}

static int fGattcDiscover(void *ctx) {
    (void)ctx;
    fake.gattcDiscCalls++;
    if (fake.gattcDiscHook != NULL)
        fake.gattcDiscHook();
    return fake.gattcDiscRc;
}

static int fGattcRead(void *ctx, uint16_t valHandle) {
    (void)ctx;
    fake.gattcReadCalls++;
    fake.lastCentralHandle = valHandle;
    if (fake.gattcReadHook != NULL)
        fake.gattcReadHook();
    return fake.gattcReadRc;
}

static int fGattcWrite(void *ctx, uint16_t valHandle, const uint8_t *data,
                       size_t len) {
    (void)ctx;
    fake.gattcWriteCalls++;
    fake.lastCentralHandle = valHandle;
    fake.lastCentralWLen = len;
    if (len > 0 && len <= sizeof(fake.lastCentralWData))
        memcpy(fake.lastCentralWData, data, len);
    if (fake.gattcWriteHook != NULL)
        fake.gattcWriteHook();
    return fake.gattcWriteRc;
}

static int fGattcWriteCmd(void *ctx, uint16_t valHandle, const uint8_t *data,
                          size_t len) {
    (void)ctx;
    fake.gattcWriteCmdCalls++;
    fake.lastCentralHandle = valHandle;
    fake.lastCentralWLen = len;
    if (len > 0 && len <= sizeof(fake.lastCentralWData))
        memcpy(fake.lastCentralWData, data, len);
    return fake.gattcWriteCmdRc;
}

static int fGattcSubscribe(void *ctx, uint16_t cccdHandle,
                           ble_sub_mode_t mode) {
    (void)ctx;
    fake.gattcSubCalls++;
    fake.lastCentralHandle = cccdHandle;
    fake.lastSubMode = mode;
    if (fake.gattcSubRc < 0)
        return fake.gattcSubRc;
    /* The stack always answers an unsubscribe. */
    if ((fake.autoSubOk && mode != BLE_SUB_NONE) ||
        (mode == BLE_SUB_NONE && !fake.holdSubNone))
        BleOnCentralSubscribeDone(0, 0);
    return 0;
}

static int fCentralPair(void *ctx) {
    (void)ctx;
    fake.centralPairCalls++;
    return fake.centralPairRc;
}

static int fCentralPairReply(void *ctx, bool confirm) {
    (void)ctx;
    fake.centralPairReplyCalls++;
    fake.lastCentralPairConfirm = confirm;
    return 0;
}

static int fCentralPairCancel(void *ctx) {
    (void)ctx;
    fake.centralPairCancelCalls++;
    return 0;
}

static int fCentralPasskey(void *ctx, uint32_t passkey) {
    (void)ctx;
    fake.centralPasskeyCalls++;
    fake.lastCentralPasskey = passkey;
    return 0;
}

static int fL2capListen(void *ctx, uint8_t chan, uint16_t psm, uint16_t mtu,
                        ble_sec_t security) {
    (void)ctx;
    fake.l2capListenCalls++;
    fake.lastListenChan = chan;
    fake.lastListenPsm = psm;
    fake.lastListenMtu = mtu;
    fake.lastListenSec = security;
    return 0;
}

static int fL2capSend(void *ctx, uint8_t chan, const uint8_t *data,
                      size_t len) {
    (void)ctx;
    fake.l2capSendCalls++;
    fake.lastL2capChan = chan;
    if (fake.l2capSendRc < 0)
        return fake.l2capSendRc;
    size_t copyLen =
        len < sizeof(fake.lastL2capData) ? len : sizeof(fake.lastL2capData);
    memcpy(fake.lastL2capData, data, copyLen);
    fake.lastL2capLen = len;
    return 0;
}

static int fL2capDisconnect(void *ctx, uint8_t chan) {
    (void)ctx;
    fake.l2capDiscCalls++;
    fake.lastDiscChan = chan;
    return 0;
}

static int fL2capRxReady(void *ctx, uint8_t chan) {
    (void)ctx;
    (void)chan;
    fake.l2capRxReadyCalls++;
    return 0;
}

static const ble_backing_ops_t fakeOps = {
    .init = fInit,
    .peer_adv_start = fPeerAdvStart,
    .peer_adv_stop = fPeerAdvStop,
    .disconnect = fDisconnect,
    .gatt_register = fGattRegister,
    .notify = fNotify,
    .indicate = fIndicate,
    .pair_reply = fPairReply,
    .bond_list = fBondList,
    .bond_delete = fBondDelete,
    .bond_delete_all = fBondDeleteAll,
    .scan_start = fScanStart,
    .scan_stop = fScanStop,
    .central_connect = fCentralConnect,
    .central_disconnect = fCentralDisconnect,
    .gattc_discover = fGattcDiscover,
    .gattc_read = fGattcRead,
    .gattc_write = fGattcWrite,
    .gattc_write_cmd = fGattcWriteCmd,
    .gattc_subscribe = fGattcSubscribe,
    .central_pair = fCentralPair,
    .central_pair_reply = fCentralPairReply,
    .central_pair_cancel = fCentralPairCancel,
    .central_passkey = fCentralPasskey,
    .l2cap_listen = fL2capListen,
    .l2cap_send = fL2capSend,
    .l2cap_disconnect = fL2capDisconnect,
    .l2cap_rx_ready = fL2capRxReady,
};

static const ble_gatt_chr_t stdChrs[] = {
    {"rx", UUID_CHR_RX, BLE_CHR_WRITE_NR, BLE_SEC_BONDED, BLE_READ_VALUE, 244},
    {"tx", UUID_CHR_TX, BLE_CHR_NOTIFY, BLE_SEC_BONDED, BLE_READ_VALUE, 244},
    {"ind", UUID_CHR_IND, BLE_CHR_INDICATE, BLE_SEC_OPEN, BLE_READ_VALUE, 244},
    {"val", UUID_CHR_VAL, BLE_CHR_READ | BLE_CHR_NOTIFY, BLE_SEC_OPEN,
     BLE_READ_VALUE, 64},
    {"que", UUID_CHR_QUE, BLE_CHR_READ, BLE_SEC_OPEN, BLE_READ_QUEUE, 512},
    {"rw", UUID_CHR_RW, BLE_CHR_READ | BLE_CHR_WRITE, BLE_SEC_OPEN,
     BLE_READ_VALUE, 64},
    {"both", UUID_CHR_BOTH, BLE_CHR_NOTIFY | BLE_CHR_INDICATE, BLE_SEC_OPEN,
     BLE_READ_VALUE, 64},
    {"enc", UUID_CHR_ENC, BLE_CHR_NOTIFY, BLE_SEC_ENCRYPTED, BLE_READ_VALUE,
     64},
};

static const ble_gatt_svc_t stdSvcs[] = {
    {UUID_SVC_PRIMARY, stdChrs, 8},
};

static const ble_gatt_table_t stdTable = {stdSvcs, 1, "Dev", 100};

typedef struct peer_vfs_t {
    vfs_ctx_t vfs;
    vfs_driver_t *drv;
    plat_ready_t *ready;
} peer_vfs_t;

static peer_vfs_t wappA;
static peer_vfs_t wappB;

static bool attach(peer_vfs_t *p, const char *options) {
    p->vfs = VfsInit();
    p->drv = VfsBleInit(NULL, options);
    if (p->drv == NULL)
        return false;
    /* A blocked call waits on the ready event, as in a running wapp; without
     * one it sleeps 1 ms at a time and each sleep moves the fake clock. */
    p->ready = PlatformReadyNew();
    TEST_ASSERT_NOT_NULL(p->ready);
    p->drv->SetReady(p->drv->ctx, p->ready);
    DevFs_Register(p->vfs, "ble", p->drv);
    return true;
}

static void detach(peer_vfs_t *p) {
    if (p->vfs != NULL)
        VfsDestroy(&p->vfs);
    p->drv = NULL;
    if (p->ready != NULL)
        PlatformReadyFree(p->ready);
    p->ready = NULL;
}

static void resetEnv(bool registerTable) {
    detach(&wappB);
    detach(&wappA);
    BleReset();
    memset(&fake, 0, sizeof(fake));
    DummyClockReset();
    if (registerTable)
        TEST_ASSERT_EQUAL_INT(0, BleRegisterGatt(&stdTable));
    TEST_ASSERT_EQUAL_INT(0, BleRegisterBacking(&fakeOps, NULL));
}

static void readText(peer_vfs_t *p, const char *path, char *buf, size_t cap) {
    int fd = VfsOpen(p->vfs, path, VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    int n = VfsRead(p->vfs, fd, buf, cap - 1);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, n);
    buf[n] = '\0';
    VfsClose(p->vfs, fd);
}

static void assertContains(const char *hay, const char *needle) {
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(hay, needle), hay);
}

static int ctlWrite(peer_vfs_t *p, const char *cmd) {
    int fd = VfsOpen(p->vfs, "/dev/ble/peer/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    int rc = VfsWrite(p->vfs, fd, cmd, strlen(cmd));
    VfsClose(p->vfs, fd);
    return rc;
}

/* ── Table validation ────────────────────────────────────────────────────── */

TEST_GROUP(ble_table);

TEST_SETUP(ble_table) { resetEnv(false); }
TEST_TEAR_DOWN(ble_table) { resetEnv(false); }

TEST(ble_table, ValidAndInvalidTables) {
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(NULL));

    ble_gatt_table_t t = stdTable;
    t.namePrefix = "";
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    t = stdTable;
    t.namePrefix = "TooLongPrefix123456789";
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    t = stdTable;
    t.advIntervalMs = 10;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    t = stdTable;
    t.svcCount = CONFIG_WANTED_BLE_GATT_MAX_SVCS + 1;
    TEST_ASSERT_EQUAL_INT(-ENOSPC, BleRegisterGatt(&t));

    ble_gatt_chr_t badChr = stdChrs[0];
    badChr.name = "bad/name";
    ble_gatt_svc_t badSvc = {UUID_SVC_PRIMARY, &badChr, 1};
    t = stdTable;
    t.svcs = &badSvc;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    ble_gatt_chr_t dupChrs[2] = {stdChrs[0], stdChrs[0]};
    badSvc.chrs = dupChrs;
    badSvc.chrCount = 2;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    badChr = stdChrs[0];
    badChr.maxLen = BLE_GATT_MAX_LEN + 1;
    badSvc.chrs = &badChr;
    badSvc.chrCount = 1;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    badChr = stdChrs[0];
    badChr.props = 0;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterGatt(&t));

    TEST_ASSERT_EQUAL_INT(0, BleRegisterGatt(&stdTable));
}

TEST_GROUP_RUNNER(ble_table) {
    RUN_TEST_CASE(ble_table, ValidAndInvalidTables);
}

/* ── Grants & tree ───────────────────────────────────────────────────────── */

TEST_GROUP(ble_grant);

TEST_SETUP(ble_grant) { resetEnv(true); }
TEST_TEAR_DOWN(ble_grant) { resetEnv(false); }

TEST(ble_grant, EmptyGrantExposesOnlyState) {
    TEST_ASSERT_TRUE(attach(&wappA, ""));
    char buf[256];
    readText(&wappA, "/dev/ble/state", buf, sizeof(buf));
    assertContains(buf, "controller=absent\n");
    assertContains(buf, "adv_sets=0\n");
    assertContains(buf, "ext_scan=0\n");
    assertContains(buf, "adv_dropped=0\n");
    assertContains(buf, "roles=");
#ifdef CONFIG_WANTED_BLE_SCAN
    assertContains(buf, "scan");
#endif
#ifdef CONFIG_WANTED_BLE_GATT
    assertContains(buf, "gatt");
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    assertContains(buf, "central");
#endif
#ifdef CONFIG_WANTED_BLE_L2CAP
    assertContains(buf, "l2cap");
#endif

    TEST_ASSERT_EQUAL_INT(
        -ENOENT, VfsOpen(wappA.vfs, "/dev/ble/peer/state", VFS_O_RDONLY));
    TEST_ASSERT_EQUAL_INT(-ENOENT,
                          VfsOpen(wappA.vfs, "/dev/ble/gatt/rx", VFS_O_RDONLY));
    TEST_ASSERT_EQUAL_INT(-ENOENT,
                          VfsOpen(wappA.vfs, "/dev/ble/ctl", VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(-ENOENT,
                          VfsOpen(wappA.vfs, "/dev/ble/adv", VFS_O_RDONLY));
}

TEST(ble_grant, GattGrantExposesTreeAndRejectsBadClauses) {
    TEST_ASSERT_FALSE(attach(&wappA, "bogus"));
    TEST_ASSERT_EQUAL_INT(EINVAL, errno);
    detach(&wappA);

    TEST_ASSERT_FALSE(attach(&wappA, "gatt,gatt"));
    TEST_ASSERT_EQUAL_INT(EINVAL, errno);
    detach(&wappA);

    TEST_ASSERT_FALSE(attach(&wappA, "gatt,"));
    TEST_ASSERT_EQUAL_INT(EINVAL, errno);
    detach(&wappA);

    static const char *const unbuilt[] = {
#ifndef CONFIG_WANTED_BLE_SCAN
        "scan",    "gatt,scan",
#endif
#ifndef CONFIG_WANTED_BLE_CENTRAL
        "central", "gatt,central",
#endif
#ifndef CONFIG_WANTED_BLE_L2CAP
        "l2cap",
#endif
        "beacon",
    };
    for (size_t i = 0; i < sizeof(unbuilt) / sizeof(unbuilt[0]); i++) {
        TEST_ASSERT_FALSE(attach(&wappA, unbuilt[i]));
        TEST_ASSERT_EQUAL_INT(ENOTSUP, errno);
        detach(&wappA);
    }

    TEST_ASSERT_TRUE(attach(&wappA, "gatt"));
    int dfd = VfsOpen(wappA.vfs, "/dev/ble/gatt", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, dfd);
    uint8_t dbuf[512];
    uint64_t cookie = 0;
    size_t used = 0;
    TEST_ASSERT_EQUAL_INT(
        0, VfsReadDir(wappA.vfs, dfd, dbuf, sizeof(dbuf), &cookie, &used));
    TEST_ASSERT_GREATER_THAN(0, used);
    VfsClose(wappA.vfs, dfd);

    TEST_ASSERT_EQUAL_INT(-EACCES,
                          VfsOpen(wappA.vfs, "/dev/ble/state", VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(
        -EACCES, VfsOpen(wappA.vfs, "/dev/ble/peer/state", VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(
        -EACCES, VfsOpen(wappA.vfs, "/dev/ble/peer/bonds", VFS_O_WRONLY));

    int ctlFd = VfsOpen(wappA.vfs, "/dev/ble/peer/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctlFd);
    char tmp[8];
    TEST_ASSERT_EQUAL_INT(-EPERM, VfsRead(wappA.vfs, ctlFd, tmp, sizeof(tmp)));
    VfsClose(wappA.vfs, ctlFd);
}

TEST(ble_grant, TextFilesShareAFixedPool) {
    TEST_ASSERT_TRUE(attach(&wappA, "gatt"));
    int fds[3];
    fds[0] = VfsOpen(wappA.vfs, "/dev/ble/state", VFS_O_RDONLY);
    fds[1] = VfsOpen(wappA.vfs, "/dev/ble/peer/state", VFS_O_RDONLY);
    fds[2] = VfsOpen(wappA.vfs, "/dev/ble/peer/bonds", VFS_O_RDONLY);
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fds[i]);
    TEST_ASSERT_EQUAL_INT(-EMFILE,
                          VfsOpen(wappA.vfs, "/dev/ble/state", VFS_O_RDONLY));

    /* Each open file keeps its own text. */
    char buf[256];
    int n = VfsRead(wappA.vfs, fds[0], buf, sizeof(buf) - 1);
    TEST_ASSERT_GREATER_THAN_INT(0, n);
    buf[n] = '\0';
    assertContains(buf, "controller=absent\n");
    n = VfsRead(wappA.vfs, fds[1], buf, sizeof(buf) - 1);
    TEST_ASSERT_GREATER_THAN_INT(0, n);
    buf[n] = '\0';
    assertContains(buf, "state=off\n");

    VfsClose(wappA.vfs, fds[0]);
    int again = VfsOpen(wappA.vfs, "/dev/ble/state", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, again);
    VfsClose(wappA.vfs, again);
    VfsClose(wappA.vfs, fds[1]);
    VfsClose(wappA.vfs, fds[2]);
}

TEST(ble_grant, GattGrantFailsWithoutBoardTable) {
    resetEnv(false);
    TEST_ASSERT_FALSE(attach(&wappA, "gatt"));
    TEST_ASSERT_EQUAL_INT(ENODEV, errno);
}

TEST(ble_grant, PeerStateListsEveryCharacteristic) {
    static char names[CONFIG_WANTED_BLE_GATT_MAX_CHRS][BLE_NAME_MAX + 1];
    static ble_gatt_chr_t chrs[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
    for (int i = 0; i < CONFIG_WANTED_BLE_GATT_MAX_CHRS; i++) {
        char tag = (char)(i < 26 ? 'A' + i : 'a' + (i - 26));
        snprintf(names[i], sizeof(names[i]), "characteristic%c", tag);
        chrs[i] = (ble_gatt_chr_t){names[i],
                                   {false, (uint16_t)(0xFF00 + i), {0}},
                                   BLE_CHR_WRITE | BLE_CHR_READ,
                                   BLE_SEC_OPEN,
                                   BLE_READ_QUEUE,
                                   BLE_GATT_MAX_LEN};
    }
    ble_gatt_svc_t svc = {UUID_SVC_PRIMARY, chrs,
                          CONFIG_WANTED_BLE_GATT_MAX_CHRS};
    ble_gatt_table_t table = {&svc, 1, "Dev", 100};
    resetEnv(false);
    TEST_ASSERT_EQUAL_INT(0, BleRegisterGatt(&table));
    TEST_ASSERT_TRUE(attach(&wappA, "gatt"));

    /* Large counters on the last characteristic, the line read last. */
    uint8_t one = 1;
    uint16_t last = CONFIG_WANTED_BLE_GATT_MAX_CHRS - 1;
    for (int i = 0; i < 10000; i++)
        BleOnGattWrite(last, &one, 1);

    static char buf[8192];
    readText(&wappA, "/dev/ble/peer/state", buf, sizeof(buf));
    char want[64];
    snprintf(want, sizeof(want), "gatt.%s.tx_values=0\n", names[last]);
    assertContains(buf, want);
}

TEST_GROUP_RUNNER(ble_grant) {
    RUN_TEST_CASE(ble_grant, EmptyGrantExposesOnlyState);
    RUN_TEST_CASE(ble_grant, GattGrantExposesTreeAndRejectsBadClauses);
    RUN_TEST_CASE(ble_grant, TextFilesShareAFixedPool);
    RUN_TEST_CASE(ble_grant, GattGrantFailsWithoutBoardTable);
    RUN_TEST_CASE(ble_grant, PeerStateListsEveryCharacteristic);
}

/* ── Ownership & lifecycle reset ─────────────────────────────────────────── */

TEST_GROUP(ble_owner);

TEST_SETUP(ble_owner) {
    resetEnv(true);
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
}
TEST_TEAR_DOWN(ble_owner) { resetEnv(false); }

TEST(ble_owner, GattExclusiveAndResetsStoresOnRelease) {
    TEST_ASSERT_TRUE(attach(&wappA, "gatt"));
    TEST_ASSERT_TRUE(attach(&wappB, "gatt"));

    int fdVal = VfsOpen(wappA.vfs, "/dev/ble/gatt/val", VFS_O_RDWR);
    int fdQue = VfsOpen(wappA.vfs, "/dev/ble/gatt/que", VFS_O_RDWR);
    int fdRx = VfsOpen(wappA.vfs, "/dev/ble/gatt/rx", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdVal);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdQue);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdRx);

    /* Second wapp gets EBUSY while first holds any GATT fd. */
    TEST_ASSERT_EQUAL_INT(-EBUSY,
                          VfsOpen(wappB.vfs, "/dev/ble/gatt/tx", VFS_O_RDWR));

    /* State and peer files remain unowned and accessible to both. */
    char buf[256];
    readText(&wappB, "/dev/ble/peer/state", buf, sizeof(buf));
    assertContains(buf, "state=idle\n");

    TEST_ASSERT_EQUAL_INT(3, VfsWrite(wappA.vfs, fdVal, "abc", 3));
    TEST_ASSERT_EQUAL_INT(3, VfsWrite(wappA.vfs, fdQue, "xyz", 3));
    BleOnGattWrite(0, (const uint8_t *)"keep", 4);

    /* Closing all GATT fds releases ownership and clears VALUE and QUEUE. */
    VfsClose(wappA.vfs, fdVal);
    VfsClose(wappA.vfs, fdQue);
    VfsClose(wappA.vfs, fdRx);

    uint8_t out[64];
    size_t outLen = sizeof(out);
    TEST_ASSERT_EQUAL_INT(0, BleOnGattRead(3, out, &outLen));
    TEST_ASSERT_EQUAL_size_t(0, outLen);
    outLen = sizeof(out);
    TEST_ASSERT_EQUAL_INT(0, BleOnGattRead(4, out, &outLen));
    TEST_ASSERT_EQUAL_size_t(0, outLen);

    /* Next owner reads RX values queued while unowned. */
    int fdRxB = VfsOpen(wappB.vfs, "/dev/ble/gatt/rx", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdRxB);
    int n = VfsRead(wappB.vfs, fdRxB, out, sizeof(out));
    TEST_ASSERT_EQUAL_INT(4, n);
    TEST_ASSERT_EQUAL_MEMORY("keep", out, 4);
    VfsClose(wappB.vfs, fdRxB);
}

TEST_GROUP_RUNNER(ble_owner) {
    RUN_TEST_CASE(ble_owner, GattExclusiveAndResetsStoresOnRelease);
}

/* ── Peer state machine, pairing, bonds ──────────────────────────────────── */

TEST_GROUP(ble_peer);

TEST_SETUP(ble_peer) {
    resetEnv(true);
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    TEST_ASSERT_TRUE(attach(&wappA, "gatt"));
}
TEST_TEAR_DOWN(ble_peer) { resetEnv(false); }

TEST(ble_peer, IdleWithNoBondsAndWindowClosed) {
    TEST_ASSERT_EQUAL_INT(BLE_PEER_OFF, BlePeerState());
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_IDLE, BlePeerState());
    TEST_ASSERT_EQUAL_INT(0, fake.advStartCalls);
}

TEST(ble_peer, WindowOpenTimeoutDisconnectsUnbondedCentral) {
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open 15\n"));
    TEST_ASSERT_EQUAL_INT(BLE_PEER_ADVERTISING, BlePeerState());
    TEST_ASSERT_TRUE(fake.lastAdv.privAddr);
    TEST_ASSERT_TRUE(fake.lastAdv.withName);
    TEST_ASSERT_FALSE(fake.lastAdv.filterAccept);

    BleOnConnected(PEER_A);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_CONNECTED, BlePeerState());

    DummyClockAdvance(15 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(1, fake.disconnectCalls);

    char buf[512];
    readText(&wappA, "/dev/ble/peer/state", buf, sizeof(buf));
    assertContains(buf, "window=closed\n");
}

TEST(ble_peer, ComparisonTimeoutRefusesAndClearsPairing) {
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open\n"));
    BleOnConnected(PEER_A);
    BleOnPairConfirm(123456);

    char buf[512];
    readText(&wappA, "/dev/ble/peer/state", buf, sizeof(buf));
    assertContains(buf, "pairing=123456\n");

    DummyClockAdvance(30 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(1, fake.pairReplyCalls);
    TEST_ASSERT_FALSE(fake.lastPairConfirm);

    readText(&wappA, "/dev/ble/peer/state", buf, sizeof(buf));
    TEST_ASSERT_NULL(strstr(buf, "pairing="));
}

TEST(ble_peer, FullBondStoreRefusesNewPairing) {
    fake.bonds[0] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01}, 0};
    fake.bonds[1] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x02}, 0};
    fake.bonds[2] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x03}, 0};
    fake.bondCount = CONFIG_WANTED_BLE_MAX_BONDS;

    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_ADVERTISING, BlePeerState());
    TEST_ASSERT_FALSE(fake.lastAdv.withName);
    TEST_ASSERT_TRUE(fake.lastAdv.filterAccept);

    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open"));
    BleOnConnected(PEER_D);
    BleOnPairConfirm(654321);
    TEST_ASSERT_EQUAL_INT(1, fake.pairReplyCalls);
    TEST_ASSERT_FALSE(fake.lastPairConfirm);

    char buf[512];
    readText(&wappA, "/dev/ble/peer/state", buf, sizeof(buf));
    assertContains(buf, "bonds=3/3\n");
    TEST_ASSERT_NULL(strstr(buf, "pairing="));
}

TEST(ble_peer, PairLifecycleForgetAndControllerReset) {
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_EQUAL_INT(-EINVAL, ctlWrite(&wappA, "pair open 5"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, ctlWrite(&wappA, "pair open 601"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, ctlWrite(&wappA, "pair confirm"));
    TEST_ASSERT_EQUAL_INT(-EINVAL, ctlWrite(&wappA, "unknown"));
    TEST_ASSERT_EQUAL_INT(-ENOENT, ctlWrite(&wappA, "forget aabbccddee01"));

    /* Pairing while window is closed is refused immediately. */
    BleOnConnected(PEER_A);
    BleOnPairConfirm(111222);
    TEST_ASSERT_EQUAL_INT(1, fake.pairReplyCalls);
    TEST_ASSERT_FALSE(fake.lastPairConfirm);
    BleOnDisconnected();

    /* Open window, connect, confirm pairing, become bonded. */
    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open 20"));
    BleOnConnected(PEER_A);
    BleOnPairConfirm(424242);
    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair confirm"));
    TEST_ASSERT_EQUAL_INT(2, fake.pairReplyCalls);
    TEST_ASSERT_TRUE(fake.lastPairConfirm);

    DummyClockAdvance(1 * SEC_NS);
    PlatformClockSetTime(PLAT_CLOCKID_REALTIME, 1700000000ULL * SEC_NS);
    BleOnPairResult(true, true, PEER_A);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());

    char buf[512];
    readText(&wappA, "/dev/ble/peer/state", buf, sizeof(buf));
    assertContains(buf, "state=bonded\n");
    assertContains(buf, "window=closed\n");
    assertContains(buf, "bonds=1/3\n");

    readText(&wappA, "/dev/ble/peer/bonds", buf, sizeof(buf));
    assertContains(buf, "addr=aabbccddee01 last=1700000000\n");

    /* Controller reset drops state and connection; resync resumes adv. */
    BleOnControllerReady(false, 0, false);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_OFF, BlePeerState());
    fake.bonds[0].lastSeen = 0;
    memcpy(fake.bonds[0].addr, PEER_A, BLE_ADDR_LEN);
    fake.bondCount = 1;
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_ADVERTISING, BlePeerState());
    TEST_ASSERT_TRUE(fake.lastAdv.filterAccept);

    /* Reconnect as bonded and forget that bond -> disconnects. */
    BleOnConnected(PEER_A);
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());
    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "forget aabbccddee01"));
    TEST_ASSERT_EQUAL_INT(1, fake.bondDeleteCalls);
    TEST_ASSERT_EQUAL_INT(1, fake.disconnectCalls);
    BleOnDisconnected();
    TEST_ASSERT_EQUAL_INT(BLE_PEER_IDLE, BlePeerState());
}

/* An open window is for a new phone: a bonded one is dropped, and one that
 * reconnects is dropped again, at connect or once encrypted. */
TEST(ble_peer, OpenWindowMakesRoomForANewPhone) {
    fake.bonds[0] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01}, 0};
    fake.bondCount = 1;
    BleOnControllerReady(true, 1, false);
    BleOnConnected(PEER_A);
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());

    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open 30"));
    TEST_ASSERT_EQUAL_INT(1, fake.disconnectCalls);
    BleOnDisconnected();
    TEST_ASSERT_EQUAL_INT(BLE_PEER_ADVERTISING, BlePeerState());
    TEST_ASSERT_TRUE(fake.lastAdv.withName);
    TEST_ASSERT_FALSE(fake.lastAdv.filterAccept);

    BleOnConnected(PEER_A);
    TEST_ASSERT_EQUAL_INT(2, fake.disconnectCalls);
    BleOnDisconnected();

    /* An address resolved only at encryption is dropped then. */
    BleOnConnected(PEER_D);
    TEST_ASSERT_EQUAL_INT(2, fake.disconnectCalls);
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(3, fake.disconnectCalls);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_CONNECTED, BlePeerState());
    BleOnDisconnected();

    BleOnConnected(PEER_B);
    TEST_ASSERT_EQUAL_INT(3, fake.disconnectCalls);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_CONNECTED, BlePeerState());
    BleOnDisconnected();

    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair close"));
    BleOnConnected(PEER_A);
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(3, fake.disconnectCalls);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());
}

/* With no room for a bond, a new phone cannot pair: the bonded one stays. */
TEST(ble_peer, FullBondStoreKeepsTheBondedPhoneThroughTheWindow) {
    fake.bonds[0] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01}, 0};
    fake.bonds[1] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x02}, 0};
    fake.bonds[2] = (ble_bond_t){{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x03}, 0};
    fake.bondCount = CONFIG_WANTED_BLE_MAX_BONDS;
    BleOnControllerReady(true, 1, false);
    BleOnConnected(PEER_A);
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());

    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open 30"));
    TEST_ASSERT_EQUAL_INT(0, fake.disconnectCalls);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());
    BleOnDisconnected();
    BleOnConnected(PEER_A);
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(0, fake.disconnectCalls);
    TEST_ASSERT_EQUAL_INT(BLE_PEER_BONDED, BlePeerState());
}

TEST_GROUP_RUNNER(ble_peer) {
    RUN_TEST_CASE(ble_peer, IdleWithNoBondsAndWindowClosed);
    RUN_TEST_CASE(ble_peer, WindowOpenTimeoutDisconnectsUnbondedCentral);
    RUN_TEST_CASE(ble_peer, ComparisonTimeoutRefusesAndClearsPairing);
    RUN_TEST_CASE(ble_peer, FullBondStoreRefusesNewPairing);
    RUN_TEST_CASE(ble_peer, PairLifecycleForgetAndControllerReset);
    RUN_TEST_CASE(ble_peer, OpenWindowMakesRoomForANewPhone);
    RUN_TEST_CASE(ble_peer, FullBondStoreKeepsTheBondedPhoneThroughTheWindow);
}

/* ── GATT queues, stores, notify, indicate ───────────────────────────────── */

TEST_GROUP(ble_gatt);

TEST_SETUP(ble_gatt) {
    resetEnv(true);
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_TRUE(attach(&wappA, "gatt"));
}
TEST_TEAR_DOWN(ble_gatt) { resetEnv(false); }

TEST(ble_gatt, RxQueueWholeValuesSmallBufAndOverflow) {
    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/rx", VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);

    uint8_t small[2];
    TEST_ASSERT_EQUAL_INT(-EAGAIN,
                          VfsRead(wappA.vfs, fd, small, sizeof(small)));

    uint32_t avail = 0;
    TEST_ASSERT_EQUAL_INT(0, VfsPoll(wappA.vfs, fd, &avail));

    BleOnGattWrite(0, (const uint8_t *)"hello", 5);
    TEST_ASSERT_EQUAL_INT(VFS_POLL_IN, VfsPoll(wappA.vfs, fd, &avail));
    TEST_ASSERT_EQUAL_UINT32(5, avail);

    /* Too-small buffer fails without consuming the queued value. */
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          VfsRead(wappA.vfs, fd, small, sizeof(small)));
    uint8_t buf[256];
    TEST_ASSERT_EQUAL_INT(5, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_MEMORY("hello", buf, 5);

    /* Overflow drops oldest values and counts rx_dropped. */
    uint8_t big[244];
    memset(big, 'A', sizeof(big));
    for (int i = 0; i < 10; i++) {
        big[0] = (uint8_t)('0' + i);
        BleOnGattWrite(0, big, sizeof(big));
    }
    char pstate[512];
    readText(&wappA, "/dev/ble/peer/state", pstate, sizeof(pstate));
    assertContains(pstate, "gatt.rx.rx_dropped=2\n");

    TEST_ASSERT_EQUAL_INT(244, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_UINT8('2', buf[0]);
    VfsClose(wappA.vfs, fd);
}

TEST(ble_gatt, RxQueueBoundsValueCount) {
    /* One value per 8 bytes of capacity; single bytes hit that bound first. */
    const int cap = CONFIG_WANTED_BLE_GATT_RX_QUEUE / 8;
    for (int i = 0; i < cap + 10; i++) {
        uint8_t v = (uint8_t)i;
        BleOnGattWrite(0, &v, 1);
    }
    char pstate[512];
    readText(&wappA, "/dev/ble/peer/state", pstate, sizeof(pstate));
    assertContains(pstate, "gatt.rx.rx_dropped=10\n");

    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/rx", VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    uint8_t v = 0;
    TEST_ASSERT_EQUAL_INT(1, VfsRead(wappA.vfs, fd, &v, 1));
    TEST_ASSERT_EQUAL_UINT8(10, v);
    VfsClose(wappA.vfs, fd);
}

TEST(ble_gatt, NotifySecurityMtuAndSubscribeChecks) {
    int fdTx =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/tx", VFS_O_WRONLY | VFS_O_NONBLOCK);
    int fdEnc =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/enc", VFS_O_WRONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdTx);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdEnc);

    TEST_ASSERT_EQUAL_INT(-EINVAL, VfsWrite(wappA.vfs, fdTx, "", 0));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fdTx, "hi", 2));

    BleOnConnected(PEER_A);
    BleOnMtu(247);
    BleOnSubscribe(1, true, false);
    BleOnSubscribe(7, true, false);

    /* Unencrypted link fails BONDED and ENCRYPTED characteristics. */
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fdTx, "hi", 2));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fdEnc, "hi", 2));

    /* Encrypted without bond unlocks ENCRYPTED, still refuses BONDED. */
    BleOnEncrypted(false, PEER_A);
    TEST_ASSERT_EQUAL_INT(2, VfsWrite(wappA.vfs, fdEnc, "hi", 2));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fdTx, "hi", 2));

    /* Bonded unlocks BONDED. */
    BleOnEncrypted(true, PEER_A);
    TEST_ASSERT_EQUAL_INT(2, VfsWrite(wappA.vfs, fdTx, "hi", 2));
    TEST_ASSERT_EQUAL_INT(2, fake.notifyCalls);

    /* MTU - 3 check (247 - 3 = 244; 245 fails EMSGSIZE). */
    BleOnMtu(23);
    uint8_t over[21] = {0};
    TEST_ASSERT_EQUAL_INT(-EMSGSIZE,
                          VfsWrite(wappA.vfs, fdTx, over, sizeof(over)));

    /* Non-blocking notify propagates -EAGAIN from backing. */
    fake.notifyRc = -EAGAIN;
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsWrite(wappA.vfs, fdTx, "ab", 2));
    fake.notifyRc = 0;

    VfsClose(wappA.vfs, fdTx);
    VfsClose(wappA.vfs, fdEnc);
}

typedef struct ind_thread_arg_t {
    peer_vfs_t *p;
    int fd;
    int rc;
} ind_thread_arg_t;

static void *indWriteThread(void *arg) {
    ind_thread_arg_t *a = arg;
    a->rc = VfsWrite(a->p->vfs, a->fd, "ping", 4);
    return NULL;
}

TEST(ble_gatt, IndicateConfirmationTimeoutAndBothPreference) {
    int fdInd = VfsOpen(wappA.vfs, "/dev/ble/gatt/ind", VFS_O_RDWR);
    int fdBoth = VfsOpen(wappA.vfs, "/dev/ble/gatt/both", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdInd);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdBoth);

    BleOnConnected(PEER_A);
    BleOnMtu(247);
    BleOnSubscribe(2, false, true);

    /* Concurrent non-blocking indicate returns EAGAIN while one waits. */
    ind_thread_arg_t arg = {&wappA, fdInd, 0};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, indWriteThread, &arg));
    while (fake.indicateCalls < 1)
        sched_yield();

    int fdIndNb =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/ind", VFS_O_WRONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdIndNb);
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsWrite(wappA.vfs, fdIndNb, "x", 1));
    VfsClose(wappA.vfs, fdIndNb);

    BleOnIndicateDone(2, 0);
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(4, arg.rc);

    /* 30 s ATT timeout returns -ETIMEDOUT. */
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, indWriteThread, &arg));
    while (fake.indicateCalls < 2)
        sched_yield();
    DummyClockAdvance(30 * SEC_NS);
    BleTick();
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(-ETIMEDOUT, arg.rc);

    /* Characteristic with both NOTIFY & INDICATE picks notify unless
     * indicate is enabled. */
    BleOnSubscribe(6, true, false);
    TEST_ASSERT_EQUAL_INT(2, VfsWrite(wappA.vfs, fdBoth, "n1", 2));
    TEST_ASSERT_EQUAL_INT(1, fake.notifyCalls);

    BleOnSubscribe(6, true, true);
    int fdBothNb =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/both", VFS_O_WRONLY | VFS_O_NONBLOCK);
    (void)fdBothNb;
    arg.fd = fdBoth;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, indWriteThread, &arg));
    while (fake.indicateCalls < 3)
        sched_yield();
    BleOnIndicateDone(6, 0);
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(4, arg.rc);

    VfsClose(wappA.vfs, fdBothNb);
    VfsClose(wappA.vfs, fdBoth);
    VfsClose(wappA.vfs, fdInd);
}

TEST(ble_gatt, ValueQueueAndReadWriteModes) {
    int fdVal = VfsOpen(wappA.vfs, "/dev/ble/gatt/val", VFS_O_RDWR);
    int fdQue =
        VfsOpen(wappA.vfs, "/dev/ble/gatt/que", VFS_O_WRONLY | VFS_O_NONBLOCK);
    int fdRw = VfsOpen(wappA.vfs, "/dev/ble/gatt/rw", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdVal);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdQue);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdRw);

    /* VALUE mode: empty before first write; write without sub sets value. */
    uint8_t out[512];
    size_t outLen = sizeof(out);
    TEST_ASSERT_EQUAL_INT(0, BleOnGattRead(3, out, &outLen));
    TEST_ASSERT_EQUAL_size_t(0, outLen);

    TEST_ASSERT_EQUAL_INT(4, VfsWrite(wappA.vfs, fdVal, "v123", 4));
    outLen = sizeof(out);
    TEST_ASSERT_EQUAL_INT(0, BleOnGattRead(3, out, &outLen));
    TEST_ASSERT_EQUAL_size_t(4, outLen);
    TEST_ASSERT_EQUAL_MEMORY("v123", out, 4);

    /* VALUE + NOTIFY: sends when subscribed. */
    BleOnConnected(PEER_A);
    BleOnMtu(247);
    BleOnSubscribe(3, true, false);
    TEST_ASSERT_EQUAL_INT(4, VfsWrite(wappA.vfs, fdVal, "v456", 4));
    TEST_ASSERT_EQUAL_INT(1, fake.notifyCalls);

    /* QUEUE mode: FIFO, full -> EAGAIN, read removes oldest, empty -> 0. */
    uint8_t block[512];
    memset(block, 'Q', sizeof(block));
    for (int i = 0; i < 4; i++) {
        block[0] = (uint8_t)('A' + i);
        TEST_ASSERT_EQUAL_INT(512,
                              VfsWrite(wappA.vfs, fdQue, block, sizeof(block)));
    }
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsWrite(wappA.vfs, fdQue, "x", 1));

    char pstate[512];
    readText(&wappA, "/dev/ble/peer/state", pstate, sizeof(pstate));
    assertContains(pstate, "gatt.que.tx_values=4\n");

    outLen = sizeof(out);
    TEST_ASSERT_EQUAL_INT(0, BleOnGattRead(4, out, &outLen));
    TEST_ASSERT_EQUAL_size_t(512, outLen);
    TEST_ASSERT_EQUAL_UINT8('A', out[0]);

    /* READ+WRITE: read gets central writes, write sets readable value. */
    BleOnGattWrite(5, (const uint8_t *)"from_c", 6);
    TEST_ASSERT_EQUAL_INT(6, VfsRead(wappA.vfs, fdRw, out, sizeof(out)));
    TEST_ASSERT_EQUAL_MEMORY("from_c", out, 6);
    TEST_ASSERT_EQUAL_INT(4, VfsWrite(wappA.vfs, fdRw, "to_c", 4));
    outLen = sizeof(out);
    TEST_ASSERT_EQUAL_INT(0, BleOnGattRead(5, out, &outLen));
    TEST_ASSERT_EQUAL_size_t(4, outLen);
    TEST_ASSERT_EQUAL_MEMORY("to_c", out, 4);

    VfsClose(wappA.vfs, fdVal);
    VfsClose(wappA.vfs, fdQue);
    VfsClose(wappA.vfs, fdRw);
}

TEST(ble_gatt, BlockedNotifyRetriesWithoutTxEvent) {
    int fd = VfsOpen(wappA.vfs, "/dev/ble/gatt/tx", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    BleOnConnected(PEER_A);
    BleOnMtu(247);
    BleOnEncrypted(true, PEER_A);
    BleOnSubscribe(1, true, false);

    /* No buffer and no NOTIFY_TX event: the writer must retry on its own. */
    fake.notifyRc = -EAGAIN;
    ind_thread_arg_t arg = {&wappA, fd, 0};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&th, NULL, indWriteThread, &arg));
    for (int i = 0; i < 2000 && fake.notifyCalls < 3; i++)
        usleep(1000);
    int calls = fake.notifyCalls;
    fake.notifyRc = 0;
    if (calls < 3)
        BleOnTxAvailable();
    pthread_join(th, NULL);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(3, calls);
    TEST_ASSERT_EQUAL_INT(4, arg.rc);

    VfsClose(wappA.vfs, fd);
}

static int raceFd;
static int raceRc;

/* The central confirms; a second writer starts and fails before the first
 * writer looks at its result. */
static void confirmThenRace(void) {
    fake.indicateHook = NULL;
    BleOnIndicateDone(2, 0);
    fake.indicateRc = -EIO;
    raceRc = VfsWrite(wappA.vfs, raceFd, "pong", 4);
}

TEST(ble_gatt, ConfirmedIndicationSurvivesNextWriter) {
    int fdA = VfsOpen(wappA.vfs, "/dev/ble/gatt/ind", VFS_O_RDWR);
    raceFd = VfsOpen(wappA.vfs, "/dev/ble/gatt/ind", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdA);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, raceFd);
    BleOnConnected(PEER_A);
    BleOnMtu(247);
    BleOnSubscribe(2, false, true);

    fake.indicateHook = confirmThenRace;
    TEST_ASSERT_EQUAL_INT(4, VfsWrite(wappA.vfs, fdA, "ping", 4));
    TEST_ASSERT_EQUAL_INT(-EIO, raceRc);
    TEST_ASSERT_EQUAL_INT(2, fake.indicateCalls);

    VfsClose(wappA.vfs, raceFd);
    VfsClose(wappA.vfs, fdA);
}

TEST_GROUP_RUNNER(ble_gatt) {
    RUN_TEST_CASE(ble_gatt, RxQueueWholeValuesSmallBufAndOverflow);
    RUN_TEST_CASE(ble_gatt, RxQueueBoundsValueCount);
    RUN_TEST_CASE(ble_gatt, BlockedNotifyRetriesWithoutTxEvent);
    RUN_TEST_CASE(ble_gatt, ConfirmedIndicationSurvivesNextWriter);
    RUN_TEST_CASE(ble_gatt, NotifySecurityMtuAndSubscribeChecks);
    RUN_TEST_CASE(ble_gatt, IndicateConfirmationTimeoutAndBothPreference);
    RUN_TEST_CASE(ble_gatt, ValueQueueAndReadWriteModes);
}

/* ── Advertising scan ────────────────────────────────────────────────────── */

TEST_GROUP(ble_scan);

TEST_SETUP(ble_scan) {
    resetEnv(false);
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
#ifdef CONFIG_WANTED_BLE_SCAN
    TEST_ASSERT_TRUE(attach(&wappA, "scan"));
    TEST_ASSERT_TRUE(attach(&wappB, "scan"));
#endif
}

TEST_TEAR_DOWN(ble_scan) { resetEnv(false); }

#ifdef CONFIG_WANTED_BLE_SCAN

TEST(ble_scan, GrantOwnershipAndCloseCleanup) {
    int dfd = VfsOpen(wappA.vfs, "/dev/ble", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, dfd);
    uint8_t dbuf[512];
    uint64_t cookie = 0;
    size_t used = 0;
    TEST_ASSERT_EQUAL_INT(
        0, VfsReadDir(wappA.vfs, dfd, dbuf, sizeof(dbuf), &cookie, &used));
    TEST_ASSERT_GREATER_THAN(0, used);
    VfsClose(wappA.vfs, dfd);

    int ctlFd = VfsOpen(wappA.vfs, "/dev/ble/ctl", VFS_O_WRONLY);
    int advFd = VfsOpen(wappA.vfs, "/dev/ble/adv", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctlFd);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, advFd);
    TEST_ASSERT_EQUAL_INT(-EACCES,
                          VfsOpen(wappA.vfs, "/dev/ble/adv", VFS_O_WRONLY));
    char tmp[8];
    TEST_ASSERT_EQUAL_INT(-EPERM, VfsRead(wappA.vfs, ctlFd, tmp, sizeof(tmp)));

    TEST_ASSERT_EQUAL_INT(-EBUSY,
                          VfsOpen(wappB.vfs, "/dev/ble/ctl", VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(-EBUSY,
                          VfsOpen(wappB.vfs, "/dev/ble/adv", VFS_O_RDONLY));

    TEST_ASSERT_EQUAL_INT(10, VfsWrite(wappA.vfs, ctlFd, "scan start", 10));
    uint8_t payload[2] = {0x02, 0x01};
    BleOnAdvReport(PEER_A, WANTED_BLE_ADDR_PUBLIC, -60, BLE_ADV_IND, payload,
                   2);

    VfsClose(wappA.vfs, ctlFd);
    VfsClose(wappA.vfs, advFd);
    TEST_ASSERT_EQUAL_INT(1, fake.scanStopCalls);

    /* Next owner starts with an empty queue. */
    int advB =
        VfsOpen(wappB.vfs, "/dev/ble/adv", VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, advB);
    char line[128];
    TEST_ASSERT_EQUAL_INT(-EAGAIN,
                          VfsRead(wappB.vfs, advB, line, sizeof(line)));
    VfsClose(wappB.vfs, advB);
}

TEST(ble_scan, CtlGrammarRestartAndControllerAbsent) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctl);

    TEST_ASSERT_EQUAL_INT(9, VfsWrite(wappA.vfs, ctl, "scan stop", 9));
    TEST_ASSERT_EQUAL_INT(0, fake.scanStopCalls);

    TEST_ASSERT_EQUAL_INT(11, VfsWrite(wappA.vfs, ctl, "scan start\n", 11));
    TEST_ASSERT_EQUAL_INT(1, fake.scanStartCalls);
    TEST_ASSERT_FALSE(fake.lastScanActive);
    TEST_ASSERT_FALSE(fake.lastScanFilter.enabled);

    const char *cmd2 = "scan start active addr=aabbccddee01\n";
    TEST_ASSERT_EQUAL_INT((int)strlen(cmd2),
                          VfsWrite(wappA.vfs, ctl, cmd2, strlen(cmd2)));
    TEST_ASSERT_EQUAL_INT(1, fake.scanStopCalls);
    TEST_ASSERT_EQUAL_INT(2, fake.scanStartCalls);
    TEST_ASSERT_TRUE(fake.lastScanActive);
    TEST_ASSERT_TRUE(fake.lastScanFilter.enabled);
    TEST_ASSERT_EQUAL_MEMORY(PEER_A, fake.lastScanFilter.addr, BLE_ADDR_LEN);

    const char *cmd3 = "scan start addr=aabbccddee02";
    TEST_ASSERT_EQUAL_INT((int)strlen(cmd3),
                          VfsWrite(wappA.vfs, ctl, cmd3, strlen(cmd3)));
    TEST_ASSERT_FALSE(fake.lastScanActive);
    TEST_ASSERT_EQUAL_MEMORY(PEER_B, fake.lastScanFilter.addr, BLE_ADDR_LEN);

    static const char *const bad[] = {
        "",
        "\n",
        "scan",
        "scan start ",
        "scan start bogus",
        "scan start active ",
        "scan start active extra",
        "scan start addr=zzzzzzzzzzzz",
        "scan start addr=aabbccddee01 extra",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_EQUAL_INT(-EINVAL,
                              VfsWrite(wappA.vfs, ctl, bad[i], strlen(bad[i])));
    }

    BleOnControllerReady(false, 0, false);
    TEST_ASSERT_EQUAL_INT(-EIO, VfsWrite(wappA.vfs, ctl, "scan start", 10));
    VfsClose(wappA.vfs, ctl);
}

TEST(ble_scan, ReportFormatPollSmallBufferAndOverflow) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/ctl", VFS_O_WRONLY);
    int adv = VfsOpen(wappA.vfs, "/dev/ble/adv", VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_EQUAL_INT(10, VfsWrite(wappA.vfs, ctl, "scan start", 10));

    uint32_t avail = 99;
    TEST_ASSERT_EQUAL_INT(0, VfsPoll(wappA.vfs, adv, &avail));
    TEST_ASSERT_EQUAL_UINT32(0, avail);
    char line[256];
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsRead(wappA.vfs, adv, line, sizeof(line)));

    DummyClockAdvance(1234 * MS_NS);
    uint8_t p1[3] = {0x02, 0x01, 0x06};
    BleOnAdvReport(PEER_A, WANTED_BLE_ADDR_RANDOM, -58, BLE_ADV_RSP, p1,
                   sizeof(p1));
    BleOnAdvReport(PEER_B, WANTED_BLE_ADDR_PUBLIC, -72, BLE_ADV_EXT, NULL, 0);

    TEST_ASSERT_EQUAL_INT(VFS_POLL_IN, VfsPoll(wappA.vfs, adv, &avail));
    TEST_ASSERT_GREATER_THAN_UINT32(0, avail);
    TEST_ASSERT_EQUAL_INT(-EINVAL, VfsRead(wappA.vfs, adv, line, avail - 1));
    int n = VfsRead(wappA.vfs, adv, line, sizeof(line) - 1);
    TEST_ASSERT_EQUAL_INT((int)avail, n);
    line[n] = '\0';
    TEST_ASSERT_EQUAL_STRING(
        "t=1234 addr=aabbccddee01 type=random rssi=-58 kind=rsp data=020106\n",
        line);

    n = VfsRead(wappA.vfs, adv, line, sizeof(line) - 1);
    TEST_ASSERT_GREATER_THAN_INT(0, n);
    line[n] = '\0';
    TEST_ASSERT_EQUAL_STRING(
        "t=1235 addr=aabbccddee02 type=public rssi=-72 kind=ext data=\n", line);

    /* Fill past CONFIG_WANTED_BLE_ADV_QUEUE: oldest items drop first. */
    for (int i = 0; i < CONFIG_WANTED_BLE_ADV_QUEUE + 3; i++) {
        uint8_t b = (uint8_t)i;
        BleOnAdvReport(PEER_C, WANTED_BLE_ADDR_PUBLIC, -50, BLE_ADV_IND, &b, 1);
    }
    BleOnAdvDropped();

    n = VfsRead(wappA.vfs, adv, line, sizeof(line) - 1);
    TEST_ASSERT_GREATER_THAN_INT(0, n);
    line[n] = '\0';
    assertContains(line, "kind=ind data=03\n");

    readText(&wappB, "/dev/ble/state", line, sizeof(line));
    assertContains(line, "adv_dropped=4\n");

    VfsClose(wappA.vfs, adv);
    VfsClose(wappA.vfs, ctl);
}

TEST(ble_scan, ExtendedReportOverLegacySize) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/ctl", VFS_O_WRONLY);
    int adv = VfsOpen(wappA.vfs, "/dev/ble/adv", VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_EQUAL_INT(10, VfsWrite(wappA.vfs, ctl, "scan start", 10));

    static uint8_t big[BLE_ADV_EXT_MAX];
    memset(big, 0x5A, sizeof(big));
    BleOnAdvReport(PEER_A, WANTED_BLE_ADDR_RANDOM, -60, BLE_ADV_EXT, big, 200);
    BleOnAdvReport(PEER_A, WANTED_BLE_ADDR_RANDOM, -60, BLE_ADV_EXT, big,
                   sizeof(big));

    static char line[2 * BLE_ADV_EXT_MAX + 128];
    int n = VfsRead(wappA.vfs, adv, line, sizeof(line) - 1);
    TEST_ASSERT_GREATER_THAN_INT(400, n);
    line[n] = '\0';
    assertContains(line, "kind=ext data=5a5a");
    n = VfsRead(wappA.vfs, adv, line, sizeof(line) - 1);
    TEST_ASSERT_GREATER_THAN_INT(2 * (int)BLE_ADV_EXT_MAX, n);

    readText(&wappB, "/dev/ble/state", line, sizeof(line));
    assertContains(line, "adv_dropped=0\n");
    VfsClose(wappA.vfs, adv);
    VfsClose(wappA.vfs, ctl);
}

TEST(ble_scan, ControllerResetRestartsTheScan) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctl);
    const char *cmd = "scan start active addr=aabbccddee01";
    TEST_ASSERT_EQUAL_INT((int)strlen(cmd),
                          VfsWrite(wappA.vfs, ctl, cmd, strlen(cmd)));
    TEST_ASSERT_EQUAL_INT(1, fake.scanStartCalls);

    BleOnControllerReady(false, 0, false);
    BleOnControllerReady(true, 2, true);
    TEST_ASSERT_EQUAL_INT(2, fake.scanStartCalls);
    TEST_ASSERT_TRUE(fake.lastScanActive);
    TEST_ASSERT_TRUE(fake.lastScanFilter.enabled);
    TEST_ASSERT_EQUAL_MEMORY(PEER_A, fake.lastScanFilter.addr, BLE_ADDR_LEN);

    /* A stopped scan stays stopped across a reset. */
    TEST_ASSERT_EQUAL_INT(9, VfsWrite(wappA.vfs, ctl, "scan stop", 9));
    BleOnControllerReady(false, 0, false);
    BleOnControllerReady(true, 2, true);
    TEST_ASSERT_EQUAL_INT(2, fake.scanStartCalls);
    VfsClose(wappA.vfs, ctl);
}
#endif

TEST_GROUP_RUNNER(ble_scan) {
#ifdef CONFIG_WANTED_BLE_SCAN
    RUN_TEST_CASE(ble_scan, GrantOwnershipAndCloseCleanup);
    RUN_TEST_CASE(ble_scan, CtlGrammarRestartAndControllerAbsent);
    RUN_TEST_CASE(ble_scan, ReportFormatPollSmallBufferAndOverflow);
    RUN_TEST_CASE(ble_scan, ExtendedReportOverLegacySize);
    RUN_TEST_CASE(ble_scan, ControllerResetRestartsTheScan);
#endif
}

/* ── Central role & GATT client ──────────────────────────────────────────── */

#ifdef CONFIG_WANTED_BLE_CENTRAL
typedef struct central_thr_arg_t {
    peer_vfs_t *p;
    int fd;
    const void *in;
    size_t inLen;
    void *out;
    size_t outCap;
    int rc;
} central_thr_arg_t;

static void *centralWriteThread(void *arg) {
    central_thr_arg_t *a = arg;
    a->rc = VfsWrite(a->p->vfs, a->fd, a->in, a->inLen);
    return NULL;
}

static void *centralReadThread(void *arg) {
    central_thr_arg_t *a = arg;
    a->rc = VfsRead(a->p->vfs, a->fd, a->out, a->outCap);
    return NULL;
}

static bool connAccepted;

static void hookConn23(void) { connAccepted = BleOnCentralConnected(23); }

static void hookConnTimedOut(void) { BleOnCentralConnectFailed("timeout"); }

static void hookDiscStd(void) {
    BleOnCentralMtu(247);

    static const wanted_ble_uuid_t svc16 = {false, 0x180d, {0}};
    static const wanted_ble_uuid_t svc128 = {
        true,
        0,
        {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb,
         0xcc, 0xdd, 0xee, 0xff}};
    static const wanted_ble_uuid_t chrA = {false, 0x2a37, {0}};
    static const wanted_ble_uuid_t chrB = {false, 0x2a38, {0}};
    static const wanted_ble_uuid_t chrC = {false, 0x2a39, {0}};
    static const wanted_ble_uuid_t chrD = {false, 0x2a3a, {0}};

    BleOnCentralDiscSvc(1, 20, &svc16);
    BleOnCentralDiscSvc(21, 30, &svc16);
    BleOnCentralDiscSvc(31, 40, &svc128);

    BleOnCentralDiscChr(1, 3, 4,
                        BLE_CENTRAL_PROP_BROADCAST | BLE_CENTRAL_PROP_READ |
                            BLE_CENTRAL_PROP_WRITE_NR | BLE_CENTRAL_PROP_WRITE |
                            BLE_CENTRAL_PROP_NOTIFY |
                            BLE_CENTRAL_PROP_INDICATE |
                            BLE_CENTRAL_PROP_AUTH_WRITE | BLE_CENTRAL_PROP_EXT,
                        &chrA);
    BleOnCentralDiscChr(1, 6, 7,
                        BLE_CENTRAL_PROP_READ | BLE_CENTRAL_PROP_NOTIFY, &chrA);
    BleOnCentralDiscChr(1, 9, 0, BLE_CENTRAL_PROP_WRITE, &chrA);
    BleOnCentralDiscChr(1, 11, 0, BLE_CENTRAL_PROP_READ, &chrB);
    BleOnCentralDiscChr(21, 23, 0, BLE_CENTRAL_PROP_WRITE_NR, &chrC);
    BleOnCentralDiscChr(31, 33, 34, BLE_CENTRAL_PROP_NOTIFY, &chrD);
    BleOnCentralDiscDone(0);
}

static void hookDiscFail(void) { BleOnCentralDiscDone(-EIO); }

static void hookReadHello(void) {
    BleOnCentralReadDone(0, 0, (const uint8_t *)"hello", 5);
}

static uint8_t nextAttErr;

static void hookReadAttErr(void) {
    BleOnCentralReadDone(0, nextAttErr, NULL, 0);
}

static void hookWriteOk(void) { BleOnCentralWriteDone(0, 0); }

static void connectStdCentral(void) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctl);
    const char *cmd = "connect aabbccddee02 random 5\n";
    fake.centralConnectHook = hookConn23;
    fake.gattcDiscHook = hookDiscStd;
    connAccepted = false;
    int rc = VfsWrite(wappA.vfs, ctl, cmd, strlen(cmd));
    fake.centralConnectHook = NULL;
    fake.gattcDiscHook = NULL;
    TEST_ASSERT_EQUAL_INT((int)strlen(cmd), rc);
    TEST_ASSERT_TRUE(connAccepted);
    VfsClose(wappA.vfs, ctl);
}

static bool dirHasEntry(peer_vfs_t *p, const char *path, const char *name) {
    int dfd = VfsOpen(p->vfs, path, VFS_O_RDONLY);
    if (dfd < 0)
        return false;
    uint8_t buf[1024];
    uint64_t cookie = 0;
    size_t used = 0;
    int rc = VfsReadDir(p->vfs, dfd, buf, sizeof(buf), &cookie, &used);
    VfsClose(p->vfs, dfd);
    if (rc < 0)
        return false;
    size_t off = 0;
    while (off < used) {
        vfs_dirent_t de;
        memcpy(&de, buf + off, sizeof(de));
        const char *en = (const char *)(buf + off + sizeof(de));
        if (de.d_namlen == strlen(name) && strncmp(en, name, de.d_namlen) == 0)
            return true;
        off += sizeof(de) + de.d_namlen;
    }
    return false;
}
#endif

TEST_GROUP(ble_central);

TEST_SETUP(ble_central) {
    resetEnv(true);
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
#ifdef CONFIG_WANTED_BLE_CENTRAL
    TEST_ASSERT_TRUE(attach(&wappA, "central"));
    TEST_ASSERT_TRUE(attach(&wappB, "central,gatt"));
#endif
}

TEST_TEAR_DOWN(ble_central) { resetEnv(false); }

#ifdef CONFIG_WANTED_BLE_CENTRAL
TEST(ble_central, GrantOwnershipAndCloseDisconnects) {
    peer_vfs_t plain = {0};
    TEST_ASSERT_TRUE(attach(&plain, "gatt"));
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, VfsOpen(plain.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY));
    detach(&plain);

    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble", "central"));
    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central", "ctl"));
    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central", "state"));
    TEST_ASSERT_FALSE(dirHasEntry(&wappA, "/dev/ble/central", "gatt"));

    int ctlA = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctlA);
    TEST_ASSERT_EQUAL_INT(
        -EBUSY, VfsOpen(wappB.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(
        -EBUSY, VfsOpen(wappB.vfs, "/dev/ble/central/state", VFS_O_RDONLY));
    VfsClose(wappA.vfs, ctlA);

    /* Opening and closing last fd triggers disconnect if active. */
    int ctlHold = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctlHold);
    connectStdCentral();
    TEST_ASSERT_EQUAL_INT(0, fake.centralDisconnectCalls);
    VfsClose(wappA.vfs, ctlHold);
    TEST_ASSERT_GREATER_THAN_INT(0, fake.centralDisconnectCalls);

    int ctlB = VfsOpen(wappB.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctlB);
    VfsClose(wappB.vfs, ctlB);
}

TEST(ble_central, ConnectGrammarNonblockTimeoutDiscFailAndMaxConns) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctl);
    TEST_ASSERT_EQUAL_INT(-EPERM, VfsRead(wappA.vfs, ctl, &ctl, 1));

    static const char *const bad[] = {
        "",
        "\n",
        "connect",
        "connect aabbccddee01",
        "connect aabbccddee01 bogus",
        "connect aabbccddee01 public 0",
        "connect aabbccddee01 public 61",
        "connect aabbccddee01 random 5 extra",
        "pair",
        "pair confirm",
        "passkey 12345",
        "passkey 1234567",
        "passkey abcdef",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_EQUAL_INT(-EINVAL,
                              VfsWrite(wappA.vfs, ctl, bad[i], strlen(bad[i])));
    }

    int ctlNb = VfsOpen(wappA.vfs, "/dev/ble/central/ctl",
                        VFS_O_WRONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_EQUAL_INT(
        -EAGAIN, VfsWrite(wappA.vfs, ctlNb, "connect aabbccddee02 public", 27));
    TEST_ASSERT_EQUAL_INT(0, fake.centralConnectCalls);
    VfsClose(wappA.vfs, ctlNb);

#if CONFIG_WANTED_BLE_MAX_CONNECTIONS == 1
    BleOnConnected(PEER_A);
    TEST_ASSERT_EQUAL_INT(
        -EBUSY, VfsWrite(wappA.vfs, ctl, "connect aabbccddee02 public", 27));
    BleOnDisconnected();
#endif

    /* Timeout waiting for connect. */
    const char *cmdTo = "connect aabbccddee02 public 5";
    central_thr_arg_t arg = {&wappA, ctl, cmdTo, strlen(cmdTo), NULL, 0, 0};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(0,
                          pthread_create(&th, NULL, centralWriteThread, &arg));
    while (fake.centralConnectCalls < 1)
        sched_yield();
    DummyClockAdvance(10 * SEC_NS);
    BleTick();
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(-ETIMEDOUT, arg.rc);
    TEST_ASSERT_EQUAL_INT(1, fake.centralDisconnectCalls);

    char stateBuf[320];
    readText(&wappA, "/dev/ble/central/state", stateBuf, sizeof(stateBuf));
    assertContains(stateBuf, "state=idle\n");
    assertContains(stateBuf, "conn_err=timeout\n");

    /* Discovery failure returns -EIO and tears down the tree. */
    fake.centralConnectHook = hookConn23;
    fake.gattcDiscHook = hookDiscFail;
    int discRc = VfsWrite(wappA.vfs, ctl, cmdTo, strlen(cmdTo));
    fake.centralConnectHook = NULL;
    fake.gattcDiscHook = NULL;
    TEST_ASSERT_EQUAL_INT(-EIO, discRc);
    readText(&wappA, "/dev/ble/central/state", stateBuf, sizeof(stateBuf));
    assertContains(stateBuf, "conn_err=discovery_failed\n");

    VfsClose(wappA.vfs, ctl);

    /* Keep owner alive across connect helper using ctl2. */
    int ctl2 = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();
    TEST_ASSERT_EQUAL_INT(
        -EISCONN, VfsWrite(wappA.vfs, ctl2, "connect aabbccddee03 public", 27));

    readText(&wappA, "/dev/ble/central/state", stateBuf, sizeof(stateBuf));
    assertContains(stateBuf, "state=ready\n");
    assertContains(stateBuf, "addr=aabbccddee02\n");
    assertContains(stateBuf, "addr_type=random\n");
    assertContains(stateBuf, "mtu=247\n");
    assertContains(stateBuf, "security=none\n");
    assertContains(stateBuf, "att_err=0\n");
    assertContains(stateBuf, "notify_dropped=0\n");
    VfsClose(wappA.vfs, ctl2);
}

TEST(ble_central, DiscoveryNamingPropsAndTree) {
    int hold = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();

    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central", "gatt"));
    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central/gatt", "180d"));
    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central/gatt", "180d.2"));
    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central/gatt",
                                 "00112233-4455-6677-8899-aabbccddeeff"));

    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central/gatt/180d", "2a37"));
    TEST_ASSERT_TRUE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d", "2a37.2"));
    TEST_ASSERT_TRUE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d", "2a37.3"));
    TEST_ASSERT_TRUE(dirHasEntry(&wappA, "/dev/ble/central/gatt/180d", "2a38"));

    char buf[128];
    readText(&wappA, "/dev/ble/central/gatt/180d/2a37/props", buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING(
        "broadcast read write_nr write notify indicate auth_write ext\n", buf);

    TEST_ASSERT_TRUE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d/2a37", "value"));
    TEST_ASSERT_TRUE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d/2a37", "cmd"));
    TEST_ASSERT_TRUE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d/2a37", "notify"));

    TEST_ASSERT_FALSE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d/2a38", "cmd"));
    TEST_ASSERT_FALSE(
        dirHasEntry(&wappA, "/dev/ble/central/gatt/180d/2a38", "notify"));
    TEST_ASSERT_EQUAL_INT(
        -EACCES, VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a38/value",
                         VFS_O_WRONLY));
    TEST_ASSERT_EQUAL_INT(
        -EACCES, VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37.3/value",
                         VFS_O_RDONLY));

    int cmdFd = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d.2/2a39/cmd",
                        VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, cmdFd);
    TEST_ASSERT_EQUAL_INT(-EPERM, VfsRead(wappA.vfs, cmdFd, buf, 4));
    VfsClose(wappA.vfs, cmdFd);
    VfsClose(wappA.vfs, hold);
}

TEST(ble_central, ValueReadWriteCmdNotifyAndAttErrors) {
    int hold = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();

    /* Small buffer returns -EINVAL and does not cache for the next read. */
    int valFd =
        VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/value", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, valFd);
    uint8_t rbuf[600];
    fake.gattcReadHook = hookReadHello;
    TEST_ASSERT_EQUAL_INT(-EINVAL, VfsRead(wappA.vfs, valFd, rbuf, 2));
    TEST_ASSERT_EQUAL_INT(5, VfsRead(wappA.vfs, valFd, rbuf, sizeof(rbuf)));
    TEST_ASSERT_EQUAL_INT(2, fake.gattcReadCalls);
    TEST_ASSERT_EQUAL_MEMORY("hello", rbuf, 5);
    fake.gattcReadHook = NULL;

    /* Write up to 512 B, >512 fails -EMSGSIZE. */
    uint8_t longBuf[513];
    memset(longBuf, 0xAB, sizeof(longBuf));
    TEST_ASSERT_EQUAL_INT(-EMSGSIZE, VfsWrite(wappA.vfs, valFd, longBuf, 513));
    fake.gattcWriteHook = hookWriteOk;
    TEST_ASSERT_EQUAL_INT(512, VfsWrite(wappA.vfs, valFd, longBuf, 512));
    fake.gattcWriteHook = NULL;
    TEST_ASSERT_EQUAL_size_t(512, fake.lastCentralWLen);

    /* ATT error mapping & att_err tracking. */
    static const uint8_t attCodes[] = {0x02, 0x05, 0x08, 0x0f, 0x0d, 0x0e};
    static const int attErrnos[] = {-EACCES, -EACCES,   -EACCES,
                                    -EACCES, -EMSGSIZE, -EIO};
    fake.gattcReadHook = hookReadAttErr;
    for (size_t i = 0; i < sizeof(attCodes); i++) {
        nextAttErr = attCodes[i];
        TEST_ASSERT_EQUAL_INT(attErrnos[i],
                              VfsRead(wappA.vfs, valFd, rbuf, sizeof(rbuf)));
    }
    fake.gattcReadHook = NULL;
    char st[320];
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "att_err=0x0e\n");

    /* cmd checks MTU - 3 (244) and propagates -EAGAIN on O_NONBLOCK. */
    int cmdFd = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d.2/2a39/cmd",
                        VFS_O_WRONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_EQUAL_INT(244, VfsWrite(wappA.vfs, cmdFd, longBuf, 244));
    TEST_ASSERT_EQUAL_INT(-EMSGSIZE, VfsWrite(wappA.vfs, cmdFd, longBuf, 245));
    fake.gattcWriteCmdRc = -EAGAIN;
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsWrite(wappA.vfs, cmdFd, longBuf, 4));
    fake.gattcWriteCmdRc = 0;
    VfsClose(wappA.vfs, cmdFd);

    /* notify prefers indicate when offered, EBUSY on 2nd open, queue overflow.
     */
    fake.autoSubOk = true;
    int subA = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/notify",
                       VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, subA);
    TEST_ASSERT_EQUAL_INT(4, fake.lastCentralHandle);
    TEST_ASSERT_EQUAL_INT(BLE_SUB_INDICATE, fake.lastSubMode);
    TEST_ASSERT_EQUAL_INT(
        -EBUSY, VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/notify",
                        VFS_O_RDONLY));

    int subB = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37.2/notify",
                       VFS_O_RDONLY | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, subB);
    TEST_ASSERT_EQUAL_INT(BLE_SUB_NOTIFY, fake.lastSubMode);

    uint32_t avail = 0;
    TEST_ASSERT_EQUAL_INT(0, VfsPoll(wappA.vfs, subB, &avail));
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsRead(wappA.vfs, subB, rbuf, 16));
    for (int i = 0; i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_QUEUE + 2; i++) {
        uint8_t b = (uint8_t)i;
        BleOnCentralNotify(6, &b, 1);
    }
    TEST_ASSERT_EQUAL_INT(VFS_POLL_IN, VfsPoll(wappA.vfs, subB, &avail));
    TEST_ASSERT_EQUAL_UINT32(1, avail);
    TEST_ASSERT_EQUAL_INT(1, VfsRead(wappA.vfs, subB, rbuf, 16));
    TEST_ASSERT_EQUAL_UINT8(2, rbuf[0]);
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "notify_dropped=2\n");

    VfsClose(wappA.vfs, subB);
    TEST_ASSERT_EQUAL_INT(BLE_SUB_NONE, fake.lastSubMode);
    VfsClose(wappA.vfs, subA);

    /* 30 s ATT timeout returns -ETIMEDOUT and disconnects. */
    central_thr_arg_t rarg = {&wappA, valFd, NULL, 0, rbuf, sizeof(rbuf), 0};
    pthread_t th;
    int callsBefore = fake.gattcReadCalls;
    TEST_ASSERT_EQUAL_INT(0,
                          pthread_create(&th, NULL, centralReadThread, &rarg));
    while (fake.gattcReadCalls <= callsBefore)
        sched_yield();
    DummyClockAdvance(30 * SEC_NS);
    BleTick();
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(-ETIMEDOUT, rarg.rc);
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "state=idle\n");
    assertContains(st, "conn_err=att_timeout\n");

    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsRead(wappA.vfs, valFd, rbuf, 16));
    VfsClose(wappA.vfs, valFd);
    VfsClose(wappA.vfs, hold);
}

TEST(ble_central, DisconnectClearsTreeAndPairingDoesNotAffectBonds) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();

    /* Start pairing: compare flow + 30 s timeout. */
    TEST_ASSERT_GREATER_THAN_INT(0, VfsWrite(wappA.vfs, ctl, "pair\n", 5));
    TEST_ASSERT_EQUAL_INT(1, fake.centralPairCalls);
    BleOnCentralPairCompare(123456);
    char st[320];
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pairing=compare 123456\n");

    TEST_ASSERT_GREATER_THAN_INT(0,
                                 VfsWrite(wappA.vfs, ctl, "pair confirm", 12));
    TEST_ASSERT_EQUAL_INT(1, fake.centralPairReplyCalls);
    TEST_ASSERT_TRUE(fake.lastCentralPairConfirm);
    BleOnCentralPairResult(true, BLE_CENTRAL_SEC_LESC, NULL);
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "security=lesc\n");
    assertContains(st, "pair_result=ok\n");

    /* Passkey flow. */
    TEST_ASSERT_GREATER_THAN_INT(0, VfsWrite(wappA.vfs, ctl, "pair", 4));
    BleOnCentralPairPasskey();
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pairing=passkey\n");
    TEST_ASSERT_GREATER_THAN_INT(
        0, VfsWrite(wappA.vfs, ctl, "passkey 042042\n", 15));
    TEST_ASSERT_EQUAL_UINT32(42042, fake.lastCentralPasskey);
    BleOnCentralPairResult(true, BLE_CENTRAL_SEC_AUTHENTICATED, NULL);
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "security=authenticated\n");

    /* Pairing timeout fails cleanly, and central pairings never add bonds. */
    TEST_ASSERT_GREATER_THAN_INT(0, VfsWrite(wappA.vfs, ctl, "pair", 4));
    BleOnCentralPairCompare(654321);
    DummyClockAdvance(30 * SEC_NS);
    BleTick();
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pair_result=failed timeout\n");
    TEST_ASSERT_NULL(strstr(st, "pairing="));
    readText(&wappB, "/dev/ble/peer/bonds", st, sizeof(st));
    TEST_ASSERT_EQUAL_STRING("", st);

    /* Open value & props before remote disconnect -> ENOTCONN, tree gone. */
    int valFd =
        VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/value", VFS_O_RDWR);
    int propsFd = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/props",
                          VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, valFd);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, propsFd);

    BleOnCentralDisconnected("remote_terminated");
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/props",
                         VFS_O_RDONLY));
    uint8_t b[8];
    uint32_t avail = 0;
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsRead(wappA.vfs, valFd, b, sizeof(b)));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, valFd, "x", 1));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsRead(wappA.vfs, propsFd, b, sizeof(b)));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsPoll(wappA.vfs, valFd, &avail));
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "state=idle\n");
    assertContains(st, "conn_err=remote_terminated\n");

    VfsClose(wappA.vfs, propsFd);
    VfsClose(wappA.vfs, valFd);
    VfsClose(wappA.vfs, ctl);
}

static void hookReadDisconnect(void) {
    BleOnCentralDisconnected("remote_terminated");
}

TEST(ble_central, FailedAttCallAfterDisconnectDoesNotWedge) {
    int hold = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();
    int valFd =
        VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/value", VFS_O_RDWR);
    uint8_t rbuf[16];

    /* The link drops while the backing call runs, which then fails. */
    fake.gattcReadHook = hookReadDisconnect;
    fake.gattcReadRc = -ENOTCONN;
    TEST_ASSERT_EQUAL_INT(-ENOTCONN,
                          VfsRead(wappA.vfs, valFd, rbuf, sizeof(rbuf)));
    VfsClose(wappA.vfs, valFd);

    fake.gattcReadHook = hookReadHello;
    fake.gattcReadRc = 0;
    connectStdCentral();
    valFd =
        VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37/value", VFS_O_RDWR);
    TEST_ASSERT_EQUAL_INT(5, VfsRead(wappA.vfs, valFd, rbuf, sizeof(rbuf)));
    fake.gattcReadHook = NULL;
    VfsClose(wappA.vfs, valFd);
    VfsClose(wappA.vfs, hold);
}

static void hookDiscPrompt(void) {
    BleOnCentralPairCompare(111222);
    hookDiscStd();
}

TEST(ble_central, PromptDuringDiscoveryAndTimeoutCancels) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    const char *cmd = "connect aabbccddee02 random 5";
    fake.centralConnectHook = hookConn23;
    fake.gattcDiscHook = hookDiscPrompt;
    TEST_ASSERT_EQUAL_INT((int)strlen(cmd),
                          VfsWrite(wappA.vfs, ctl, cmd, strlen(cmd)));
    fake.centralConnectHook = NULL;
    fake.gattcDiscHook = NULL;

    char st[320];
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pairing=compare 111222\n");
    TEST_ASSERT_GREATER_THAN_INT(0,
                                 VfsWrite(wappA.vfs, ctl, "pair confirm", 12));
    TEST_ASSERT_TRUE(fake.lastCentralPairConfirm);
    BleOnCentralPairResult(true, BLE_CENTRAL_SEC_LESC, NULL);

    /* An unanswered passkey times out, cancels, and keeps its reason. */
    TEST_ASSERT_GREATER_THAN_INT(0, VfsWrite(wappA.vfs, ctl, "pair", 4));
    BleOnCentralPairPasskey();
    DummyClockAdvance(30 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(1, fake.centralPairCancelCalls);
    TEST_ASSERT_EQUAL_INT(1, fake.centralPairReplyCalls);
    BleOnCentralPairResult(false, BLE_CENTRAL_SEC_NONE, "auth_failed");
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pair_result=failed timeout\n");
    assertContains(st, "security=lesc\n");
    VfsClose(wappA.vfs, ctl);
}

TEST(ble_central, NotifyQueuesComeFromAFixedPool) {
    int hold = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();
    fake.autoSubOk = true;
    static const char *const paths[] = {
        "/dev/ble/central/gatt/180d/2a37/notify",
        "/dev/ble/central/gatt/180d/2a37.2/notify",
        "/dev/ble/central/gatt/00112233-4455-6677-8899-aabbccddeeff/2a3a/"
        "notify",
    };
    int fds[3];
    int opened = 0;
    for (int round = 0; round < 2; round++) {
        opened = 0;
        for (int i = 0; i < 3; i++) {
            fds[i] = VfsOpen(wappA.vfs, paths[i], VFS_O_RDONLY);
            if (i < CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES) {
                TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fds[i]);
                opened++;
            } else {
                TEST_ASSERT_EQUAL_INT(-EMFILE, fds[i]);
            }
        }
        for (int i = 0; i < opened; i++)
            VfsClose(wappA.vfs, fds[i]);
    }
    VfsClose(wappA.vfs, hold);
}

TEST(ble_central, StackTimeoutAndLateConnection) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, ctl);
    const char *cmd = "connect aabbccddee02 public 5";
    char st[320];

    /* The stack's own connect timeout reads as the core's. */
    fake.centralConnectHook = hookConnTimedOut;
    TEST_ASSERT_EQUAL_INT(-ETIMEDOUT,
                          VfsWrite(wappA.vfs, ctl, cmd, strlen(cmd)));
    fake.centralConnectHook = NULL;
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "conn_err=timeout\n");

    /* A link that forms after the core gave up is refused. */
    central_thr_arg_t arg = {&wappA, ctl, cmd, strlen(cmd), NULL, 0, 0};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(0,
                          pthread_create(&th, NULL, centralWriteThread, &arg));
    while (fake.centralConnectCalls < 2)
        sched_yield();
    DummyClockAdvance(10 * SEC_NS);
    BleTick();
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(-ETIMEDOUT, arg.rc);
    TEST_ASSERT_FALSE(BleOnCentralConnected(23));
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "state=idle\n");
    VfsClose(wappA.vfs, ctl);
}

TEST(ble_central, DisplayPromptShowsThePasskey) {
    int ctl = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();
    TEST_ASSERT_GREATER_THAN_INT(0, VfsWrite(wappA.vfs, ctl, "pair", 4));
    BleOnCentralPairDisplay(4321);
    char st[320];
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pairing=display 004321\n");
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          VfsWrite(wappA.vfs, ctl, "pair confirm", 12));
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          VfsWrite(wappA.vfs, ctl, "passkey 004321", 14));
    DummyClockAdvance(30 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(1, fake.centralPairCancelCalls);
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "pair_result=failed timeout\n");
    VfsClose(wappA.vfs, ctl);
}

TEST(ble_central, ClosedNotifyHoldsTheAttSlotUntilAnswered) {
    int hold = VfsOpen(wappA.vfs, "/dev/ble/central/ctl", VFS_O_WRONLY);
    connectStdCentral();
    fake.autoSubOk = true;
    int sub = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a37.2/notify",
                      VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, sub);
    int subCalls = fake.gattcSubCalls;
    fake.holdSubNone = true;
    VfsClose(wappA.vfs, sub);
    TEST_ASSERT_EQUAL_INT(subCalls + 1, fake.gattcSubCalls);
    TEST_ASSERT_EQUAL_INT(BLE_SUB_NONE, fake.lastSubMode);

    char st[320];
    readText(&wappA, "/dev/ble/central/state", st, sizeof(st));
    assertContains(st, "state=ready\n");

    /* The next request waits for the unsubscribe's answer. */
    int valFd = VfsOpen(wappA.vfs, "/dev/ble/central/gatt/180d/2a38/value",
                        VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, valFd);
    uint8_t rbuf[16];
    fake.gattcReadHook = hookReadHello;
    int readsBefore = fake.gattcReadCalls;
    central_thr_arg_t rarg = {&wappA, valFd, NULL, 0, rbuf, sizeof(rbuf), 0};
    pthread_t th;
    TEST_ASSERT_EQUAL_INT(0,
                          pthread_create(&th, NULL, centralReadThread, &rarg));
    for (int i = 0; i < 50; i++)
        usleep(1000);
    TEST_ASSERT_EQUAL_INT(readsBefore, fake.gattcReadCalls);
    BleOnCentralSubscribeDone(0, 0);
    pthread_join(th, NULL);
    TEST_ASSERT_EQUAL_INT(5, rarg.rc);
    TEST_ASSERT_EQUAL_MEMORY("hello", rbuf, 5);
    fake.gattcReadHook = NULL;
    fake.holdSubNone = false;
    VfsClose(wappA.vfs, valFd);
    VfsClose(wappA.vfs, hold);
}
#endif

TEST_GROUP_RUNNER(ble_central) {
#ifdef CONFIG_WANTED_BLE_CENTRAL
    RUN_TEST_CASE(ble_central, GrantOwnershipAndCloseDisconnects);
    RUN_TEST_CASE(ble_central,
                  ConnectGrammarNonblockTimeoutDiscFailAndMaxConns);
    RUN_TEST_CASE(ble_central, DiscoveryNamingPropsAndTree);
    RUN_TEST_CASE(ble_central, ValueReadWriteCmdNotifyAndAttErrors);
    RUN_TEST_CASE(ble_central,
                  DisconnectClearsTreeAndPairingDoesNotAffectBonds);
    RUN_TEST_CASE(ble_central, FailedAttCallAfterDisconnectDoesNotWedge);
    RUN_TEST_CASE(ble_central, PromptDuringDiscoveryAndTimeoutCancels);
    RUN_TEST_CASE(ble_central, NotifyQueuesComeFromAFixedPool);
    RUN_TEST_CASE(ble_central, StackTimeoutAndLateConnection);
    RUN_TEST_CASE(ble_central, DisplayPromptShowsThePasskey);
    RUN_TEST_CASE(ble_central, ClosedNotifyHoldsTheAttSlotUntilAnswered);
#endif
}

/* ── L2CAP channels ──────────────────────────────────────────────────────── */

#ifdef CONFIG_WANTED_BLE_L2CAP
static const ble_l2cap_chan_t stdChans[] = {
    {"live", 0x0083, BLE_SEC_BONDED, 512},
    {"bulk", 0x0085, BLE_SEC_BONDED, 0},
};

#define CH_LIVE 0
#define CH_BULK 1

TEST_GROUP(ble_l2cap);

TEST_SETUP(ble_l2cap) {
    resetEnv(true);
    TEST_ASSERT_EQUAL_INT(0, BleRegisterL2cap(stdChans, 2));
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
    BleOnConnected(PEER_A);
    TEST_ASSERT_TRUE(attach(&wappA, "gatt,l2cap"));
}
TEST_TEAR_DOWN(ble_l2cap) { resetEnv(false); }

TEST(ble_l2cap, RegistrationRules) {
    BleReset();
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(NULL, 1));
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(stdChans, 0));
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(stdChans, 8));

    ble_l2cap_chan_t c[2] = {stdChans[0], stdChans[1]};
    c[0].name = "bad name";
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 1));
    c[0] = stdChans[0];
    c[0].psm = 0x0023;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 1));
    c[0].psm = 0x007F;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 1));
    c[0].psm = 0x0100;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 1));
    c[0] = stdChans[0];
    c[0].maxSdu = BLE_L2CAP_SDU_MIN - 1;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 1));
    c[0] = stdChans[0];
    c[1] = stdChans[0];
    c[1].psm = 0x0085;
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 2));
    c[1] = stdChans[1];
    c[1].name = "live";
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 2));
    c[1] = stdChans[0];
    TEST_ASSERT_EQUAL_INT(-EINVAL, BleRegisterL2cap(c, 2));
    TEST_ASSERT_EQUAL_INT(0, BleRegisterL2cap(stdChans, 2));
}

TEST(ble_l2cap, GrantNeedsRegisteredChannelsAndTreeIsGated) {
    TEST_ASSERT_EQUAL_INT(2, fake.l2capListenCalls);
    TEST_ASSERT_EQUAL_UINT8(CH_BULK, fake.lastListenChan);
    TEST_ASSERT_EQUAL_UINT16(0x0085, fake.lastListenPsm);
    TEST_ASSERT_EQUAL_UINT16(BLE_L2CAP_SDU_DEFAULT, fake.lastListenMtu);
    TEST_ASSERT_EQUAL_INT(BLE_SEC_BONDED, fake.lastListenSec);

    int fd = VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    VfsClose(wappA.vfs, fd);
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, VfsOpen(wappA.vfs, "/dev/ble/l2cap/nope", VFS_O_RDWR));
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, VfsOpen(wappA.vfs, "/dev/ble/l2cap/live/x", VFS_O_RDWR));

    detach(&wappB);
    TEST_ASSERT_TRUE(attach(&wappB, "gatt"));
    TEST_ASSERT_EQUAL_INT(
        -ENOENT, VfsOpen(wappB.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR));
    detach(&wappB);

    BleReset();
    TEST_ASSERT_NULL(VfsBleInit(NULL, "l2cap"));
    TEST_ASSERT_EQUAL_INT(ENODEV, errno);
}

TEST(ble_l2cap, ChannelWithoutOwnerOrAlreadyOpenIsRefused) {
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_FALSE(BleOnL2capOpened(7, 512));

    int fd = VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_BULK, 512));
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, ReadsWholeSdusInOrderAndKeepsThemOnSmallBuffer) {
    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    uint8_t buf[64];
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));

    TEST_ASSERT_EQUAL_INT(0,
                          BleOnL2capData(CH_LIVE, (const uint8_t *)"one", 3));
    TEST_ASSERT_EQUAL_INT(0,
                          BleOnL2capData(CH_LIVE, (const uint8_t *)"three", 5));
    uint32_t avail = 0;
    TEST_ASSERT_EQUAL_INT(VFS_POLL_IN | VFS_POLL_OUT,
                          VfsPoll(wappA.vfs, fd, &avail));
    TEST_ASSERT_EQUAL_UINT32(3, avail);

    uint8_t small[2];
    TEST_ASSERT_EQUAL_INT(-EINVAL,
                          VfsRead(wappA.vfs, fd, small, sizeof(small)));
    TEST_ASSERT_EQUAL_INT(3, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_MEMORY("one", buf, 3);
    TEST_ASSERT_EQUAL_INT(5, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_MEMORY("three", buf, 5);
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, FullQueueHoldsTheSenderBackUntilARead) {
    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));

    uint8_t sdu[512];
    memset(sdu, 'x', sizeof(sdu));
    for (int i = 0; i < CONFIG_WANTED_BLE_L2CAP_RX_SDUS; i++)
        TEST_ASSERT_EQUAL_INT(0, BleOnL2capData(CH_LIVE, sdu, sizeof(sdu)));
    TEST_ASSERT_EQUAL_INT(-EAGAIN, BleOnL2capData(CH_LIVE, sdu, sizeof(sdu)));
    TEST_ASSERT_EQUAL_INT(-EMSGSIZE, BleOnL2capData(CH_LIVE, sdu, 513));
    TEST_ASSERT_EQUAL_INT(0, fake.l2capRxReadyCalls);

    uint8_t buf[512];
    TEST_ASSERT_EQUAL_INT(512, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(1, fake.l2capRxReadyCalls);
    TEST_ASSERT_EQUAL_INT(0, BleOnL2capData(CH_LIVE, sdu, sizeof(sdu)));

    /* A read that finds nothing stalled does not ask for a redelivery. */
    while (VfsRead(wappA.vfs, fd, buf, sizeof(buf)) > 0) {
    }
    TEST_ASSERT_EQUAL_INT(1, fake.l2capRxReadyCalls);
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, SmallSdusQueueUpToTheItemLimitWithoutAHold) {
    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));

    /* A held SDU gets no receive buffer, so a burst of small SDUs that fills
     * no byte budget must never be held back. */
    for (int i = 0; i < CONFIG_WANTED_BLE_L2CAP_RX_ITEMS; i++)
        TEST_ASSERT_EQUAL_INT(
            0, BleOnL2capData(CH_LIVE, (const uint8_t *)"abcde", 5));
    TEST_ASSERT_EQUAL_INT(-EAGAIN,
                          BleOnL2capData(CH_LIVE, (const uint8_t *)"abcde", 5));

    uint8_t buf[512];
    TEST_ASSERT_EQUAL_INT(5, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(1, fake.l2capRxReadyCalls);
    TEST_ASSERT_EQUAL_INT(0,
                          BleOnL2capData(CH_LIVE, (const uint8_t *)"abcde", 5));
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, WriteSendsOneSduAndChecksLimitsAndState) {
    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);

    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fd, "hi", 2));
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 256));

    TEST_ASSERT_EQUAL_INT(2, VfsWrite(wappA.vfs, fd, "hi", 2));
    TEST_ASSERT_EQUAL_UINT8(CH_LIVE, fake.lastL2capChan);
    TEST_ASSERT_EQUAL_UINT32(2, (uint32_t)fake.lastL2capLen);
    TEST_ASSERT_EQUAL_MEMORY("hi", fake.lastL2capData, 2);

    /* The central's SDU size bounds a write below the registered maximum. */
    uint8_t big[300] = {0};
    TEST_ASSERT_EQUAL_INT(-EMSGSIZE, VfsWrite(wappA.vfs, fd, big, 257));
    TEST_ASSERT_EQUAL_INT(256, VfsWrite(wappA.vfs, fd, big, 256));

    fake.l2capSendRc = -EAGAIN;
    TEST_ASSERT_EQUAL_INT(-EAGAIN, VfsWrite(wappA.vfs, fd, "hi", 2));
    fake.l2capSendRc = 0;
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, LinkDropEndsTheChannelButKeepsQueuedData) {
    int fd =
        VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR | VFS_O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0,
                          BleOnL2capData(CH_LIVE, (const uint8_t *)"last", 4));

    BleOnDisconnected();
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fd, "hi", 2));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN,
                          BleOnL2capData(CH_LIVE, (const uint8_t *)"x", 1));
    uint8_t buf[16];
    TEST_ASSERT_EQUAL_INT(4, VfsRead(wappA.vfs, fd, buf, sizeof(buf)));

    BleOnConnected(PEER_A);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    BleOnL2capClosed(CH_LIVE);
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, VfsWrite(wappA.vfs, fd, "hi", 2));
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, ChannelsHaveOneOwnerEachAndReleaseDisconnects) {
    int fdLive = VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdLive);

    TEST_ASSERT_TRUE(attach(&wappB, "l2cap"));
    TEST_ASSERT_EQUAL_INT(
        -EBUSY, VfsOpen(wappB.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR));
    int fdBulk = VfsOpen(wappB.vfs, "/dev/ble/l2cap/bulk", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdBulk);

    /* The owner's second descriptor keeps the channel until both close. */
    int fdLive2 = VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdLive2);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    VfsClose(wappA.vfs, fdLive);
    TEST_ASSERT_EQUAL_INT(0, fake.l2capDiscCalls);
    VfsClose(wappA.vfs, fdLive2);
    TEST_ASSERT_EQUAL_INT(1, fake.l2capDiscCalls);
    TEST_ASSERT_EQUAL_UINT8(CH_LIVE, fake.lastDiscChan);
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));

    int fdAgain = VfsOpen(wappB.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fdAgain);
    VfsClose(wappB.vfs, fdAgain);
    VfsClose(wappB.vfs, fdBulk);
    detach(&wappB);
}

TEST(ble_l2cap, DestroyedDriverReleasesItsChannels) {
    int fd = VfsOpen(wappA.vfs, "/dev/ble/l2cap/bulk", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_BULK, 512));
    detach(&wappA);
    TEST_ASSERT_EQUAL_INT(1, fake.l2capDiscCalls);
    TEST_ASSERT_EQUAL_UINT8(CH_BULK, fake.lastDiscChan);
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_BULK, 512));
}

static bool hasBytes(const uint8_t *hay, size_t len, const char *needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= len; i++) {
        if (memcmp(hay + i, needle, n) == 0)
            return true;
    }
    return false;
}

TEST(ble_l2cap, DirectoryListsTheChannels) {
    int fd = VfsOpen(wappA.vfs, "/dev/ble/l2cap", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    uint8_t dir[256];
    size_t used = 0;
    uint64_t cookie = 0;
    TEST_ASSERT_EQUAL_INT(
        0, VfsReadDir(wappA.vfs, fd, dir, sizeof(dir), &cookie, &used));
    TEST_ASSERT_GREATER_THAN_UINT32(0, (uint32_t)used);
    TEST_ASSERT_TRUE(hasBytes(dir, used, "live"));
    TEST_ASSERT_TRUE(hasBytes(dir, used, "bulk"));
    VfsClose(wappA.vfs, fd);
}

TEST(ble_l2cap, AdvertisingStartsWithoutGattTable) {
    resetEnv(false);
    TEST_ASSERT_EQUAL_INT(0, BleRegisterL2cap(stdChans, 2));
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
    TEST_ASSERT_TRUE(attach(&wappA, "l2cap"));
    TEST_ASSERT_GREATER_THAN_INT(0, ctlWrite(&wappA, "pair open\n"));
    TEST_ASSERT_EQUAL_INT(BLE_PEER_ADVERTISING, BlePeerState());
    TEST_ASSERT_EQUAL_INT(1, fake.advStartCalls);
}
#endif

TEST_GROUP_RUNNER(ble_l2cap) {
#ifdef CONFIG_WANTED_BLE_L2CAP
    RUN_TEST_CASE(ble_l2cap, RegistrationRules);
    RUN_TEST_CASE(ble_l2cap, GrantNeedsRegisteredChannelsAndTreeIsGated);
    RUN_TEST_CASE(ble_l2cap, ChannelWithoutOwnerOrAlreadyOpenIsRefused);
    RUN_TEST_CASE(ble_l2cap, ReadsWholeSdusInOrderAndKeepsThemOnSmallBuffer);
    RUN_TEST_CASE(ble_l2cap, FullQueueHoldsTheSenderBackUntilARead);
    RUN_TEST_CASE(ble_l2cap, SmallSdusQueueUpToTheItemLimitWithoutAHold);
    RUN_TEST_CASE(ble_l2cap, WriteSendsOneSduAndChecksLimitsAndState);
    RUN_TEST_CASE(ble_l2cap, LinkDropEndsTheChannelButKeepsQueuedData);
    RUN_TEST_CASE(ble_l2cap, ChannelsHaveOneOwnerEachAndReleaseDisconnects);
    RUN_TEST_CASE(ble_l2cap, DestroyedDriverReleasesItsChannels);
    RUN_TEST_CASE(ble_l2cap, DirectoryListsTheChannels);
    RUN_TEST_CASE(ble_l2cap, AdvertisingStartsWithoutGattTable);
#endif
}

/* ── ble:// sockets ──────────────────────────────────────────────────────── */

#if defined(CONFIG_WANTED_BLE_L2CAP) && defined(CONFIG_WANTED_VFS_SOCKET) &&   \
    defined(CONFIG_WANTED_VFS_SOCKET_LISTEN)
static vfs_driver_t *sock;

TEST_GROUP(ble_socket);

TEST_SETUP(ble_socket) {
    resetEnv(true);
    sock = NULL;
    TEST_ASSERT_EQUAL_INT(0, BleRegisterL2cap(stdChans, 2));
    TEST_ASSERT_EQUAL_INT(0, BleBoot());
    BleOnControllerReady(true, 1, false);
    BleOnConnected(PEER_A);
}

TEST_TEAR_DOWN(ble_socket) {
    if (sock != NULL)
        sock->Destroy(sock);
    sock = NULL;
    resetEnv(false);
}

static int sockOpen(vfs_oflags_t flags) {
    return sock->Open(sock->ctx, "", flags);
}

static int sockRead(int fd, void *buf, size_t n) {
    return sock->SockRecv(sock->ctx, fd, buf, n, 0, NULL);
}

static int sockWrite(int fd, const void *buf, size_t n) {
    return sock->SockSend(sock->ctx, fd, buf, n, 0);
}

static void pushSdu(uint8_t chan, const char *s) {
    TEST_ASSERT_EQUAL_INT(0,
                          BleOnL2capData(chan, (const uint8_t *)s, strlen(s)));
}

TEST(ble_socket, AddressAndLimitsAreChecked) {
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://"));
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live:1"));
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live/x"));
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://nope"));
    TEST_ASSERT_EQUAL_INT(ENOENT, errno);
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live;role=listen;max_conns=2"));
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live;role=listen;backlog=2"));
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live;backlog=1"));

    sock = VfsSocketInit(NULL, "ble://live;role=listen;backlog=1;max_conns=1");
    TEST_ASSERT_NOT_NULL(sock);
    TEST_ASSERT_EQUAL_UINT8(VFS_FILETYPE_SOCKET_STREAM, sock->filetype);
}

TEST(ble_socket, OneViewHoldsAChannelAtATime) {
    sock = VfsSocketInit(NULL, "ble://live;role=listen");
    TEST_ASSERT_NOT_NULL(sock);
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live"));
    TEST_ASSERT_EQUAL_INT(EBUSY, errno);

    TEST_ASSERT_TRUE(attach(&wappA, "l2cap"));
    TEST_ASSERT_EQUAL_INT(
        -EBUSY, VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR));
    int fd = VfsOpen(wappA.vfs, "/dev/ble/l2cap/bulk", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    VfsClose(wappA.vfs, fd);

    sock->Destroy(sock);
    sock = NULL;
    fd = VfsOpen(wappA.vfs, "/dev/ble/l2cap/live", VFS_O_RDWR);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_NULL(VfsSocketInit(NULL, "ble://live"));
    TEST_ASSERT_EQUAL_INT(EBUSY, errno);
    VfsClose(wappA.vfs, fd);
}

TEST(ble_socket, ListenerAcceptsOneChannelAndRefusesWithoutOwner) {
    sock = VfsSocketInit(NULL, "ble://live;role=listen");
    TEST_ASSERT_NOT_NULL(sock);
    /* The entry exists but no listener is open. */
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));

    int self = sockOpen(VFS_O_NONBLOCK);
    TEST_ASSERT_EQUAL_INT(0, self);
    uint32_t avail = 0;
    TEST_ASSERT_EQUAL_INT(0, sock->Poll(sock->ctx, self, &avail));
    int fd = -1;
    TEST_ASSERT_EQUAL_INT(-EAGAIN, sock->SockAccept(sock->ctx, self, 0, &fd));

    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(VFS_POLL_IN, sock->Poll(sock->ctx, self, &avail));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));
    TEST_ASSERT_GREATER_OR_EQUAL_INT(1, fd);
    TEST_ASSERT_EQUAL_INT(0, sock->Poll(sock->ctx, self, &avail));
    TEST_ASSERT_EQUAL_INT(-ENFILE, sock->SockAccept(sock->ctx, self, 0, &fd));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, sockRead(self, &avail, 1));

    /* While a connection is held, a second channel is refused, also after
     * the central closed the first. */
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));
    BleOnL2capClosed(CH_LIVE);
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));

    TEST_ASSERT_EQUAL_INT(0, sock->Close(sock->ctx, fd));
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
}

TEST(ble_socket, ReadIsAStreamAcrossSdus) {
    sock = VfsSocketInit(NULL, "ble://live;role=listen");
    int self = sockOpen(VFS_O_NONBLOCK);
    int fd = -1;
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));

    uint8_t buf[16];
    TEST_ASSERT_EQUAL_INT(-EAGAIN, sockRead(fd, buf, sizeof(buf)));
    pushSdu(CH_LIVE, "ab");
    pushSdu(CH_LIVE, "cde");
    TEST_ASSERT_EQUAL_INT(4, sockRead(fd, buf, 4));
    TEST_ASSERT_EQUAL_MEMORY("abcd", buf, 4);
    uint32_t avail = 0;
    TEST_ASSERT_EQUAL_INT(VFS_POLL_IN | VFS_POLL_OUT,
                          sock->Poll(sock->ctx, fd, &avail));
    TEST_ASSERT_EQUAL_UINT32(1, avail);
    TEST_ASSERT_EQUAL_INT(1, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_MEMORY("e", buf, 1);
    TEST_ASSERT_EQUAL_INT(-EAGAIN, sockRead(fd, buf, sizeof(buf)));

    /* A freed queue wakes the backing that held an SDU back. */
    uint8_t sdu[512];
    memset(sdu, 'x', sizeof(sdu));
    for (int i = 0; i < CONFIG_WANTED_BLE_L2CAP_RX_SDUS; i++)
        TEST_ASSERT_EQUAL_INT(0, BleOnL2capData(CH_LIVE, sdu, sizeof(sdu)));
    TEST_ASSERT_EQUAL_INT(-EAGAIN, BleOnL2capData(CH_LIVE, sdu, sizeof(sdu)));
    TEST_ASSERT_EQUAL_INT(0, fake.l2capRxReadyCalls);
    TEST_ASSERT_EQUAL_INT(16, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(1, fake.l2capRxReadyCalls);
    uint8_t rest[1024];
    TEST_ASSERT_EQUAL_INT((int)(CONFIG_WANTED_BLE_L2CAP_RX_SDUS * 512 - 16),
                          sockRead(fd, rest, sizeof(rest)));
    TEST_ASSERT_EQUAL_INT(1, fake.l2capRxReadyCalls);
    TEST_ASSERT_EQUAL_INT(0, BleOnL2capData(CH_LIVE, sdu, sizeof(sdu)));
}

TEST(ble_socket, WriteSegmentsIntoSdusAndStopsAtEnd) {
    sock = VfsSocketInit(NULL, "ble://live;role=listen");
    int self = sockOpen(VFS_O_NONBLOCK);
    int fd = -1;
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 256));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));

    uint8_t data[600];
    memset(data, 7, sizeof(data));
    TEST_ASSERT_EQUAL_INT(600, sockWrite(fd, data, sizeof(data)));
    TEST_ASSERT_EQUAL_INT(3, fake.l2capSendCalls);
    TEST_ASSERT_EQUAL_UINT32(88, (uint32_t)fake.lastL2capLen);

    fake.l2capSendRc = -EAGAIN;
    TEST_ASSERT_EQUAL_INT(-EAGAIN, sockWrite(fd, data, 10));
    fake.l2capSendRc = 0;

    BleOnL2capClosed(CH_LIVE);
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, sockWrite(fd, data, 10));
}

TEST(ble_socket, EndOfFileFollowsBufferedBytes) {
    sock = VfsSocketInit(NULL, "ble://live;role=listen");
    int self = sockOpen(VFS_O_NONBLOCK);
    int fd = -1;
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));
    pushSdu(CH_LIVE, "tail");

    BleOnL2capClosed(CH_LIVE);
    uint8_t buf[16];
    int mask = sock->Poll(sock->ctx, fd, (uint32_t[1]){0});
    TEST_ASSERT_TRUE(mask & VFS_POLL_HUP);
    TEST_ASSERT_EQUAL_INT(4, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(0, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(0, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(-ENOTCONN, sockWrite(fd, "x", 1));

    /* A link drop ends it the same way. */
    TEST_ASSERT_EQUAL_INT(0, sock->Close(sock->ctx, fd));
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));
    BleOnDisconnected();
    TEST_ASSERT_EQUAL_INT(0, sockRead(fd, buf, sizeof(buf)));
}

TEST(ble_socket, ClosingTheConnectionDisconnectsThatChannelOnly) {
    sock = VfsSocketInit(NULL, "ble://live;role=listen");
    int self = sockOpen(VFS_O_NONBLOCK);
    int fd = -1;
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));

    TEST_ASSERT_EQUAL_INT(0, sock->Close(sock->ctx, fd));
    TEST_ASSERT_EQUAL_INT(1, fake.l2capDiscCalls);
    TEST_ASSERT_EQUAL_UINT8(CH_LIVE, fake.lastDiscChan);
    TEST_ASSERT_EQUAL_INT(0, fake.disconnectCalls);

    /* Closing the listener takes an accepted connection with it. */
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &fd));
    TEST_ASSERT_EQUAL_INT(0, sock->Close(sock->ctx, self));
    TEST_ASSERT_EQUAL_INT(2, fake.l2capDiscCalls);
    TEST_ASSERT_FALSE(BleOnL2capOpened(CH_LIVE, 512));
}

TEST(ble_socket, ConnectEntryClaimsAChannelTheCentralOpened) {
    sock = VfsSocketInit(NULL, "ble://live");
    TEST_ASSERT_NOT_NULL(sock);
    int fd = sockOpen(VFS_O_NONBLOCK);
    uint8_t buf[8];
    TEST_ASSERT_EQUAL_INT(-ECONNREFUSED, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(-ECONNREFUSED,
                          sock->Poll(sock->ctx, fd, (uint32_t[1]){0}));

    /* A running connect entry accepts the channel before any I/O. */
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    pushSdu(CH_LIVE, "hi");
    TEST_ASSERT_EQUAL_INT(2, sockRead(fd, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_INT(1, sockWrite(fd, "x", 1));

    TEST_ASSERT_EQUAL_INT(0, sock->Close(sock->ctx, fd));
    TEST_ASSERT_EQUAL_INT(1, fake.l2capDiscCalls);
    fd = sockOpen(VFS_O_NONBLOCK);
    TEST_ASSERT_EQUAL_INT(-ECONNREFUSED, sockRead(fd, buf, sizeof(buf)));
}

TEST(ble_socket, ProcNetReportsTheEntryAsBle) {
    vfs_ctx_t vfs = VfsInit();
    ProcFs_RegisterDir(vfs, "net", &NetProcDirOps, false);
    vfs_driver_t *drv = VfsSocketInit(NULL, "ble://live;role=listen");
    TEST_ASSERT_NOT_NULL(drv);
    TEST_ASSERT_EQUAL_INT(0, VfsBleSocketConnected(drv));
    sock = drv;
    NetFs_Register(vfs, "ctrl", drv);

    char buf[64] = {0};
    int fd = VfsOpen(vfs, "/proc/net/ctrl", VFS_O_RDONLY);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_GREATER_THAN_INT(0, VfsRead(vfs, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING("connected:\t0\ntype:\tble\n", buf);
    VfsClose(vfs, fd);

    int self = sockOpen(VFS_O_NONBLOCK);
    int conn = -1;
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(0, sock->SockAccept(sock->ctx, self, 0, &conn));
    TEST_ASSERT_EQUAL_INT(1, VfsBleSocketConnected(drv));
    fd = VfsOpen(vfs, "/proc/net/ctrl", VFS_O_RDONLY);
    memset(buf, 0, sizeof(buf));
    TEST_ASSERT_GREATER_THAN_INT(0, VfsRead(vfs, fd, buf, sizeof(buf) - 1));
    TEST_ASSERT_EQUAL_STRING("connected:\t1\ntype:\tble\n", buf);
    VfsClose(vfs, fd);

    sock = NULL; /* the VFS owns the driver now */
    VfsDestroy(&vfs);
}

TEST(ble_socket, UnclaimedChannelIsDisconnectedAfterThirtySeconds) {
    sock = VfsSocketInit(NULL, "ble://live");
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    DummyClockAdvance(29 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(0, fake.l2capDiscCalls);
    DummyClockAdvance(2 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(1, fake.l2capDiscCalls);
    TEST_ASSERT_EQUAL_UINT8(CH_LIVE, fake.lastDiscChan);

    /* A claimed channel is not subject to the hold. */
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    int fd = sockOpen(VFS_O_NONBLOCK);
    uint8_t buf[4];
    TEST_ASSERT_EQUAL_INT(-EAGAIN, sockRead(fd, buf, sizeof(buf)));
    DummyClockAdvance(60 * SEC_NS);
    BleTick();
    TEST_ASSERT_EQUAL_INT(1, fake.l2capDiscCalls);
}

TEST(ble_socket, DestroyingSocketAfterBlockingWriteClearsWaiter) {
    sock = VfsSocketInit(NULL, "ble://live");
    TEST_ASSERT_NOT_NULL(sock);
    plat_ready_t *ready = PlatformReadyNew();
    TEST_ASSERT_NOT_NULL(ready);
    sock->SetReady(sock->ctx, ready);

    int fd = sockOpen(0);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, fd);
    TEST_ASSERT_TRUE(BleOnL2capOpened(CH_LIVE, 512));
    TEST_ASSERT_EQUAL_INT(2, sockWrite(fd, "hi", 2));

    sock->Destroy(sock);
    sock = NULL;
    (void)PlatformReadyWait(ready, 0);
    BleOnTxAvailable();
    TEST_ASSERT_EQUAL_INT(-ETIMEDOUT, PlatformReadyWait(ready, 0));
    PlatformReadyFree(ready);
}
#endif

TEST_GROUP_RUNNER(ble_socket) {
#if defined(CONFIG_WANTED_BLE_L2CAP) && defined(CONFIG_WANTED_VFS_SOCKET) &&   \
    defined(CONFIG_WANTED_VFS_SOCKET_LISTEN)
    RUN_TEST_CASE(ble_socket, AddressAndLimitsAreChecked);
    RUN_TEST_CASE(ble_socket, OneViewHoldsAChannelAtATime);
    RUN_TEST_CASE(ble_socket, ListenerAcceptsOneChannelAndRefusesWithoutOwner);
    RUN_TEST_CASE(ble_socket, ReadIsAStreamAcrossSdus);
    RUN_TEST_CASE(ble_socket, WriteSegmentsIntoSdusAndStopsAtEnd);
    RUN_TEST_CASE(ble_socket, EndOfFileFollowsBufferedBytes);
    RUN_TEST_CASE(ble_socket, ClosingTheConnectionDisconnectsThatChannelOnly);
    RUN_TEST_CASE(ble_socket, ConnectEntryClaimsAChannelTheCentralOpened);
    RUN_TEST_CASE(ble_socket, ProcNetReportsTheEntryAsBle);
    RUN_TEST_CASE(ble_socket, UnclaimedChannelIsDisconnectedAfterThirtySeconds);
    RUN_TEST_CASE(ble_socket, DestroyingSocketAfterBlockingWriteClearsWaiter);
#endif
}
