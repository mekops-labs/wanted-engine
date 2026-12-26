/* SPDX-License-Identifier: Apache-2.0 */

/* ESP-IDF NimBLE backing for /dev/ble. */

#include <wanted-autoconf.h>

#ifdef CONFIG_WANTED_VFS_BLE

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "host/ble_att.h"
#include "host/ble_hs.h"
#include "host/ble_l2cap.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "store/config/ble_store_config.h"

/* Declared in IDF examples, not ble_store_config.h. */
void ble_store_config_init(void);

#include <esp-ble.h>
#include <platform.h>
#include <vfs-ble.h>
#include <wanted_malloc.h>

#define TAG "esp-ble"

#ifdef CONFIG_WANTED_BLE_GATT
static struct ble_gatt_svc_def gattSvcs[CONFIG_WANTED_BLE_GATT_MAX_SVCS + 1];
static struct ble_gatt_chr_def gattChrs[CONFIG_WANTED_BLE_GATT_MAX_SVCS]
                                       [CONFIG_WANTED_BLE_GATT_MAX_CHRS + 1];
static ble_uuid_any_t svcUuids[CONFIG_WANTED_BLE_GATT_MAX_SVCS];
static ble_uuid_any_t chrUuids[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
static uint16_t chrValHandles[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
static uint16_t chrMaxLens[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
static uint8_t chrSecs[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
static uint8_t chrReadModes[CONFIG_WANTED_BLE_GATT_MAX_CHRS];
static uint8_t chrTotalCount;
static bool gattBuilt;

/* Access-callback buffers: only the NimBLE host task touches them. */
static uint8_t writeBuf[BLE_GATT_MAX_LEN];
static uint8_t readBuf[BLE_GATT_MAX_LEN];
static uint16_t readLen;
static int readChr = -1;
static uint16_t readConn = BLE_HS_CONN_HANDLE_NONE;

static uint16_t connHandle = BLE_HS_CONN_HANDLE_NONE;
static uint8_t idAddrCache[BLE_ADDR_LEN];
static bool hasIdAddr;
static bool pairingActive;
#endif

static uint8_t ownAddrType;

#ifdef CONFIG_WANTED_BLE_L2CAP
#ifndef CONFIG_WANTED_BLE_GATT
#error "CONFIG_WANTED_BLE_L2CAP needs CONFIG_WANTED_BLE_GATT on ESP-IDF"
#endif
#define L2CAP_CHANS CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS

typedef struct l2cap_cfg_t {
    uint16_t psm;
    uint16_t mtu;
    ble_sec_t security;
    bool set;
} l2cap_cfg_t;

static l2cap_cfg_t l2capCfg[L2CAP_CHANS];
static bool l2capServed;
/* Guards chan pointers: senders run on wapp tasks, the host task frees them. */
static platform_mutex_t *l2capLock;
static struct ble_l2cap_chan *l2capChan[L2CAP_CHANS];
/* An SDU the core had no room for; the channel gets no new buffer until the
 * core takes it, so the peer runs out of credits. Host task only. */
static struct os_mbuf *l2capHeld[L2CAP_CHANS];
static uint8_t *l2capFlat;
static uint16_t l2capFlatCap;
/* Small-pool blocks kept for credit messages: NimBLE drops a credit it has no
 * block for and never sends it again. Guarded by l2capLock. */
#define CREDIT_BLOCKS (CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS + 1)
static struct os_mbuf *l2capCreditMem[CREDIT_BLOCKS];
static uint32_t l2capReadyMask;
static struct ble_npl_event l2capReadyEv;
static void l2capServe(void);
#endif

#ifdef CONFIG_WANTED_BLE_SCAN
static bool scanActive;
static bool scanActiveMode;
static ble_addr_filter_t scanFilter;
#ifdef CONFIG_WANTED_BLE_CENTRAL
static bool scanPausedForConn;
#endif

#if MYNEWT_VAL(BLE_EXT_ADV)
#define BLE_EXT_SLOTS 2U

typedef struct ext_adv_slot_t {
    bool used;
    bool overflow;
    uint8_t addr[BLE_ADDR_LEN];
    uint8_t sid;
    uint16_t len;
    uint8_t buf[BLE_ADV_EXT_MAX];
} ext_adv_slot_t;

static ext_adv_slot_t extSlots[BLE_EXT_SLOTS];

/* Chains whose slot was taken; their remaining fragments are dropped. */
#define BLE_EXT_EVICTED 4U

typedef struct ext_evicted_t {
    bool used;
    uint8_t addr[BLE_ADDR_LEN];
    uint8_t sid;
} ext_evicted_t;

static ext_evicted_t extEvicted[BLE_EXT_EVICTED];
static uint8_t extEvictNext;
#endif
#endif

#ifdef CONFIG_WANTED_BLE_CENTRAL
#define CEN_MAX_SVCS 16U
#define CEN_PASSKEY_MOD 1000000U
#define CEN_MAX_SVC_CHRS 64U

typedef struct cen_disc_svc_t {
    uint16_t startHandle;
    uint16_t endHandle;
} cen_disc_svc_t;

typedef struct cen_disc_chr_t {
    uint16_t valHandle;
    uint16_t endHandle;
    uint16_t cccdHandle;
    uint8_t props;
    wanted_ble_uuid_t uuid;
} cen_disc_chr_t;

static uint16_t centralConnHandle = BLE_HS_CONN_HANDLE_NONE;
static bool centralPairing;
static uint8_t centralPairAction;
static bool centralPeerBonded; /* a peer-role bond existed at connect */
static cen_disc_svc_t cenSvcs[CEN_MAX_SVCS];
static size_t cenSvcCount;
static size_t cenSvcIdx;
static cen_disc_chr_t cenChrs[CEN_MAX_SVC_CHRS];
static size_t cenChrCount;
static bool cenChrsClosed; /* the last stored entry's endHandle is final */
static size_t cenChrIdx;
static uint8_t cenReadBuf[BLE_GATT_MAX_LEN];
static size_t cenReadLen;
#endif

/* ── Address & UUID conversion ───────────────────────────────────────────── */

static void addrToCore(const uint8_t nim[BLE_ADDR_LEN],
                       uint8_t core[BLE_ADDR_LEN]) {
    for (size_t i = 0; i < BLE_ADDR_LEN; i++)
        core[i] = nim[BLE_ADDR_LEN - 1 - i];
}

#ifdef CONFIG_WANTED_BLE_CENTRAL
static void addrFromCore(const uint8_t core[BLE_ADDR_LEN],
                         uint8_t nim[BLE_ADDR_LEN]) {
    for (size_t i = 0; i < BLE_ADDR_LEN; i++)
        nim[i] = core[BLE_ADDR_LEN - 1 - i];
}

static void fromNimbleUuid(const ble_uuid_any_t *src, wanted_ble_uuid_t *dst) {
    memset(dst, 0, sizeof(*dst));
    if (src->u.type == BLE_UUID_TYPE_16) {
        dst->is128 = false;
        dst->u16 = src->u16.value;
    } else if (src->u.type == BLE_UUID_TYPE_32) {
        dst->is128 = true;
        static const uint8_t base[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0x10, 0x00, 0x80, 0x00, 0x00, 0x80,
                                         0x5F, 0x9B, 0x34, 0xFB};
        memcpy(dst->u128, base, sizeof(dst->u128));
        uint32_t v = src->u32.value;
        dst->u128[0] = (uint8_t)(v >> 24);
        dst->u128[1] = (uint8_t)(v >> 16);
        dst->u128[2] = (uint8_t)(v >> 8);
        dst->u128[3] = (uint8_t)v;
    } else {
        dst->is128 = true;
        for (size_t i = 0; i < 16; i++)
            dst->u128[i] = src->u128.value[15 - i];
    }
}
#endif

static void setPeerSmCfg(void) {
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_YESNO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 1;
    ble_hs_cfg.sm_our_key_dist =
        BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist =
        BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
}

#ifdef CONFIG_WANTED_BLE_CENTRAL
static void setCentralSmCfg(void) {
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_KEYBOARD_DISPLAY;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 0;
    ble_hs_cfg.sm_our_key_dist = 0;
    ble_hs_cfg.sm_their_key_dist = 0;
}
#endif

#ifdef CONFIG_WANTED_BLE_GATT
static const ble_uuid_t *toNimbleUuid(const wanted_ble_uuid_t *src,
                                      ble_uuid_any_t *dst) {
    if (!src->is128) {
        dst->u16.u.type = BLE_UUID_TYPE_16;
        dst->u16.value = src->u16;
        return &dst->u;
    }
    dst->u128.u.type = BLE_UUID_TYPE_128;
    for (size_t i = 0; i < 16; i++)
        dst->u128.value[i] = src->u128[15 - i];
    return &dst->u;
}

static int findChrByHandle(uint16_t attrHandle) {
    for (uint8_t i = 0; i < chrTotalCount; i++) {
        if (chrValHandles[i] == attrHandle)
            return (int)i;
    }
    return -1;
}

/* ── GATT access callback ────────────────────────────────────────────────── */

static bool bondCheckPassed(uint16_t handle, uint16_t chrIdx) {
    if (chrSecs[chrIdx] != BLE_SEC_BONDED)
        return true;
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(handle, &desc) != 0)
        return false;
    return desc.sec_state.bonded != 0;
}

/* The peer role accepts only a bonded, MITM-protected LE Secure Connections
 * link. The bond record says whether its pairing used Secure Connections. */
static bool peerLinkSecure(const struct ble_gap_conn_desc *desc) {
    if (!desc->sec_state.authenticated || !desc->sec_state.bonded)
        return false;
    struct ble_store_key_sec key;
    struct ble_store_value_sec val;
    memset(&key, 0, sizeof(key));
    key.peer_addr = desc->peer_id_addr;
    return ble_store_read_peer_sec(&key, &val) == 0 && val.sc != 0;
}

static int gattAccessCb(uint16_t handle, uint16_t attrHandle,
                        struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)attrHandle;
    uint16_t chrIdx = (uint16_t)(uintptr_t)arg;
    if (chrIdx >= chrTotalCount)
        return BLE_ATT_ERR_UNLIKELY;
    /* The table serves the peer-role link only, never the central link. */
    if (handle != connHandle)
        return ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR
                   ? BLE_ATT_ERR_READ_NOT_PERMITTED
                   : BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    if (!bondCheckPassed(handle, chrIdx))
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        /* NimBLE asks for the whole value on every Read Blob and trims it to
         * the offset, so a long read is served from the value taken first. */
        bool cached = readChr == (int)chrIdx && readConn == handle;
        if (ctxt->offset > 0 && !cached &&
            chrReadModes[chrIdx] == BLE_READ_QUEUE)
            return BLE_ATT_ERR_INVALID_OFFSET;
        if (ctxt->offset == 0 || !cached) {
            size_t len = sizeof(readBuf);
            readChr = -1;
            if (BleOnGattRead(chrIdx, readBuf, &len) < 0)
                return BLE_ATT_ERR_UNLIKELY;
            readLen = (uint16_t)len;
            readChr = (int)chrIdx;
            readConn = handle;
        }
        if (readLen > 0 && os_mbuf_append(ctxt->om, readBuf, readLen) != 0)
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        return 0;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t total = OS_MBUF_PKTLEN(ctxt->om);
        if (total > chrMaxLens[chrIdx])
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        uint16_t flatLen = 0;
        if (total > 0 && ble_hs_mbuf_to_flat(ctxt->om, writeBuf,
                                             sizeof(writeBuf), &flatLen) != 0)
            return BLE_ATT_ERR_UNLIKELY;
        BleOnGattWrite(chrIdx, writeBuf, flatLen);
        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

/* ── GAP events & host lifecycle ─────────────────────────────────────────── */

static int mapIndicateStatus(int status) {
    if (status == BLE_HS_EDONE)
        return 0;
    if (status == BLE_HS_ETIMEOUT)
        return -ETIMEDOUT;
    if (status == BLE_HS_ENOTCONN)
        return -ENOTCONN;
    return -EIO;
}

static int onPeerGapEvent(struct ble_gap_event *event, void *arg) {
    (void)arg;
    struct ble_gap_conn_desc desc;
    uint8_t addr[BLE_ADDR_LEN];

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            connHandle = event->connect.conn_handle;
            pairingActive = false;
            if (ble_gap_conn_find(connHandle, &desc) == 0) {
                addrToCore(desc.peer_id_addr.val, addr);
                BleOnConnected(addr);
            }
        } else {
            connHandle = BLE_HS_CONN_HANDLE_NONE;
            BleOnDisconnected();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        connHandle = BLE_HS_CONN_HANDLE_NONE;
        pairingActive = false;
        readChr = -1;
        BleOnDisconnected();
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        bool encrypted =
            ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0 &&
            event->enc_change.status == 0 && desc.sec_state.encrypted;
        if (encrypted && !peerLinkSecure(&desc)) {
            /* Just Works, or a pairing that ran with the central role's
             * settings; NimBLE stored any keys before this event. */
            ESP_LOGW(TAG, "link without an LE Secure Connections bond refused");
            ble_store_util_delete_peer(&desc.peer_id_addr);
            ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
            encrypted = false;
        }
        if (encrypted) {
            bool bonded = desc.sec_state.bonded != 0;
            addrToCore(desc.peer_id_addr.val, addr);
            if (pairingActive) {
                pairingActive = false;
                if (bonded)
                    BleOnPairResult(true, true, addr);
                else
                    BleOnPairResult(false, false, NULL);
            } else {
                BleOnEncrypted(bonded, addr);
            }
        } else if (pairingActive) {
            pairingActive = false;
            BleOnPairResult(false, false, NULL);
        }
        return 0;
    }

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            pairingActive = true;
            BleOnPairConfirm(event->passkey.params.numcmp);
        } else {
            ble_gap_terminate(event->passkey.conn_handle,
                              BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        if (!BlePeerWindowOpen())
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0)
            ble_store_util_delete_peer(&desc.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_MTU:
        BleOnMtu(event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE: {
        int idx = findChrByHandle(event->subscribe.attr_handle);
        if (idx >= 0) {
            BleOnSubscribe((uint16_t)idx, event->subscribe.cur_notify != 0,
                           event->subscribe.cur_indicate != 0);
        }
        return 0;
    }

    case BLE_GAP_EVENT_NOTIFY_TX:
        BleOnTxAvailable();
        if (event->notify_tx.indication && event->notify_tx.status != 0) {
            int idx = findChrByHandle(event->notify_tx.attr_handle);
            if (idx >= 0) {
                BleOnIndicateDone((uint16_t)idx,
                                  mapIndicateStatus(event->notify_tx.status));
            }
        }
        return 0;

    default:
        return 0;
    }
}

#endif

#ifdef CONFIG_WANTED_BLE_SCAN
static int startScanGap(bool active);

static ble_addr_type_t mapAddrType(uint8_t nimType) {
    return (nimType == BLE_ADDR_RANDOM || nimType == BLE_ADDR_RANDOM_ID)
               ? WANTED_BLE_ADDR_RANDOM
               : WANTED_BLE_ADDR_PUBLIC;
}

static ble_adv_kind_t mapLegacyKind(uint8_t evType) {
    switch (evType) {
    case BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND:
        return BLE_ADV_NONCONN;
    case BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND:
        return BLE_ADV_SCAN_IND;
    case BLE_HCI_ADV_RPT_EVTYPE_DIR_IND:
        return BLE_ADV_DIRECT;
    case BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP:
        return BLE_ADV_RSP;
    default:
        return BLE_ADV_IND;
    }
}

static bool filterMatches(const uint8_t coreAddr[BLE_ADDR_LEN]) {
    return !scanFilter.enabled ||
           memcmp(coreAddr, scanFilter.addr, BLE_ADDR_LEN) == 0;
}

#if MYNEWT_VAL(BLE_EXT_ADV)
static ext_adv_slot_t *findExtSlot(const uint8_t addr[BLE_ADDR_LEN],
                                   uint8_t sid) {
    for (size_t i = 0; i < BLE_EXT_SLOTS; i++) {
        if (extSlots[i].used && extSlots[i].sid == sid &&
            memcmp(extSlots[i].addr, addr, BLE_ADDR_LEN) == 0)
            return &extSlots[i];
    }
    return NULL;
}

static void markEvicted(const ext_adv_slot_t *s) {
    ext_evicted_t *e = &extEvicted[extEvictNext];
    extEvictNext = (uint8_t)((extEvictNext + 1U) % BLE_EXT_EVICTED);
    e->used = true;
    e->sid = s->sid;
    memcpy(e->addr, s->addr, BLE_ADDR_LEN);
}

/* True when the fragment belongs to an evicted chain; its last fragment
 * clears the mark. */
static bool takeEvicted(const uint8_t addr[BLE_ADDR_LEN], uint8_t sid,
                        bool last) {
    for (size_t i = 0; i < BLE_EXT_EVICTED; i++) {
        ext_evicted_t *e = &extEvicted[i];
        if (e->used && e->sid == sid &&
            memcmp(e->addr, addr, BLE_ADDR_LEN) == 0) {
            if (last)
                e->used = false;
            return true;
        }
    }
    return false;
}

/* Drops every chain in reassembly, as when the scan restarts. */
static void evictAllExtSlots(void) {
    for (size_t i = 0; i < BLE_EXT_SLOTS; i++) {
        if (extSlots[i].used) {
            markEvicted(&extSlots[i]);
            BleOnAdvDropped();
        }
    }
    memset(extSlots, 0, sizeof(extSlots));
}

static ext_adv_slot_t *allocExtSlot(const uint8_t addr[BLE_ADDR_LEN],
                                    uint8_t sid) {
    for (size_t i = 0; i < BLE_EXT_SLOTS; i++) {
        if (!extSlots[i].used) {
            ext_adv_slot_t *s = &extSlots[i];
            memset(s, 0, sizeof(*s));
            s->used = true;
            s->sid = sid;
            memcpy(s->addr, addr, BLE_ADDR_LEN);
            return s;
        }
    }
    BleOnAdvDropped();
    ext_adv_slot_t *s = &extSlots[0];
    markEvicted(s);
    memset(s, 0, sizeof(*s));
    s->used = true;
    s->sid = sid;
    memcpy(s->addr, addr, BLE_ADDR_LEN);
    return s;
}

static void handleExtFrag(const uint8_t addr[BLE_ADDR_LEN],
                          ble_addr_type_t atype,
                          const struct ble_gap_ext_disc_desc *ed) {
    ext_adv_slot_t *s = findExtSlot(addr, ed->sid);
    bool last = ed->data_status != BLE_GAP_EXT_ADV_DATA_STATUS_INCOMPLETE;
    if (s == NULL && takeEvicted(addr, ed->sid, last))
        return;
    if (ed->data_status == BLE_GAP_EXT_ADV_DATA_STATUS_TRUNCATED) {
        if (s != NULL)
            s->used = false;
        BleOnAdvDropped();
        return;
    }
    if (s == NULL)
        s = allocExtSlot(addr, ed->sid);
    if (ed->length_data > 0 && ed->data != NULL) {
        if ((size_t)s->len + ed->length_data <= BLE_ADV_EXT_MAX) {
            memcpy(s->buf + s->len, ed->data, ed->length_data);
            s->len += ed->length_data;
        } else {
            s->overflow = true;
        }
    }
    if (ed->data_status == BLE_GAP_EXT_ADV_DATA_STATUS_COMPLETE) {
        s->used = false;
        if (s->overflow)
            BleOnAdvDropped();
        else
            BleOnAdvReport(addr, atype, ed->rssi, BLE_ADV_EXT, s->buf, s->len);
    }
}
#endif

static int onScanGapEvent(struct ble_gap_event *event, void *arg) {
    (void)arg;
    switch (event->type) {
#if MYNEWT_VAL(BLE_EXT_ADV)
    case BLE_GAP_EVENT_EXT_DISC: {
        const struct ble_gap_ext_disc_desc *ed = &event->ext_disc;
        uint8_t addr[BLE_ADDR_LEN];
        addrToCore(ed->addr.val, addr);
        if (!filterMatches(addr))
            return 0;
        ble_addr_type_t atype = mapAddrType(ed->addr.type);
        if (ed->props & BLE_HCI_ADV_LEGACY_MASK) {
            BleOnAdvReport(addr, atype, ed->rssi,
                           mapLegacyKind(ed->legacy_event_type), ed->data,
                           ed->length_data);
        } else {
            handleExtFrag(addr, atype, ed);
        }
        return 0;
    }
#else
    case BLE_GAP_EVENT_DISC: {
        const struct ble_gap_disc_desc *d = &event->disc;
        uint8_t addr[BLE_ADDR_LEN];
        addrToCore(d->addr.val, addr);
        if (!filterMatches(addr))
            return 0;
        BleOnAdvReport(addr, mapAddrType(d->addr.type), d->rssi,
                       mapLegacyKind(d->event_type), d->data, d->length_data);
        return 0;
    }
#endif
    case BLE_GAP_EVENT_DISC_COMPLETE:
#ifdef CONFIG_WANTED_BLE_CENTRAL
        if (scanActive && !scanPausedForConn &&
            event->disc_complete.reason == BLE_HS_EPREEMPTED)
#else
        if (scanActive && event->disc_complete.reason == BLE_HS_EPREEMPTED)
#endif
            (void)startScanGap(scanActiveMode);
        return 0;
    default:
        return 0;
    }
}
#endif

static void onSync(void) {
    if (ble_hs_util_ensure_addr(0) != 0) {
        ESP_LOGE(TAG, "no BLE identity address");
        BleOnControllerReady(false, 0, false);
        return;
    }
    if (ble_hs_id_infer_auto(1, &ownAddrType) != 0) {
        ESP_LOGE(TAG, "cannot infer own address type");
        BleOnControllerReady(false, 0, false);
        return;
    }
#ifdef CONFIG_WANTED_BLE_L2CAP
    l2capServe();
#endif
#ifdef CONFIG_WANTED_BLE_GATT
    uint8_t idRaw[BLE_ADDR_LEN];
    if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, idRaw, NULL) == 0 ||
        ble_hs_id_copy_addr(BLE_ADDR_RANDOM, idRaw, NULL) == 0) {
        addrToCore(idRaw, idAddrCache);
        hasIdAddr = true;
    }
#endif
#if defined(CONFIG_WANTED_BLE_SCAN) && MYNEWT_VAL(BLE_EXT_ADV)
    BleOnControllerReady(
        true, (uint8_t)(MYNEWT_VAL(BLE_MULTI_ADV_INSTANCES) + 1), true);
#else
    BleOnControllerReady(true, 1, false);
#endif
}

static void onReset(int reason) {
    ESP_LOGW(TAG, "host reset: reason=%d", reason);
#ifdef CONFIG_WANTED_BLE_GATT
    connHandle = BLE_HS_CONN_HANDLE_NONE;
    pairingActive = false;
    readChr = -1;
#endif
#ifdef CONFIG_WANTED_BLE_L2CAP
    PlatformMutexLock(l2capLock);
    memset(l2capChan, 0, sizeof(l2capChan));
    PlatformMutexUnlock(l2capLock);
    for (uint8_t i = 0; i < L2CAP_CHANS; i++) {
        os_mbuf_free_chain(l2capHeld[i]);
        l2capHeld[i] = NULL;
    }
#endif
#ifdef CONFIG_WANTED_BLE_SCAN
    scanActive = false;
#ifdef CONFIG_WANTED_BLE_CENTRAL
    scanPausedForConn = false;
#endif
#if MYNEWT_VAL(BLE_EXT_ADV)
    memset(extSlots, 0, sizeof(extSlots));
    memset(extEvicted, 0, sizeof(extEvicted));
#endif
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    centralConnHandle = BLE_HS_CONN_HANDLE_NONE;
    centralPairing = false;
    centralPairAction = 0;
    setPeerSmCfg();
#endif
    BleOnControllerReady(false, 0, false);
}

static int onStoreStatus(struct ble_store_status_event *event, void *arg) {
    (void)arg;
    if (event->event_code == BLE_STORE_EVENT_OVERFLOW)
        return BLE_HS_ENOMEM;
    return 0;
}

static void hostTask(void *arg) {
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ── Backing operations ──────────────────────────────────────────────────── */

#ifdef CONFIG_WANTED_BLE_GATT
static ble_gatt_chr_flags chrFlags(uint8_t props, ble_sec_t sec) {
    ble_gatt_chr_flags f = 0;
    if (props & BLE_CHR_READ) {
        f |= BLE_GATT_CHR_F_READ;
        if (sec >= BLE_SEC_ENCRYPTED)
            f |= BLE_GATT_CHR_F_READ_ENC;
        if (sec >= BLE_SEC_BONDED)
            f |= BLE_GATT_CHR_F_READ_AUTHEN;
    }
    if (props & (BLE_CHR_WRITE | BLE_CHR_WRITE_NR)) {
        if (props & BLE_CHR_WRITE)
            f |= BLE_GATT_CHR_F_WRITE;
        if (props & BLE_CHR_WRITE_NR)
            f |= BLE_GATT_CHR_F_WRITE_NO_RSP;
        if (sec >= BLE_SEC_ENCRYPTED)
            f |= BLE_GATT_CHR_F_WRITE_ENC;
        if (sec >= BLE_SEC_BONDED)
            f |= BLE_GATT_CHR_F_WRITE_AUTHEN;
    }
    if (props & BLE_CHR_NOTIFY)
        f |= BLE_GATT_CHR_F_NOTIFY;
    if (props & BLE_CHR_INDICATE)
        f |= BLE_GATT_CHR_F_INDICATE;
    return f;
}

static int nimbleGattRegister(void *ctx, const ble_gatt_table_t *table) {
    (void)ctx;
    memset(gattSvcs, 0, sizeof(gattSvcs));
    memset(gattChrs, 0, sizeof(gattChrs));
    chrTotalCount = 0;

    for (uint8_t s = 0; s < table->svcCount; s++) {
        const ble_gatt_svc_t *svc = &table->svcs[s];
        gattSvcs[s].type = BLE_GATT_SVC_TYPE_PRIMARY;
        gattSvcs[s].uuid = toNimbleUuid(&svc->uuid, &svcUuids[s]);
        gattSvcs[s].characteristics = gattChrs[s];
        for (uint8_t c = 0; c < svc->chrCount; c++) {
            const ble_gatt_chr_t *ch = &svc->chrs[c];
            uint8_t idx = chrTotalCount++;
            chrMaxLens[idx] = ch->maxLen;
            chrSecs[idx] = (uint8_t)ch->security;
            chrReadModes[idx] = (uint8_t)ch->readMode;
            gattChrs[s][c].uuid = toNimbleUuid(&ch->uuid, &chrUuids[idx]);
            gattChrs[s][c].access_cb = gattAccessCb;
            gattChrs[s][c].arg = (void *)(uintptr_t)idx;
            gattChrs[s][c].flags = chrFlags(ch->props, ch->security);
            gattChrs[s][c].val_handle = &chrValHandles[idx];
        }
    }
    gattBuilt = true;
    return 0;
}
#endif

#ifdef CONFIG_WANTED_BLE_L2CAP
static struct os_mbuf *l2capNewRx(uint8_t idx) {
    return os_msys_get_pkthdr(l2capCfg[idx].mtu, 0);
}

/* Caller must hold l2capLock. */
static void l2capCreditRefill(void) {
    for (size_t i = 0; i < CREDIT_BLOCKS; i++) {
        if (l2capCreditMem[i] == NULL)
            l2capCreditMem[i] = os_msys_get_pkthdr(0, 0);
    }
}

/* Puts one kept block back in the pool. Caller must hold l2capLock, which
 * stops a send from taking the block before the credit does. */
static bool l2capCreditRelease(void) {
    for (size_t i = 0; i < CREDIT_BLOCKS; i++) {
        if (l2capCreditMem[i] != NULL) {
            os_mbuf_free_chain(l2capCreditMem[i]);
            l2capCreditMem[i] = NULL;
            return true;
        }
    }
    return false;
}

/* Ends a channel that cannot go on. The request needs a small-pool block
 * too, so it gets the kept ones. Without one the link goes: that command has
 * its own memory, and the peer must not wait on a dead channel. */
static void l2capClose(struct ble_l2cap_chan *chan, uint8_t idx) {
    uint16_t conn = ble_l2cap_get_conn_handle(chan);
    PlatformMutexLock(l2capLock);
    while (l2capCreditRelease()) {
    }
    int rc = ble_l2cap_disconnect(chan);
    l2capCreditRefill();
    PlatformMutexUnlock(l2capLock);
    if (rc == 0 || rc == BLE_HS_ENOTCONN)
        return;
    ESP_LOGW(TAG, "l2cap %u: close failed (%d), dropping the link", idx, rc);
    rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0 && rc != BLE_HS_ENOTCONN && rc != BLE_HS_EALREADY)
        ESP_LOGE(TAG, "l2cap %u: link not dropped (%d)", idx, rc);
}

/* Give the channel its next receive buffer; end the channel when memory for it
 * or its credits is out, as the peer would otherwise wait forever. */
static void l2capArm(struct ble_l2cap_chan *chan, uint8_t idx) {
    struct os_mbuf *rx = l2capNewRx(idx);
    int rc = BLE_HS_ENOMEM;
    if (rx != NULL) {
        PlatformMutexLock(l2capLock);
        l2capCreditRefill();
        if (l2capCreditRelease())
            rc = ble_l2cap_recv_ready(chan, rx);
        l2capCreditRefill();
        PlatformMutexUnlock(l2capLock);
        if (rc != 0)
            os_mbuf_free_chain(rx);
    }
    if (rc == BLE_HS_ENOMEM) {
        ESP_LOGW(TAG, "l2cap %u: no receive memory, closing", idx);
        l2capClose(chan, idx);
    }
}

/* Hand one received SDU to the core. Returns false when it was held back. */
static bool l2capDeliver(struct ble_l2cap_chan *chan, uint8_t idx,
                         struct os_mbuf *sdu) {
    uint16_t len = OS_MBUF_PKTLEN(sdu);
    if (len > l2capCfg[idx].mtu || len > l2capFlatCap ||
        os_mbuf_copydata(sdu, 0, len, l2capFlat) != 0) {
        os_mbuf_free_chain(sdu);
        l2capClose(chan, idx);
        return true;
    }
    int rc = BleOnL2capData(idx, l2capFlat, len);
    if (rc == -EAGAIN) {
        l2capHeld[idx] = sdu;
        return false;
    }
    os_mbuf_free_chain(sdu);
    if (rc == 0)
        l2capArm(chan, idx);
    else if (rc == -EMSGSIZE)
        l2capClose(chan, idx);
    return true;
}

static int onL2capEvent(struct ble_l2cap_event *ev, void *arg) {
    uint8_t idx = (uint8_t)(uintptr_t)arg;
    switch (ev->type) {
    case BLE_L2CAP_EVENT_COC_ACCEPT: {
        if (ev->accept.conn_handle != connHandle)
            return BLE_HS_ENOTCONN;
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(ev->accept.conn_handle, &desc) != 0)
            return BLE_HS_ENOTCONN;
        ble_sec_t need = l2capCfg[idx].security;
        if (need == BLE_SEC_BONDED && !peerLinkSecure(&desc))
            return BLE_HS_EAUTHEN;
        if (need == BLE_SEC_ENCRYPTED && !desc.sec_state.encrypted)
            return BLE_HS_EAUTHEN;
        struct os_mbuf *rx = l2capNewRx(idx);
        if (rx == NULL)
            return BLE_HS_ENOMEM;
        PlatformMutexLock(l2capLock);
        l2capChan[idx] = ev->accept.chan;
        PlatformMutexUnlock(l2capLock);
        if (!BleOnL2capOpened(idx, ev->accept.peer_sdu_size)) {
            PlatformMutexLock(l2capLock);
            if (l2capChan[idx] == ev->accept.chan)
                l2capChan[idx] = NULL;
            PlatformMutexUnlock(l2capLock);
            os_mbuf_free_chain(rx);
            return BLE_HS_ENOMEM; /* "no resources available" to the peer */
        }
        if (ble_l2cap_recv_ready(ev->accept.chan, rx) != 0) {
            PlatformMutexLock(l2capLock);
            if (l2capChan[idx] == ev->accept.chan)
                l2capChan[idx] = NULL;
            PlatformMutexUnlock(l2capLock);
            os_mbuf_free_chain(rx);
            BleOnL2capClosed(idx);
            return BLE_HS_ENOMEM;
        }
        return 0;
    }
    case BLE_L2CAP_EVENT_COC_DATA_RECEIVED:
        (void)l2capDeliver(ev->receive.chan, idx, ev->receive.sdu_rx);
        return 0;
    case BLE_L2CAP_EVENT_COC_TX_UNSTALLED:
        BleOnTxAvailable();
        return 0;
    case BLE_L2CAP_EVENT_COC_DISCONNECTED:
        PlatformMutexLock(l2capLock);
        if (l2capChan[idx] == ev->disconnect.chan)
            l2capChan[idx] = NULL;
        PlatformMutexUnlock(l2capLock);
        if (l2capHeld[idx] != NULL) {
            os_mbuf_free_chain(l2capHeld[idx]);
            l2capHeld[idx] = NULL;
        }
        BleOnL2capClosed(idx);
        return 0;
    default:
        return 0;
    }
}

/* Host task: the core made room, so offer it the held SDUs again. */
static void onL2capReady(struct ble_npl_event *ev) {
    (void)ev;
    PlatformMutexLock(l2capLock);
    uint32_t mask = l2capReadyMask;
    l2capReadyMask = 0;
    PlatformMutexUnlock(l2capLock);
    for (uint8_t i = 0; i < L2CAP_CHANS; i++) {
        if (!(mask & (1U << i)) || l2capHeld[i] == NULL)
            continue;
        struct ble_l2cap_chan *chan = l2capChan[i];
        struct os_mbuf *sdu = l2capHeld[i];
        l2capHeld[i] = NULL;
        if (chan == NULL) {
            os_mbuf_free_chain(sdu);
            continue;
        }
        (void)l2capDeliver(chan, i, sdu);
    }
}

static void l2capServe(void) {
    if (l2capServed)
        return;
    l2capServed = true;
    if (l2capLock == NULL)
        return; /* the board registered no channel */
    PlatformMutexLock(l2capLock);
    l2capCreditRefill();
    PlatformMutexUnlock(l2capLock);
    for (uint8_t i = 0; i < L2CAP_CHANS; i++) {
        if (!l2capCfg[i].set)
            continue;
        int rc = ble_l2cap_create_server(l2capCfg[i].psm, l2capCfg[i].mtu,
                                         onL2capEvent, (void *)(uintptr_t)i);
        if (rc != 0)
            ESP_LOGE(TAG, "l2cap server psm 0x%04x: %d", l2capCfg[i].psm, rc);
    }
}

static int nimbleL2capListen(void *ctx, uint8_t chan, uint16_t psm,
                             uint16_t mtu, ble_sec_t security) {
    (void)ctx;
    if (chan >= L2CAP_CHANS)
        return -EINVAL;
    if (l2capLock == NULL) {
        l2capLock = PlatformMutexNew();
        if (l2capLock == NULL)
            return -ENOMEM;
    }
    if (mtu > l2capFlatCap) {
        uint8_t *flat = WantedMalloc(mtu);
        if (flat == NULL)
            return -ENOMEM;
        WantedFree(l2capFlat);
        l2capFlat = flat;
        l2capFlatCap = mtu;
    }
    l2capCfg[chan] = (l2cap_cfg_t){psm, mtu, security, true};
    return 0;
}

static int nimbleL2capSend(void *ctx, uint8_t chan, const uint8_t *data,
                           size_t len) {
    (void)ctx;
    if (chan >= L2CAP_CHANS)
        return -EINVAL;
    PlatformMutexLock(l2capLock);
    struct os_mbuf *tx = os_msys_get_pkthdr((uint16_t)len, 0);
    if (tx == NULL || os_mbuf_append(tx, data, (uint16_t)len) != 0) {
        PlatformMutexUnlock(l2capLock);
        os_mbuf_free_chain(tx);
        return -EAGAIN; /* the pool is busy; the caller waits and retries */
    }
    struct ble_l2cap_chan *c = l2capChan[chan];
    int rc = c == NULL ? BLE_HS_ENOTCONN : ble_l2cap_send(c, tx);
    PlatformMutexUnlock(l2capLock);
    /* Stalled: the stack holds the SDU and finishes it as credits arrive. */
    if (rc == 0 || rc == BLE_HS_ESTALLED)
        return 0;
    /* On any other result the mbuf is still ours. */
    os_mbuf_free_chain(tx);
    if (rc == BLE_HS_EBUSY)
        return -EAGAIN; /* the previous SDU is still going out */
    return rc == BLE_HS_ENOTCONN ? -ENOTCONN : -EIO;
}

static int nimbleL2capDisconnect(void *ctx, uint8_t chan) {
    (void)ctx;
    if (chan >= L2CAP_CHANS)
        return -EINVAL;
    PlatformMutexLock(l2capLock);
    struct ble_l2cap_chan *c = l2capChan[chan];
    int rc = c == NULL ? BLE_HS_ENOTCONN : ble_l2cap_disconnect(c);
    PlatformMutexUnlock(l2capLock);
    return rc == 0 ? 0 : -ENOTCONN;
}

static int nimbleL2capRxReady(void *ctx, uint8_t chan) {
    (void)ctx;
    if (chan >= L2CAP_CHANS)
        return -EINVAL;
    PlatformMutexLock(l2capLock);
    l2capReadyMask |= 1U << chan;
    PlatformMutexUnlock(l2capLock);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &l2capReadyEv);
    return 0;
}
#endif

static int nimbleInit(void *ctx) {
    (void)ctx;
    esp_err_t nvsErr = nvs_flash_init();
    if (nvsErr == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvsErr == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvsErr = nvs_flash_erase();
        if (nvsErr == ESP_OK)
            nvsErr = nvs_flash_init();
    }
    if (nvsErr != ESP_OK) {
        ESP_LOGE(TAG, "nvs init failed: %s", esp_err_to_name(nvsErr));
        return -EIO;
    }

    esp_err_t portErr = nimble_port_init();
    if (portErr != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(portErr));
        return -EIO;
    }

    ble_hs_cfg.reset_cb = onReset;
    ble_hs_cfg.sync_cb = onSync;
    ble_hs_cfg.store_status_cb = onStoreStatus;
#ifdef CONFIG_WANTED_BLE_L2CAP
    ble_npl_event_init(&l2capReadyEv, onL2capReady, NULL);
#endif
    setPeerSmCfg();
    ble_store_config_init();

#if defined(CONFIG_WANTED_BLE_GATT) || defined(CONFIG_WANTED_BLE_CENTRAL)
    ble_att_set_preferred_mtu(CONFIG_WANTED_BLE_PREFERRED_MTU);
#endif
#ifdef CONFIG_WANTED_BLE_GATT
    ble_svc_gap_init();
    ble_svc_gatt_init();

    if (gattBuilt) {
        int rc = ble_gatts_count_cfg(gattSvcs);
        if (rc != 0) {
            ESP_LOGE(TAG, "ble_gatts_count_cfg failed: %d", rc);
            return -EINVAL;
        }
        rc = ble_gatts_add_svcs(gattSvcs);
        if (rc != 0) {
            ESP_LOGE(TAG, "ble_gatts_add_svcs failed: %d", rc);
            return -EINVAL;
        }
    }
#endif

    nimble_port_freertos_init(hostTask);
    return 0;
}

#ifdef CONFIG_WANTED_BLE_GATT
static int nimblePeerAdvStart(void *ctx, const ble_adv_cfg_t *cfg) {
    (void)ctx;
    struct ble_hs_adv_fields fields;
    struct ble_hs_adv_fields rsp;
    struct ble_gap_adv_params params;
    ble_uuid16_t u16;
    ble_uuid128_t u128;

    memset(&fields, 0, sizeof(fields));
    memset(&rsp, 0, sizeof(rsp));
    memset(&params, 0, sizeof(params));

    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    if (cfg->filterAccept) {
        ble_addr_t peers[CONFIG_WANTED_BLE_MAX_BONDS];
        int cnt = 0;
        if (ble_store_util_bonded_peers(peers, &cnt,
                                        CONFIG_WANTED_BLE_MAX_BONDS) == 0 &&
            cnt > 0) {
            ble_gap_wl_set(peers, (uint8_t)cnt);
        }
        params.filter_policy = BLE_HCI_ADV_FILT_BOTH;
    } else {
        params.filter_policy = BLE_HCI_ADV_FILT_NONE;
    }

    char devName[BLE_PREFIX_MAX + 6];
    if (cfg->withName) {
        if (cfg->hasPrimarySvc) {
            if (!cfg->primarySvcUuid.is128) {
                u16.u.type = BLE_UUID_TYPE_16;
                u16.value = cfg->primarySvcUuid.u16;
                fields.uuids16 = &u16;
                fields.num_uuids16 = 1;
                fields.uuids16_is_complete = 1;
            } else {
                u128.u.type = BLE_UUID_TYPE_128;
                for (size_t i = 0; i < 16; i++)
                    u128.value[i] = cfg->primarySvcUuid.u128[15 - i];
                fields.uuids128 = &u128;
                fields.num_uuids128 = 1;
                fields.uuids128_is_complete = 1;
            }
        }
        uint16_t tail =
            hasIdAddr
                ? (uint16_t)(((uint16_t)idAddrCache[BLE_ADDR_LEN - 2] << 8) |
                             idAddrCache[BLE_ADDR_LEN - 1])
                : 0;
        int n = snprintf(devName, sizeof(devName), "%s-%04X", cfg->namePrefix,
                         (unsigned)tail);
        if (n > 0) {
            rsp.name = (const uint8_t *)devName;
            rsp.name_len = (uint8_t)n;
            rsp.name_is_complete = 1;
            ble_svc_gap_device_name_set(devName);
        }
    }

#if MYNEWT_VAL(BLE_EXT_ADV)
    struct ble_gap_ext_adv_params extParams;
    memset(&extParams, 0, sizeof(extParams));
    extParams.legacy_pdu = 1;
    extParams.connectable = 1;
    extParams.scannable = 1;
    extParams.own_addr_type = ownAddrType;
    extParams.filter_policy = params.filter_policy;
    extParams.primary_phy = BLE_HCI_LE_PHY_1M;
    extParams.secondary_phy = BLE_HCI_LE_PHY_1M;
    extParams.itvl_min = ((uint32_t)cfg->intervalMs * 8U) / 5U;
    extParams.itvl_max = extParams.itvl_min;

    if (ble_gap_ext_adv_active(0))
        (void)ble_gap_ext_adv_stop(0);
    if (ble_gap_ext_adv_configure(0, &extParams, NULL, onPeerGapEvent, NULL) !=
        0)
        return -EIO;

    uint8_t advFlat[BLE_HS_ADV_MAX_SZ];
    uint8_t rspFlat[BLE_HS_ADV_MAX_SZ];
    uint8_t advLen = 0;
    uint8_t rspLen = 0;
    if (ble_hs_adv_set_fields(&fields, advFlat, &advLen, sizeof(advFlat)) !=
            0 ||
        ble_hs_adv_set_fields(&rsp, rspFlat, &rspLen, sizeof(rspFlat)) != 0)
        return -EINVAL;

    struct os_mbuf *advOm = ble_hs_mbuf_from_flat(advFlat, advLen);
    if (advOm == NULL)
        return -ENOMEM;
    if (ble_gap_ext_adv_set_data(0, advOm) != 0)
        return -EINVAL;
    struct os_mbuf *rspOm = ble_hs_mbuf_from_flat(rspFlat, rspLen);
    if (rspOm == NULL)
        return -ENOMEM;
    if (ble_gap_ext_adv_rsp_set_data(0, rspOm) != 0)
        return -EINVAL;

    int rc = ble_gap_ext_adv_start(0, 0, 0);
    return rc == 0 ? 0 : -EIO;
#else
    if (ble_gap_adv_set_fields(&fields) != 0 ||
        ble_gap_adv_rsp_set_fields(&rsp) != 0)
        return -EINVAL;

    uint16_t itvl = (uint16_t)(((uint32_t)cfg->intervalMs * 8U) / 5U);
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = itvl;
    params.itvl_max = itvl;

    int rc = ble_gap_adv_start(ownAddrType, NULL, BLE_HS_FOREVER, &params,
                               onPeerGapEvent, NULL);
    return rc == 0 ? 0 : -EIO;
#endif
}

static int nimblePeerAdvStop(void *ctx) {
    (void)ctx;
#if MYNEWT_VAL(BLE_EXT_ADV)
    int rc = ble_gap_ext_adv_stop(0);
#else
    int rc = ble_gap_adv_stop();
#endif
    return (rc == 0 || rc == BLE_HS_EALREADY) ? 0 : -EIO;
}

static int nimbleDisconnect(void *ctx) {
    (void)ctx;
    if (connHandle == BLE_HS_CONN_HANDLE_NONE)
        return 0;
    int rc = ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
    return rc == 0 ? 0 : -EIO;
}

static int mapTxErr(int rc) {
    if (rc == BLE_HS_ENOMEM)
        return -EAGAIN;
    if (rc == BLE_HS_ENOTCONN)
        return -ENOTCONN;
    return -EIO;
}

static int nimbleNotify(void *ctx, uint16_t chrIdx, const uint8_t *data,
                        size_t len) {
    (void)ctx;
    if (connHandle == BLE_HS_CONN_HANDLE_NONE || chrIdx >= chrTotalCount)
        return -ENOTCONN;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (om == NULL)
        return -EAGAIN;
    int rc = ble_gatts_notify_custom(connHandle, chrValHandles[chrIdx], om);
    return rc == 0 ? 0 : mapTxErr(rc);
}

static int nimbleIndicate(void *ctx, uint16_t chrIdx, const uint8_t *data,
                          size_t len) {
    (void)ctx;
    if (connHandle == BLE_HS_CONN_HANDLE_NONE || chrIdx >= chrTotalCount)
        return -ENOTCONN;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (om == NULL)
        return -EAGAIN;
    int rc = ble_gatts_indicate_custom(connHandle, chrValHandles[chrIdx], om);
    return rc == 0 ? 0 : mapTxErr(rc);
}

static int nimblePairReply(void *ctx, bool confirm) {
    (void)ctx;
    if (connHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    struct ble_sm_io pkey;
    memset(&pkey, 0, sizeof(pkey));
    pkey.action = BLE_SM_IOACT_NUMCMP;
    pkey.numcmp_accept = confirm ? 1 : 0;
    int rc = ble_sm_inject_io(connHandle, &pkey);
    return rc == 0 ? 0 : -EIO;
}
#endif

static int nimbleBondList(void *ctx, ble_bond_t *out, size_t cap,
                          size_t *count) {
    (void)ctx;
    ble_addr_t peers[CONFIG_WANTED_BLE_MAX_BONDS];
    int n = 0;
    int rc =
        ble_store_util_bonded_peers(peers, &n, CONFIG_WANTED_BLE_MAX_BONDS);
    if (rc != 0)
        return -EIO;
    size_t copy = (size_t)n < cap ? (size_t)n : cap;
    for (size_t i = 0; i < copy; i++) {
        addrToCore(peers[i].val, out[i].addr);
        out[i].lastSeen = 0;
    }
    *count = copy;
    return 0;
}

static int nimbleBondDelete(void *ctx, const uint8_t addr[BLE_ADDR_LEN]) {
    (void)ctx;
    ble_addr_t peers[CONFIG_WANTED_BLE_MAX_BONDS];
    int n = 0;
    if (ble_store_util_bonded_peers(peers, &n, CONFIG_WANTED_BLE_MAX_BONDS) !=
        0)
        return -EIO;
    for (int i = 0; i < n; i++) {
        uint8_t cur[BLE_ADDR_LEN];
        addrToCore(peers[i].val, cur);
        if (memcmp(cur, addr, BLE_ADDR_LEN) == 0)
            return ble_store_util_delete_peer(&peers[i]) == 0 ? 0 : -EIO;
    }
    return -ENOENT;
}

static int nimbleBondDeleteAll(void *ctx) {
    (void)ctx;
    /* Delete per peer so ble_store_clear() does not wipe the local IRK. */
    ble_addr_t peers[CONFIG_WANTED_BLE_MAX_BONDS];
    int n = 0;
    if (ble_store_util_bonded_peers(peers, &n, CONFIG_WANTED_BLE_MAX_BONDS) !=
        0)
        return -EIO;
    for (int i = 0; i < n; i++) {
        if (ble_store_util_delete_peer(&peers[i]) != 0)
            return -EIO;
    }
    return 0;
}

#ifdef CONFIG_WANTED_BLE_SCAN
static int startScanGap(bool active) {
#if MYNEWT_VAL(BLE_EXT_ADV)
    struct ble_gap_ext_disc_params p;
    memset(&p, 0, sizeof(p));
    p.itvl = 0x50;
    p.window = 0x30;
    p.passive = active ? 0 : 1;
    int rc = ble_gap_ext_disc(ownAddrType, 0, 0, 0, BLE_HCI_SCAN_FILT_NO_WL, 0,
                              &p, &p, onScanGapEvent, NULL);
#else
    struct ble_gap_disc_params p;
    memset(&p, 0, sizeof(p));
    p.itvl = 0x50;
    p.window = 0x30;
    p.filter_policy = BLE_HCI_SCAN_FILT_NO_WL;
    p.passive = active ? 0 : 1;
    p.filter_duplicates = 0;
    int rc =
        ble_gap_disc(ownAddrType, BLE_HS_FOREVER, &p, onScanGapEvent, NULL);
#endif
    return rc == 0 ? 0 : -EIO;
}

static int nimbleScanStart(void *ctx, bool active,
                           const ble_addr_filter_t *filter) {
    (void)ctx;
    scanActiveMode = active;
    if (filter != NULL)
        scanFilter = *filter;
    else
        memset(&scanFilter, 0, sizeof(scanFilter));
#if MYNEWT_VAL(BLE_EXT_ADV)
    evictAllExtSlots();
#endif
    scanActive = true;
    int rc = startScanGap(active);
    if (rc < 0)
        scanActive = false;
    return rc;
}

static int nimbleScanStop(void *ctx) {
    (void)ctx;
    scanActive = false;
#ifdef CONFIG_WANTED_BLE_CENTRAL
    scanPausedForConn = false;
#endif
    int rc = ble_gap_disc_cancel();
    return (rc == 0 || rc == BLE_HS_EALREADY) ? 0 : -EIO;
}
#endif

#ifdef CONFIG_WANTED_BLE_CENTRAL
static void resumeScanIfPaused(void) {
#ifdef CONFIG_WANTED_BLE_SCAN
    /* Stay paused if the stack refuses, so the next event retries. */
    if (scanPausedForConn && (!scanActive || startScanGap(scanActiveMode) == 0))
        scanPausedForConn = false;
#endif
}

static uint8_t extractAttErr(int status) {
    if (status >= BLE_HS_ERR_ATT_BASE && status < BLE_HS_ERR_ATT_BASE + 0x100)
        return (uint8_t)(status - BLE_HS_ERR_ATT_BASE);
    return 0;
}

static void startDiscNextChrDsc(void);
static void startDiscNextSvc(void);

static int onCentralDscCb(uint16_t handle, const struct ble_gatt_error *error,
                          uint16_t chrValHandle, const struct ble_gatt_dsc *dsc,
                          void *arg) {
    (void)handle;
    (void)chrValHandle;
    (void)arg;
    if (cenChrIdx >= cenChrCount) {
        BleOnCentralDiscDone(-EIO);
        return BLE_HS_EDONE;
    }
    if (error->status == 0 && dsc != NULL) {
        if (dsc->uuid.u.type == BLE_UUID_TYPE_16 &&
            dsc->uuid.u16.value == 0x2902)
            cenChrs[cenChrIdx].cccdHandle = dsc->handle;
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        const cen_disc_chr_t *c = &cenChrs[cenChrIdx];
        BleOnCentralDiscChr(cenSvcs[cenSvcIdx].startHandle, c->valHandle,
                            c->cccdHandle, c->props, &c->uuid);
        cenChrIdx++;
        startDiscNextChrDsc();
        return 0;
    }
    BleOnCentralDiscDone(-EIO);
    return BLE_HS_EDONE;
}

static void startDiscNextChrDsc(void) {
    while (cenChrIdx < cenChrCount) {
        const cen_disc_chr_t *c = &cenChrs[cenChrIdx];
        if ((c->props &
             (BLE_CENTRAL_PROP_NOTIFY | BLE_CENTRAL_PROP_INDICATE)) &&
            c->valHandle < c->endHandle) {
            int rc =
                ble_gattc_disc_all_dscs(centralConnHandle, c->valHandle,
                                        c->endHandle, onCentralDscCb, NULL);
            if (rc != 0)
                BleOnCentralDiscDone(-EIO);
            return;
        }
        BleOnCentralDiscChr(cenSvcs[cenSvcIdx].startHandle, c->valHandle, 0,
                            c->props, &c->uuid);
        cenChrIdx++;
    }
    cenSvcIdx++;
    startDiscNextSvc();
}

static int onCentralChrCb(uint16_t handle, const struct ble_gatt_error *error,
                          const struct ble_gatt_chr *chr, void *arg) {
    (void)handle;
    (void)arg;
    if (error->status == 0 && chr != NULL) {
        if (cenChrCount > 0 && !cenChrsClosed)
            cenChrs[cenChrCount - 1U].endHandle =
                (uint16_t)(chr->def_handle - 1U);
        if (cenChrCount < CEN_MAX_SVC_CHRS) {
            cen_disc_chr_t *c = &cenChrs[cenChrCount++];
            memset(c, 0, sizeof(*c));
            c->valHandle = chr->val_handle;
            c->props = chr->properties;
            fromNimbleUuid(&chr->uuid, &c->uuid);
        } else {
            cenChrsClosed = true;
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        if (cenChrCount > 0 && !cenChrsClosed)
            cenChrs[cenChrCount - 1U].endHandle = cenSvcs[cenSvcIdx].endHandle;
        cenChrIdx = 0;
        startDiscNextChrDsc();
        return 0;
    }
    BleOnCentralDiscDone(-EIO);
    return BLE_HS_EDONE;
}

static void startDiscNextSvc(void) {
    if (cenSvcIdx < cenSvcCount) {
        cenChrCount = 0;
        cenChrIdx = 0;
        cenChrsClosed = false;
        int rc = ble_gattc_disc_all_chrs(
            centralConnHandle, cenSvcs[cenSvcIdx].startHandle,
            cenSvcs[cenSvcIdx].endHandle, onCentralChrCb, NULL);
        if (rc != 0)
            BleOnCentralDiscDone(-EIO);
        return;
    }
    BleOnCentralDiscDone(0);
}

static int onCentralSvcCb(uint16_t handle, const struct ble_gatt_error *error,
                          const struct ble_gatt_svc *svc, void *arg) {
    (void)handle;
    (void)arg;
    if (error->status == 0 && svc != NULL) {
        wanted_ble_uuid_t uuid;
        fromNimbleUuid(&svc->uuid, &uuid);
        BleOnCentralDiscSvc(svc->start_handle, svc->end_handle, &uuid);
        if (cenSvcCount < CEN_MAX_SVCS) {
            cenSvcs[cenSvcCount].startHandle = svc->start_handle;
            cenSvcs[cenSvcCount].endHandle = svc->end_handle;
            cenSvcCount++;
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        cenSvcIdx = 0;
        startDiscNextSvc();
        return 0;
    }
    BleOnCentralDiscDone(-EIO);
    return BLE_HS_EDONE;
}

static int onCentralMtuCb(uint16_t handle, const struct ble_gatt_error *error,
                          uint16_t mtu, void *arg) {
    (void)arg;
    if (error->status == 0 && mtu > 0)
        BleOnCentralMtu(mtu);
    if (ble_gattc_disc_all_svcs(handle, onCentralSvcCb, NULL) != 0)
        BleOnCentralDiscDone(-EIO);
    return 0;
}

static const char *disconnectReason(int reason, char *buf, size_t cap) {
    switch (reason) {
    case BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO):
        return "supervision_timeout";
    case BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM):
    case BLE_HS_HCI_ERR(BLE_ERR_RD_CONN_TERM_RESRCS):
    case BLE_HS_HCI_ERR(BLE_ERR_RD_CONN_TERM_PWROFF):
        return "remote_terminated";
    case BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL):
        return "local";
    case BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL):
    case BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_MIC):
        return "auth_failed";
    case BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT):
        return "connect_failed";
    default:
        break;
    }
    if (reason > BLE_HS_ERR_HCI_BASE && reason < BLE_HS_ERR_HCI_BASE + 0x100) {
        snprintf(buf, cap, "hci_0x%02x",
                 (unsigned)(reason - BLE_HS_ERR_HCI_BASE));
        return buf;
    }
    return "disconnected";
}

static int onCentralGapEvent(struct ble_gap_event *event, void *arg) {
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        resumeScanIfPaused();
        if (event->connect.status == 0) {
            centralConnHandle = event->connect.conn_handle;
            centralPairing = false;
            centralPairAction = 0;
            centralPeerBonded = false;
            if (ble_gap_conn_find(centralConnHandle, &desc) == 0) {
                struct ble_store_key_sec key;
                struct ble_store_value_sec val;
                memset(&key, 0, sizeof(key));
                key.peer_addr = desc.peer_id_addr;
                centralPeerBonded = ble_store_read_peer_sec(&key, &val) == 0;
            }
            /* The core gave up before the link formed; end it. */
            if (!BleOnCentralConnected(ble_att_mtu(centralConnHandle)))
                (void)ble_gap_terminate(centralConnHandle,
                                        BLE_ERR_REM_USER_CONN_TERM);
        } else {
            centralConnHandle = BLE_HS_CONN_HANDLE_NONE;
            BleOnCentralConnectFailed(event->connect.status == BLE_HS_ETIMEOUT
                                          ? "timeout"
                                          : "connect_failed");
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT: {
        char reasonBuf[16];
        centralConnHandle = BLE_HS_CONN_HANDLE_NONE;
        centralPairing = false;
        centralPairAction = 0;
        setPeerSmCfg();
        resumeScanIfPaused();
        BleOnCentralDisconnected(disconnectReason(
            event->disconnect.reason, reasonBuf, sizeof(reasonBuf)));
        return 0;
    }

    case BLE_GAP_EVENT_MTU:
        BleOnCentralMtu(event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint8_t buf[BLE_GATT_MAX_LEN];
        uint16_t total = OS_MBUF_PKTLEN(event->notify_rx.om);
        if (total > sizeof(buf))
            return 0;
        if (total > 0 &&
            os_mbuf_copydata(event->notify_rx.om, 0, total, buf) != 0)
            return 0;
        BleOnCentralNotify(event->notify_rx.attr_handle, buf, total);
        return 0;
    }

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        /* The pairing has read its configuration; a new peer pairing
         * must not inherit it. */
        setPeerSmCfg();
        if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            centralPairAction = BLE_SM_IOACT_NUMCMP;
            BleOnCentralPairCompare(event->passkey.params.numcmp);
        } else if (event->passkey.params.action == BLE_SM_IOACT_INPUT) {
            centralPairAction = BLE_SM_IOACT_INPUT;
            BleOnCentralPairPasskey();
        } else if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io;
            memset(&io, 0, sizeof(io));
            io.action = BLE_SM_IOACT_DISP;
            io.passkey = esp_random() % CEN_PASSKEY_MOD;
            centralPairAction = BLE_SM_IOACT_DISP;
            if (ble_sm_inject_io(event->passkey.conn_handle, &io) == 0)
                BleOnCentralPairDisplay(io.passkey);
            else
                ble_gap_terminate(event->passkey.conn_handle,
                                  BLE_ERR_AUTH_FAIL);
        } else {
            ble_gap_terminate(event->passkey.conn_handle,
                              BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        setPeerSmCfg();
        bool ok =
            event->enc_change.status == 0 &&
            ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0 &&
            desc.sec_state.encrypted;
        /* A peripheral's Security Request pairs with the peer-role
         * configuration; the central link never keeps a new bond. */
        if (ok && desc.sec_state.bonded && !centralPeerBonded)
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
        if (ok) {
            ble_central_sec_t sec = BLE_CENTRAL_SEC_ENCRYPTED;
            if (desc.sec_state.authenticated) {
                sec = (centralPairAction == BLE_SM_IOACT_NUMCMP)
                          ? BLE_CENTRAL_SEC_LESC
                          : BLE_CENTRAL_SEC_AUTHENTICATED;
            }
            BleOnCentralPairResult(true, sec, NULL);
        } else if (centralPairing || centralPairAction != 0) {
            /* The stack's own 30 s pairing timeout reaches the wapp as the
             * same timeout the core reports for an unanswered prompt. */
            BleOnCentralPairResult(false, BLE_CENTRAL_SEC_NONE,
                                   event->enc_change.status == BLE_HS_ETIMEOUT
                                       ? "timeout"
                                       : "auth_failed");
        }
        centralPairing = false;
        centralPairAction = 0;
        return 0;
    }

    default:
        return 0;
    }
}

static int nimbleCentralConnect(void *ctx, const uint8_t addr[BLE_ADDR_LEN],
                                ble_addr_type_t addrType, uint16_t timeoutMs) {
    (void)ctx;
    if (centralConnHandle != BLE_HS_CONN_HANDLE_NONE)
        return -EISCONN;
#ifdef CONFIG_WANTED_BLE_SCAN
    if (ble_gap_disc_active()) {
        scanPausedForConn = true;
        (void)ble_gap_disc_cancel();
    }
#endif
    ble_addr_t peer;
    peer.type =
        addrType == WANTED_BLE_ADDR_RANDOM ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    addrFromCore(addr, peer.val);
    int rc = ble_gap_connect(ownAddrType, &peer, timeoutMs, NULL,
                             onCentralGapEvent, NULL);
    if (rc != 0) {
        resumeScanIfPaused();
        return rc == BLE_HS_EBUSY ? -EBUSY : -EIO;
    }
    return 0;
}

static int nimbleCentralDisconnect(void *ctx) {
    (void)ctx;
    if (centralConnHandle != BLE_HS_CONN_HANDLE_NONE) {
        int rc =
            ble_gap_terminate(centralConnHandle, BLE_ERR_REM_USER_CONN_TERM);
        return (rc == 0 || rc == BLE_HS_ENOTCONN) ? 0 : -EIO;
    }
    if (ble_gap_conn_active()) {
        /* The CONNECT event that ends the attempt resumes a paused scan. */
        int rc = ble_gap_conn_cancel();
        return (rc == 0 || rc == BLE_HS_EALREADY) ? 0 : -EIO;
    }
    resumeScanIfPaused();
    return 0;
}

static int nimbleGattcDiscover(void *ctx) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    cenSvcCount = 0;
    cenSvcIdx = 0;
    cenChrCount = 0;
    cenChrIdx = 0;
    int rc = ble_gattc_exchange_mtu(centralConnHandle, onCentralMtuCb, NULL);
    if (rc == 0)
        return 0;
    return ble_gattc_disc_all_svcs(centralConnHandle, onCentralSvcCb, NULL) == 0
               ? 0
               : -EIO;
}

static int onCentralReadCb(uint16_t handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg) {
    (void)handle;
    (void)arg;
    if (error->status == 0) {
        if (attr != NULL && attr->om != NULL) {
            uint16_t chunk = OS_MBUF_PKTLEN(attr->om);
            if (cenReadLen + chunk > sizeof(cenReadBuf)) {
                BleOnCentralReadDone(-EMSGSIZE, 0, NULL, 0);
                return BLE_HS_EDONE;
            }
            if (chunk > 0 && os_mbuf_copydata(attr->om, 0, chunk,
                                              cenReadBuf + cenReadLen) != 0) {
                BleOnCentralReadDone(-EIO, 0, NULL, 0);
                return BLE_HS_EDONE;
            }
            cenReadLen += chunk;
        }
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        BleOnCentralReadDone(0, 0, cenReadBuf, cenReadLen);
        return 0;
    }
    BleOnCentralReadDone(-EIO, extractAttErr(error->status), NULL, 0);
    return 0;
}

static int nimbleGattcRead(void *ctx, uint16_t valHandle) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    cenReadLen = 0;
    int rc = ble_gattc_read_long(centralConnHandle, valHandle, 0,
                                 onCentralReadCb, NULL);
    return rc == 0 ? 0 : -EIO;
}

static int onCentralWriteCb(uint16_t handle, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg) {
    (void)handle;
    (void)attr;
    (void)arg;
    BleOnCentralWriteDone(error->status == 0 ? 0 : -EIO,
                          extractAttErr(error->status));
    return 0;
}

static int nimbleGattcWrite(void *ctx, uint16_t valHandle, const uint8_t *data,
                            size_t len) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    uint16_t mtu = ble_att_mtu(centralConnHandle);
    if (mtu > 3 && len <= (size_t)(mtu - 3U)) {
        int rc = ble_gattc_write_flat(centralConnHandle, valHandle, data,
                                      (uint16_t)len, onCentralWriteCb, NULL);
        return rc == 0 ? 0 : -EIO;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (om == NULL)
        return -ENOMEM;
    int rc = ble_gattc_write_long(centralConnHandle, valHandle, 0, om,
                                  onCentralWriteCb, NULL);
    return rc == 0 ? 0 : -EIO;
}

static int nimbleGattcWriteCmd(void *ctx, uint16_t valHandle,
                               const uint8_t *data, size_t len) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    int rc = ble_gattc_write_no_rsp_flat(centralConnHandle, valHandle, data,
                                         (uint16_t)len);
    if (rc == 0)
        return 0;
    if (rc == BLE_HS_ENOMEM)
        return -EAGAIN;
    return -EIO;
}

static int onCentralSubCb(uint16_t handle, const struct ble_gatt_error *error,
                          struct ble_gatt_attr *attr, void *arg) {
    (void)handle;
    (void)attr;
    (void)arg;
    BleOnCentralSubscribeDone(error->status == 0 ? 0 : -EIO,
                              extractAttErr(error->status));
    return 0;
}

static int nimbleGattcSubscribe(void *ctx, uint16_t cccdHandle,
                                ble_sub_mode_t mode) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    uint8_t val[2] = {0, 0};
    if (mode == BLE_SUB_NOTIFY)
        val[0] = 1;
    else if (mode == BLE_SUB_INDICATE)
        val[0] = 2;
    int rc = ble_gattc_write_flat(centralConnHandle, cccdHandle, val,
                                  sizeof(val), onCentralSubCb, NULL);
    return rc == 0 ? 0 : -EIO;
}

static int nimbleCentralPair(void *ctx) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    setCentralSmCfg();
    centralPairing = true;
    centralPairAction = 0;
    int rc = ble_gap_security_initiate(centralConnHandle);
    if (rc != 0) {
        centralPairing = false;
        setPeerSmCfg();
        return -EIO;
    }
    return 0;
}

static int nimbleCentralPairReply(void *ctx, bool confirm) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    struct ble_sm_io pkey;
    memset(&pkey, 0, sizeof(pkey));
    pkey.action = BLE_SM_IOACT_NUMCMP;
    pkey.numcmp_accept = confirm ? 1 : 0;
    return ble_sm_inject_io(centralConnHandle, &pkey) == 0 ? 0 : -EIO;
}

static int nimbleCentralPairCancel(void *ctx) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    if (centralPairAction == BLE_SM_IOACT_NUMCMP)
        return nimbleCentralPairReply(ctx, false);
    /* NimBLE cannot decline a passkey; end the link instead. */
    if (centralPairAction == BLE_SM_IOACT_INPUT ||
        centralPairAction == BLE_SM_IOACT_DISP)
        return ble_gap_terminate(centralConnHandle, BLE_ERR_AUTH_FAIL) == 0
                   ? 0
                   : -EIO;
    return 0;
}

static int nimbleCentralPasskey(void *ctx, uint32_t passkey) {
    (void)ctx;
    if (centralConnHandle == BLE_HS_CONN_HANDLE_NONE)
        return -ENOTCONN;
    struct ble_sm_io pkey;
    memset(&pkey, 0, sizeof(pkey));
    pkey.action = BLE_SM_IOACT_INPUT;
    pkey.passkey = passkey;
    return ble_sm_inject_io(centralConnHandle, &pkey) == 0 ? 0 : -EIO;
}
#endif

static const ble_backing_ops_t nimbleOps = {
    .init = nimbleInit,
#ifdef CONFIG_WANTED_BLE_GATT
    .peer_adv_start = nimblePeerAdvStart,
    .peer_adv_stop = nimblePeerAdvStop,
    .disconnect = nimbleDisconnect,
    .gatt_register = nimbleGattRegister,
    .notify = nimbleNotify,
    .indicate = nimbleIndicate,
    .pair_reply = nimblePairReply,
#endif
#ifdef CONFIG_WANTED_BLE_L2CAP
    .l2cap_listen = nimbleL2capListen,
    .l2cap_send = nimbleL2capSend,
    .l2cap_disconnect = nimbleL2capDisconnect,
    .l2cap_rx_ready = nimbleL2capRxReady,
#endif
    .bond_list = nimbleBondList,
    .bond_delete = nimbleBondDelete,
    .bond_delete_all = nimbleBondDeleteAll,
#ifdef CONFIG_WANTED_BLE_SCAN
    .scan_start = nimbleScanStart,
    .scan_stop = nimbleScanStop,
#endif
#ifdef CONFIG_WANTED_BLE_CENTRAL
    .central_connect = nimbleCentralConnect,
    .central_disconnect = nimbleCentralDisconnect,
    .gattc_discover = nimbleGattcDiscover,
    .gattc_read = nimbleGattcRead,
    .gattc_write = nimbleGattcWrite,
    .gattc_write_cmd = nimbleGattcWriteCmd,
    .gattc_subscribe = nimbleGattcSubscribe,
    .central_pair = nimbleCentralPair,
    .central_pair_reply = nimbleCentralPairReply,
    .central_passkey = nimbleCentralPasskey,
    .central_pair_cancel = nimbleCentralPairCancel,
#endif
};

void EspBleRegister(void) { (void)BleRegisterBacking(&nimbleOps, NULL); }

#else
#include <esp-ble.h>

void EspBleRegister(void) {}
#endif
