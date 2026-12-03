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
#include "host/ble_hs.h"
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
#include <vfs-ble.h>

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

#ifdef CONFIG_WANTED_BLE_SCAN
static bool scanActive;
static bool scanActiveMode;
static ble_addr_filter_t scanFilter;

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
#endif
#endif

/* ── Address & UUID conversion ───────────────────────────────────────────── */

static void addrToCore(const uint8_t nim[BLE_ADDR_LEN],
                       uint8_t core[BLE_ADDR_LEN]) {
    for (size_t i = 0; i < BLE_ADDR_LEN; i++)
        core[i] = nim[BLE_ADDR_LEN - 1 - i];
}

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

static int gattAccessCb(uint16_t handle, uint16_t attrHandle,
                        struct ble_gatt_access_ctxt *ctxt, void *arg) {
    (void)attrHandle;
    uint16_t chrIdx = (uint16_t)(uintptr_t)arg;
    if (chrIdx >= chrTotalCount)
        return BLE_ATT_ERR_UNLIKELY;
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
        if (encrypted && desc.sec_state.authenticated == 0) {
            /* Just Works; NimBLE stored its keys before this event. */
            ESP_LOGW(TAG, "unauthenticated link refused");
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
               ? BLE_ADDR_RANDOM
               : BLE_ADDR_PUBLIC;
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
        if (scanActive && event->disc_complete.reason == BLE_HS_EPREEMPTED)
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
#ifdef CONFIG_WANTED_BLE_SCAN
    scanActive = false;
#if MYNEWT_VAL(BLE_EXT_ADV)
    memset(extSlots, 0, sizeof(extSlots));
#endif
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
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_YESNO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 1;
    ble_hs_cfg.sm_our_key_dist =
        BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist =
        BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();

#ifdef CONFIG_WANTED_BLE_GATT
    ble_att_set_preferred_mtu(CONFIG_WANTED_BLE_PREFERRED_MTU);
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
    memset(extSlots, 0, sizeof(extSlots));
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
    int rc = ble_gap_disc_cancel();
    return (rc == 0 || rc == BLE_HS_EALREADY) ? 0 : -EIO;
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
    .bond_list = nimbleBondList,
    .bond_delete = nimbleBondDelete,
    .bond_delete_all = nimbleBondDeleteAll,
#ifdef CONFIG_WANTED_BLE_SCAN
    .scan_start = nimbleScanStart,
    .scan_stop = nimbleScanStop,
#endif
};

void EspBleRegister(void) { (void)BleRegisterBacking(&nimbleOps, NULL); }

#else
#include <esp-ble.h>

void EspBleRegister(void) {}
#endif
