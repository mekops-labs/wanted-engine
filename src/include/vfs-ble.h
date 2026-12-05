/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wanted-autoconf.h>

#define BLE_NAME_MAX 15
#define BLE_PREFIX_MAX 20
#define BLE_GATT_MAX_LEN 512
#define BLE_ADDR_LEN 6
#define BLE_ADV_INTERVAL_MIN_MS 20
#define BLE_ADV_INTERVAL_MAX_MS 10240
#define BLE_ADV_LEGACY_MAX 31U
#define BLE_ADV_EXT_MAX 1650U

#define BLE_L2CAP_PSM_MIN 0x0080U
#define BLE_L2CAP_PSM_MAX 0x00FFU
#define BLE_L2CAP_SDU_MIN 23U
#define BLE_L2CAP_SDU_DEFAULT 2048U

#define BLE_CHR_READ (1U << 0)
#define BLE_CHR_WRITE (1U << 1)
#define BLE_CHR_WRITE_NR (1U << 2)
#define BLE_CHR_NOTIFY (1U << 3)
#define BLE_CHR_INDICATE (1U << 4)
#define BLE_CHR_ALL_PROPS                                                      \
    (BLE_CHR_READ | BLE_CHR_WRITE | BLE_CHR_WRITE_NR | BLE_CHR_NOTIFY |        \
     BLE_CHR_INDICATE)

#define BLE_CENTRAL_PROP_BROADCAST (1U << 0)
#define BLE_CENTRAL_PROP_READ (1U << 1)
#define BLE_CENTRAL_PROP_WRITE_NR (1U << 2)
#define BLE_CENTRAL_PROP_WRITE (1U << 3)
#define BLE_CENTRAL_PROP_NOTIFY (1U << 4)
#define BLE_CENTRAL_PROP_INDICATE (1U << 5)
#define BLE_CENTRAL_PROP_AUTH_WRITE (1U << 6)
#define BLE_CENTRAL_PROP_EXT (1U << 7)

/* 16-bit UUID or 128-bit UUID in canonical RFC 4122 big-endian byte order. */
typedef struct wanted_ble_uuid_t {
    bool is128;
    uint16_t u16;
    uint8_t u128[16];
} wanted_ble_uuid_t;

typedef enum {
    BLE_SEC_OPEN = 0,
    BLE_SEC_ENCRYPTED,
    BLE_SEC_BONDED,
} ble_sec_t;

typedef enum {
    BLE_READ_VALUE = 0,
    BLE_READ_QUEUE,
} ble_read_mode_t;

typedef enum {
    BLE_PEER_OFF = 0,
    BLE_PEER_IDLE,
    BLE_PEER_ADVERTISING,
    BLE_PEER_CONNECTED,
    BLE_PEER_BONDED,
} ble_peer_state_t;

typedef enum {
    WANTED_BLE_ADDR_PUBLIC = 0,
    WANTED_BLE_ADDR_RANDOM,
} ble_addr_type_t;

typedef enum {
    BLE_ADV_IND = 0,
    BLE_ADV_NONCONN,
    BLE_ADV_SCAN_IND,
    BLE_ADV_DIRECT,
    BLE_ADV_RSP,
    BLE_ADV_EXT,
} ble_adv_kind_t;

typedef enum {
    BLE_CENTRAL_IDLE = 0,
    BLE_CENTRAL_CONNECTING,
    BLE_CENTRAL_DISCOVERING,
    BLE_CENTRAL_READY,
} ble_central_state_t;

typedef enum {
    BLE_CENTRAL_SEC_NONE = 0,
    BLE_CENTRAL_SEC_ENCRYPTED,
    BLE_CENTRAL_SEC_AUTHENTICATED,
    BLE_CENTRAL_SEC_LESC,
} ble_central_sec_t;

typedef enum {
    BLE_SUB_NONE = 0,
    BLE_SUB_NOTIFY,
    BLE_SUB_INDICATE,
} ble_sub_mode_t;

typedef struct ble_gatt_chr_t {
    const char *name; /* [A-Za-z0-9_-], at most BLE_NAME_MAX */
    wanted_ble_uuid_t uuid;
    uint8_t props; /* bitmask of BLE_CHR_* */
    ble_sec_t security;
    ble_read_mode_t readMode; /* BLE_READ_VALUE or BLE_READ_QUEUE */
    uint16_t maxLen;          /* 1..BLE_GATT_MAX_LEN */
} ble_gatt_chr_t;

typedef struct ble_gatt_svc_t {
    wanted_ble_uuid_t uuid;
    const ble_gatt_chr_t *chrs;
    uint8_t chrCount;
} ble_gatt_svc_t;

typedef struct ble_gatt_table_t {
    const ble_gatt_svc_t *svcs;
    uint8_t svcCount;
    const char *namePrefix; /* at most BLE_PREFIX_MAX */
    uint16_t advIntervalMs; /* BLE_ADV_INTERVAL_MIN_MS..MAX_MS */
} ble_gatt_table_t;

typedef struct ble_l2cap_chan_t {
    const char *name; /* [A-Za-z0-9_-], at most BLE_NAME_MAX */
    uint16_t psm;     /* BLE_L2CAP_PSM_MIN..BLE_L2CAP_PSM_MAX */
    ble_sec_t security;
    uint16_t maxSdu; /* BLE_L2CAP_SDU_MIN..65535; 0 selects the default */
} ble_l2cap_chan_t;

/* Identity address in big-endian display order (addr[0] is MSB). */
typedef struct ble_bond_t {
    uint8_t addr[BLE_ADDR_LEN];
    uint64_t lastSeen; /* UTC seconds, or 0 if unknown */
} ble_bond_t;

typedef struct ble_addr_filter_t {
    bool enabled;
    uint8_t addr[BLE_ADDR_LEN];
} ble_addr_filter_t;

typedef struct ble_adv_cfg_t {
    bool privAddr;
    bool withName;
    bool filterAccept;
    uint16_t intervalMs;
    const char *namePrefix;
    wanted_ble_uuid_t primarySvcUuid;
    bool hasPrimarySvc;
} ble_adv_cfg_t;

/* Backing operations; optional role callbacks stay NULL when unbuilt. */
typedef struct ble_backing_ops_t {
    int (*init)(void *ctx);
    int (*peer_adv_start)(void *ctx, const ble_adv_cfg_t *cfg);
    int (*peer_adv_stop)(void *ctx);
    int (*disconnect)(void *ctx);
    int (*gatt_register)(void *ctx, const ble_gatt_table_t *table);
    int (*notify)(void *ctx, uint16_t chrIdx, const uint8_t *data, size_t len);
    int (*indicate)(void *ctx, uint16_t chrIdx, const uint8_t *data,
                    size_t len);
    int (*pair_reply)(void *ctx, bool confirm);
    int (*bond_list)(void *ctx, ble_bond_t *out, size_t cap, size_t *count);
    int (*bond_delete)(void *ctx, const uint8_t addr[BLE_ADDR_LEN]);
    int (*bond_delete_all)(void *ctx);

    int (*scan_start)(void *ctx, bool active, const ble_addr_filter_t *filter);
    int (*scan_stop)(void *ctx);
    int (*beacon_set)(void *ctx, const uint8_t *data, size_t len);
    int (*beacon_interval)(void *ctx, uint16_t ms);
    int (*beacon_start)(void *ctx);
    int (*beacon_stop)(void *ctx);
    uint8_t (*adv_sets)(void *ctx);
    bool (*ext_scan)(void *ctx);

    int (*central_connect)(void *ctx, const uint8_t addr[BLE_ADDR_LEN],
                           ble_addr_type_t addrType, uint16_t timeoutMs);
    int (*central_disconnect)(void *ctx);
    int (*gattc_discover)(void *ctx);
    int (*gattc_read)(void *ctx, uint16_t valHandle);
    int (*gattc_write)(void *ctx, uint16_t valHandle, const uint8_t *data,
                       size_t len);
    int (*gattc_write_cmd)(void *ctx, uint16_t valHandle, const uint8_t *data,
                           size_t len);
    int (*gattc_subscribe)(void *ctx, uint16_t cccdHandle, ble_sub_mode_t mode);
    int (*central_pair)(void *ctx);
    int (*central_pair_reply)(void *ctx, bool confirm);
    int (*central_passkey)(void *ctx, uint32_t passkey);
    int (*central_pair_cancel)(void *ctx); /* abandon the waiting prompt */

    /* Channels are indexed in registration order. */
    int (*l2cap_listen)(void *ctx, uint8_t chan, uint16_t psm, uint16_t mtu,
                        ble_sec_t security);
    int (*l2cap_send)(void *ctx, uint8_t chan, const uint8_t *data,
                      size_t len); /* -EAGAIN while the sender has no credit */
    int (*l2cap_disconnect)(void *ctx, uint8_t chan);
    /* Space freed after BleOnL2capData returned -EAGAIN: deliver again. */
    int (*l2cap_rx_ready)(void *ctx, uint8_t chan);
} ble_backing_ops_t;

/* Register the board's GATT table before BleBoot(). Logs fault on error. */
int BleRegisterGatt(const ble_gatt_table_t *table);

/* Register the board's L2CAP channels before BleBoot(). Logs fault on error. */
int BleRegisterL2cap(const ble_l2cap_chan_t *chans, uint8_t count);

#ifdef CONFIG_WANTED_BLE_L2CAP
/* Socket view of a channel, for the socket driver. `token` identifies the
 * socket entry that holds the channel; every call checks it. */
struct plat_ready_t;
typedef struct ble_l2cap_io_t {
    struct plat_ready_t *ready; /* raised on every change; may be NULL */
    int wakeFd;                 /* the wapp's wake descriptor, or -1 */
    bool nonblock;
} ble_l2cap_io_t;

/* Reserve channel `name` for a socket entry: its index, or -ENOENT, -ENODEV
 * (none registered), -EBUSY (another view holds it). A connect entry accepts
 * channels at once; a listener after BleL2capSockListen. */
int BleL2capSockAttach(const char *name, bool listen, const void *token);
void BleL2capSockDetach(uint8_t chan, const void *token);
void BleL2capSockListen(uint8_t chan, const void *token, bool on);

/* Take the channel the central opened. Waits for one when `wait` is set,
 * otherwise returns -ECONNREFUSED. Returns 0 when already claimed. */
int BleL2capSockClaim(uint8_t chan, const void *token, bool wait,
                      const ble_l2cap_io_t *io);

/* Disconnect a claimed channel; the entry keeps the channel. */
void BleL2capSockRelease(uint8_t chan, const void *token);

/* A stream: bytes across SDU boundaries, 0 at end of file. */
int BleL2capSockRead(uint8_t chan, const void *token, void *buf, size_t nbyte,
                     const ble_l2cap_io_t *io);
int BleL2capSockWrite(uint8_t chan, const void *token, const void *buf,
                      size_t nbyte, const ble_l2cap_io_t *io);

/* VFS_POLL_* bits, or a negative errno. `listener` asks whether a channel
 * waits to be claimed. */
int BleL2capSockPoll(uint8_t chan, const void *token, bool listener,
                     uint32_t *avail);

/* Whether a connection descriptor holds the open channel. */
bool BleL2capSockConnected(uint8_t chan, const void *token);
void BleL2capWatch(struct plat_ready_t *ready, bool arm);
#endif

/* Register the platform BLE backing before BleBoot(). */
int BleRegisterBacking(const ble_backing_ops_t *ops, void *ctx);

/* Start the registered backing at boot. */
int BleBoot(void);

/* Advance pairing window, comparison, and ATT timers. */
void BleTick(void);

/* Non-blocking peer state snapshot for board consumers. */
ble_peer_state_t BlePeerState(void);

/* Non-blocking pairing window check for backing repeat-pairing policy. */
bool BlePeerWindowOpen(void);

/* Drop all registered state and buffers. Valid only with no open BLE driver. */
void BleReset(void);

/* Backing-to-core event callbacks (safe from the host stack task). */
void BleOnControllerReady(bool ready, uint8_t advSets, bool extScan);
void BleOnConnected(const uint8_t peerAddr[BLE_ADDR_LEN]);
void BleOnDisconnected(void);
void BleOnEncrypted(bool bonded, const uint8_t idAddr[BLE_ADDR_LEN]);
void BleOnMtu(uint16_t mtu);
void BleOnSubscribe(uint16_t chrIdx, bool notify, bool indicate);
void BleOnPairConfirm(uint32_t passkey);
void BleOnPairResult(bool ok, bool bonded, const uint8_t idAddr[BLE_ADDR_LEN]);
void BleOnGattWrite(uint16_t chrIdx, const uint8_t *data, size_t len);
int BleOnGattRead(uint16_t chrIdx, uint8_t *buf, size_t *len);
void BleOnIndicateDone(uint16_t chrIdx, int status);
void BleOnTxAvailable(void);

/* Returns false to refuse a channel the central opened: nothing holds it, or
 * it is already open. */
bool BleOnL2capOpened(uint8_t chan, uint16_t mtu);
void BleOnL2capClosed(uint8_t chan);
/* Returns -EAGAIN when the queue is full; the backing holds the SDU until
 * l2cap_rx_ready, so no data is dropped. */
int BleOnL2capData(uint8_t chan, const uint8_t *data, size_t len);
void BleOnAdvReport(const uint8_t addr[BLE_ADDR_LEN], ble_addr_type_t addrType,
                    int8_t rssi, ble_adv_kind_t kind, const uint8_t *data,
                    size_t len);
void BleOnAdvDropped(void);

/* Returns false for a connection the core did not wait for (it timed out or
 * was cancelled first); the backing then ends that link. */
bool BleOnCentralConnected(uint16_t mtu);
void BleOnCentralConnectFailed(const char *reason);
void BleOnCentralDisconnected(const char *reason);
void BleOnCentralMtu(uint16_t mtu);
void BleOnCentralDiscSvc(uint16_t startHandle, uint16_t endHandle,
                         const wanted_ble_uuid_t *uuid);
void BleOnCentralDiscChr(uint16_t svcStartHandle, uint16_t valHandle,
                         uint16_t cccdHandle, uint8_t props,
                         const wanted_ble_uuid_t *uuid);
void BleOnCentralDiscDone(int status);
void BleOnCentralReadDone(int status, uint8_t attErr, const uint8_t *data,
                          size_t len);
void BleOnCentralWriteDone(int status, uint8_t attErr);
void BleOnCentralSubscribeDone(int status, uint8_t attErr);
void BleOnCentralNotify(uint16_t valHandle, const uint8_t *data, size_t len);
void BleOnCentralPairCompare(uint32_t passkey);
void BleOnCentralPairPasskey(void);
/* The remote device enters this passkey; the wapp only shows it. */
void BleOnCentralPairDisplay(uint32_t passkey);
void BleOnCentralPairResult(bool ok, ble_central_sec_t sec, const char *reason);
