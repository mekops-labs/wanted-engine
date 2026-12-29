/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <debug_trace.h>
#include <platform.h>
#include <power-source.h>
#include <registry.h>
#include <vfs-devfs.h>
#include <vfs-drivers.h>
#include <vfs-fb.h>
#include <vfs-input.h>
#include <vfs-netfs.h>
#include <vfs-power.h>
#include <vfs-tarfs.h>
#include <wanted-api.h>
#include <wanted-autoconf.h>
#include <wanted-image-verify.h>
#include <wanted-vfs-api.h>
#include <wanted_log.h>
#include <wanted_malloc.h>
#include <wapp-burst.h>

#include <tiny-json.h>

/* The engine's parsed bootstrap config, heap-allocated on first parse rather
 * than living in static .bss: it embeds a wapp_config_t, which is large on
 * constrained targets, and the engine heap may extend into PSRAM. */
static wantedConfig_t *currentConfig = NULL;

/* Bounded copy of a (possibly NULL) JSON string value into a fixed-size config
 * field. Truncates rather than overflowing; always NUL-terminates. */
static void copyField(char *dst, size_t dstsz, const char *src) {
    snprintf(dst, dstsz, "%s", src ? src : "");
}

/* Engine clock-quality byte, defaulting to UNCALIBRATED so a wapp reading it
 * before any timing subsystem is up gets the safe answer. Single-aligned, so
 * access is naturally atomic; `volatile` stops a stale value being cached. */
static volatile uint8_t clockQuality = WANTED_CLOCK_UNCALIBRATED;

void WantedSetClockQuality(uint8_t q) {
    if (q <= WANTED_CLOCK_UNCALIBRATED)
        clockQuality = q;
}

uint8_t WantedGetClockQuality(void) { return clockQuality; }

/* /proc/clock_quality — the calibration as one `clock_quality:\t<0-3>` line,
 * in the `key:\tvalue` form of the other top-level nodes. */
int WantedProcReadClockQuality(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    if (!buf || bufLen < 1)
        return -EINVAL;
    char line[24];
    int w = snprintf(line, sizeof(line), "clock_quality:\t%u\n",
                     (unsigned)clockQuality);
    if (w < 0)
        return -EIO;
    size_t n = (size_t)w < bufLen ? (size_t)w : bufLen;
    memcpy(buf, line, n);
    return (int)n;
}

const char *StatusToString(status_t state) {
    switch (state) {
    case NOT_STARTED:
        return "not_started";
    case CREATED:
        return "created";
    case STARTING:
        return "starting";
    case RUNNING:
        return "running";
    case EXITED:
        return "exited";
    case FAILURE:
        return "failure";
    default:
        return "unknown";
    }
}

/* Scratch for one JSON parse. tiny-json allocates nothing of its own: it
 * tokenises the payload in place and fills a caller-supplied node table, and
 * the nodes point into that copy, so both live until the parse is consumed. */
typedef struct {
    char *text;
    json_t *nodes;
} json_scratch_t;

static void jsonScratchRelease(json_scratch_t *s) {
    WantedFree(s->text);
    WantedFree(s->nodes);
    s->text = NULL;
    s->nodes = NULL;
}

/* Heap, not stack: the copy and the node table together run to kilobytes, more
 * than the smallest target's task stack can absorb. */
static int jsonScratchParse(json_scratch_t *s, const char *buf, size_t bufLen,
                            json_t const **out) {
    s->text = WantedMalloc(bufLen + 1);
    s->nodes = WantedMalloc(WANTED_CTRL_JSON_NODES * sizeof(json_t));
    if (NULL == s->text || NULL == s->nodes) {
        jsonScratchRelease(s);
        return -ENOMEM;
    }

    memcpy(s->text, buf, bufLen);
    s->text[bufLen] = '\0';

    *out = json_create(s->text, s->nodes, WANTED_CTRL_JSON_NODES);
    if (!*out || JSON_OBJ != json_getType(*out)) {
        DEBUG_TRACE("can't initialize json parser");
        jsonScratchRelease(s);
        return -EINVAL;
    }

    return 0;
}

/* system.screens: each entry declares one headless in-memory screen. Every
 * field is required, and an entry the engine cannot honour fails the parse. */
static int declareScreens(json_t const *list) {
#ifdef CONFIG_WANTED_VFS_FB
    if (JSON_ARRAY != json_getType(list))
        return -EINVAL;

    for (json_t const *e = json_getChild(list); e; e = json_getSibling(e)) {
        if (JSON_OBJ != json_getType(e))
            return -EINVAL;

        json_t const *w = json_getProperty(e, "width");
        json_t const *h = json_getProperty(e, "height");
        const char *name = json_getPropertyValue(e, "name");
        const char *format = json_getPropertyValue(e, "format");
        if (!name || !format || !w || JSON_INTEGER != json_getType(w) || !h ||
            JSON_INTEGER != json_getType(h))
            return -EINVAL;
        if (json_getInteger(w) < 1 || json_getInteger(w) > UINT16_MAX ||
            json_getInteger(h) < 1 || json_getInteger(h) > UINT16_MAX)
            return -EINVAL;

        fb_screen_desc_t desc = {0};
        desc.name = name;
        desc.width = (uint16_t)json_getInteger(w);
        desc.height = (uint16_t)json_getInteger(h);
        if (strcmp(format, "rgb565") == 0)
            desc.format = FB_FORMAT_RGB565;
        else if (strcmp(format, "rgb888") == 0)
            desc.format = FB_FORMAT_RGB888;
        else if (strcmp(format, "mono1") == 0)
            desc.format = FB_FORMAT_MONO1;
        else if (strcmp(format, "gray4") == 0)
            desc.format = FB_FORMAT_GRAY4;
        else
            return -EINVAL;

        int rc = FbScreenRegister(&desc);
        if (rc < 0)
            return rc;
    }
    return 0;
#else
    (void)list;
    return -ENODEV;
#endif
}

#ifdef CONFIG_WANTED_VFS_INPUT
/* One `types` entry of an input device declaration. */
static int inputTypeBit(const char *name) {
    if (name == NULL)
        return 0;
    if (strcmp(name, "key") == 0)
        return INPUT_TYPE_KEY;
    if (strcmp(name, "text") == 0)
        return INPUT_TYPE_TEXT;
    if (strcmp(name, "rel") == 0)
        return INPUT_TYPE_REL;
    if (strcmp(name, "abs") == 0)
        return INPUT_TYPE_ABS;
    return 0;
}

/* One `axes` entry: {name: "x" | "y", min, max}, every field required. */
static int parseAxis(json_t const *e, input_axis_t *out) {
    if (JSON_OBJ != json_getType(e))
        return -EINVAL;

    const char *name = json_getPropertyValue(e, "name");
    json_t const *min = json_getProperty(e, "min");
    json_t const *max = json_getProperty(e, "max");
    if (!name || !min || !max || JSON_INTEGER != json_getType(min) ||
        JSON_INTEGER != json_getType(max))
        return -EINVAL;

    if (strcmp(name, "x") == 0)
        out->code = ABS_X;
    else if (strcmp(name, "y") == 0)
        out->code = ABS_Y;
    else
        return -EINVAL;

    int64_t lo = json_getInteger(min);
    int64_t hi = json_getInteger(max);
    if (lo < INT32_MIN || lo > INT32_MAX || hi < INT32_MIN || hi > INT32_MAX)
        return -EINVAL;
    out->min = (int32_t)lo;
    out->max = (int32_t)hi;
    return 0;
}
#endif

/* system.inputs: each entry declares one virtual input device fed only through
 * inject. Every field is required, `axes` exactly when `types` has abs, and an
 * entry the engine cannot honour fails the parse. */
static int declareInputs(json_t const *list) {
#ifdef CONFIG_WANTED_VFS_INPUT
    if (JSON_ARRAY != json_getType(list))
        return -EINVAL;

    for (json_t const *e = json_getChild(list); e; e = json_getSibling(e)) {
        if (JSON_OBJ != json_getType(e))
            return -EINVAL;

        json_t const *types = json_getProperty(e, "types");
        const char *name = json_getPropertyValue(e, "name");
        const char *keymap = json_getPropertyValue(e, "keymap");
        if (!name || !keymap || !types || JSON_ARRAY != json_getType(types))
            return -EINVAL;

        input_device_desc_t desc = {0};
        desc.name = name;
        desc.keymap = keymap;
        for (json_t const *t = json_getChild(types); t;
             t = json_getSibling(t)) {
            int bit = JSON_TEXT == json_getType(t)
                          ? inputTypeBit(json_getValue(t))
                          : 0;
            if (bit == 0)
                return -EINVAL;
            desc.types |= (uint8_t)bit;
        }

        input_axis_t axes[INPUT_AXES_MAX];
        json_t const *axesList = json_getProperty(e, "axes");
        if (axesList) {
            if (JSON_ARRAY != json_getType(axesList) ||
                (desc.types & INPUT_TYPE_ABS) == 0)
                return -EINVAL;
            for (json_t const *a = json_getChild(axesList); a;
                 a = json_getSibling(a)) {
                if (desc.axisCount >= INPUT_AXES_MAX ||
                    parseAxis(a, &axes[desc.axisCount]) < 0)
                    return -EINVAL;
                desc.axisCount++;
            }
            desc.axes = axes;
        }

        int rc = InputDeviceRegister(&desc, NULL);
        if (rc < 0)
            return rc;
    }
    return 0;
#else
    (void)list;
    return -ENODEV;
#endif
}

static int parseConfig(const char *buf, size_t len, wantedConfig_t *out) {
    if (NULL == out || NULL == buf) {
        return -EINVAL;
    }
    if (len >= WANTED_CTRL_JSON_MAX) {
        return -EMSGSIZE;
    }

    memset(out, 0, sizeof(wantedConfig_t));
    out->supervisorPreferBundled = true;

    json_scratch_t scratch;
    json_t const *json;
    int pret = jsonScratchParse(&scratch, buf, len, &json);
    if (pret < 0) {
        return pret;
    }

    json_t const *system = json_getProperty(json, "system");
    if (!system || JSON_OBJ != json_getType(system)) {
        DEBUG_TRACE(".system property not found in json");
        jsonScratchRelease(&scratch);
        return -EINVAL;
    }

    /* Privilege is granted per wapp, in its launch config. */
    if (json_getProperty(system, "privileged")) {
        LOG_ERROR("system.privileged is not a setting; set \"privileged\" in "
                  "the launch config of the wapp that needs it");
        jsonScratchRelease(&scratch);
        return -EINVAL;
    }

    /* Enforcement is monotonic: a configuration may raise it and never lower
     * it, because this file sits on flash any attacker with write access to
     * the image can also rewrite. */
    json_t const *enforce = json_getProperty(system, "enforceImageVerify");
    if (enforce && JSON_BOOLEAN == json_getType(enforce))
        WantedImageVerifyRaise(json_getBoolean(enforce));

    json_t const *screens = json_getProperty(system, "screens");
    if (screens) {
        int rc = declareScreens(screens);
        if (rc < 0) {
            DEBUG_TRACE(".system.screens is not usable (%d)", rc);
            jsonScratchRelease(&scratch);
            return rc;
        }
    }

    json_t const *inputs = json_getProperty(system, "inputs");
    if (inputs) {
        int rc = declareInputs(inputs);
        if (rc < 0) {
            DEBUG_TRACE(".system.inputs is not usable (%d)", rc);
            jsonScratchRelease(&scratch);
            return rc;
        }
    }

    json_t const *supervisor = json_getProperty(json, "supervisor");
    if (supervisor && JSON_OBJ == json_getType(supervisor)) {
        const char *imgPath = json_getPropertyValue(supervisor, "imagePath");
        if (imgPath)
            strncpy(out->supervisorImagePath, imgPath,
                    sizeof(out->supervisorImagePath) - 1);

        json_t const *keep = json_getProperty(supervisor, "keepInstalled");
        out->supervisorPreferBundled =
            !(keep && JSON_BOOLEAN == json_getType(keep) &&
              json_getBoolean(keep));

        if (WantedParseCtrlAction(supervisor, NULL, NULL,
                                  &out->supervisorCfg) == 0) {
            out->supervisorCfg.valid = true;
        } else if (json_getProperty(supervisor, "params")) {
            /* A launch config that is present and refused fails the config,
             * rather than booting the compiled-in one. */
            jsonScratchRelease(&scratch);
            return -EINVAL;
        } else {
            DEBUG_TRACE(".supervisor property parsing error");
        }
    } else {
        DEBUG_TRACE(".supervisor property not found in json");
    }

    jsonScratchRelease(&scratch);
    return 0;
}

int WantedParseConfig(const char *buf, size_t bufLen) {
    if (currentConfig == NULL) {
        currentConfig = WantedMalloc(sizeof(wantedConfig_t));
        if (currentConfig == NULL)
            return -ENOMEM;
    }
    return parseConfig(buf, bufLen, currentConfig);
}

/* Always returns a usable config: if nothing has been parsed yet, a zeroed one
 * is allocated so callers never see NULL. */
const wantedConfig_t *WantedGetConfig(void) {
    if (currentConfig == NULL) {
        currentConfig = WantedMalloc(sizeof(wantedConfig_t));
        if (currentConfig != NULL)
            memset(currentConfig, 0, sizeof(wantedConfig_t));
    }
    return currentConfig;
}

int WantedWriteRegistry(bool *cont, const char *ref, const uint8_t *buf,
                        size_t bufLen) {
    if (buf == NULL)
        return -EINVAL;

    /* The ref names the install target, consumed at START_WRITE and
     * ignored thereafter. Only a started write may continue — arming
     * it on a failed start would mask the real error with -EBADF. */
    if (*cont == false) {
        int ret = RegistryWrite(START_WRITE, ref, buf, bufLen);
        if (ret < 0)
            return ret;
        *cont = true;
        return ret;
    }

    return RegistryWrite(CONTINUE_WRITE, ref, buf, bufLen);
}

int WantedWriteRegistryLayer(bool *cont, const char *ref, unsigned layer,
                             const uint8_t *buf, size_t bufLen) {
    if (buf == NULL)
        return -EINVAL;
    if (*cont == false) {
        int ret = RegistryWriteLayer(START_WRITE, ref, layer, buf, bufLen);
        if (ret < 0)
            return ret;
        *cont = true;
        return ret;
    }

    return RegistryWriteLayer(CONTINUE_WRITE, ref, layer, buf, bufLen);
}

int WantedCloseRegistryLayer(void) {
    return RegistryWriteLayer(FINISH_WRITE, NULL, 0, NULL, 0);
}

#define COMMIT_COUNT_ONLY 1
#define COMMIT_WITH_CREATED 9

int WantedCommitRegistry(const char *ref, const uint8_t *payload,
                         size_t payloadLen) {
    uint64_t created = 0;

    if (ref == NULL || payload == NULL)
        return -EINVAL;
    if (payloadLen != COMMIT_COUNT_ONLY && payloadLen != COMMIT_WITH_CREATED)
        return -EINVAL;
    for (size_t i = 1; i < payloadLen; i++)
        created = (created << 8) | payload[i];

    return RegistryCommit(ref, payload[0], payloadLen == COMMIT_WITH_CREATED,
                          (int64_t)created);
}

int WantedRegistryRemove(const reg_entry_t *entry) {
    if (entry == NULL)
        return -EINVAL;

    return RegistryRemove(entry);
}

int WantedCloseRegistry(void) {
    return RegistryWrite(FINISH_WRITE, NULL, NULL, 0);
}

int WantedRegistrySetSignature(const char *ref, const uint8_t *payload,
                               size_t payloadLen) {
    reg_entry_t entry = {0};
    const char *colon;
    uint32_t keyId;
    size_t nameLen;

    if (ref == NULL || payload == NULL)
        return -EINVAL;
    if (payloadLen != REGISTRY_SIG_PAYLOAD_LEN)
        return -EINVAL;

    /* The signed message names the version, so a versionless ref cannot say
     * which image the signature belongs to. */
    colon = strchr(ref, ':');
    if (colon == NULL || colon[1] == '\0')
        return -EINVAL;
    nameLen = (size_t)(colon - ref);
    if (nameLen == 0 || nameLen >= WAPP_MAX_NAME_LEN ||
        strlen(colon + 1) >= WAPP_MAX_VERSION_LEN)
        return -EINVAL;

    memcpy(entry.name, ref, nameLen);
    strncpy(entry.version, colon + 1, WAPP_MAX_VERSION_LEN - 1);

    keyId = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
            ((uint32_t)payload[2] << 8) | (uint32_t)payload[3];

    return RegistryMetaSetSignature(&entry, keyId, payload + 4);
}

/* Read a uLEB128-encoded u32 at *p (bounded by end), advancing *p. Returns 0,
 * or -EINVAL on truncation / a >5-byte encoding. */
static int ulebU32(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t result = 0;
    int shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        if (shift < 32)
            result |= (uint32_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            *out = result;
            return 0;
        }
        shift += 7;
        if (shift >= 35)
            return -EINVAL; /* more than 5 bytes — not a valid u32 */
    }
    return -EINVAL; /* ran off the end mid-encoding */
}

int WantedWasmMemoryProfile(const uint8_t *buf, size_t len, uint32_t *init,
                            bool *has_max, uint32_t *max) {
    static const uint8_t MAGIC[8] = {0x00, 0x61, 0x73, 0x6d,
                                     0x01, 0x00, 0x00, 0x00};
    if (buf == NULL || init == NULL || has_max == NULL || max == NULL)
        return -EINVAL;
    if (len < sizeof(MAGIC) || memcmp(buf, MAGIC, sizeof(MAGIC)) != 0)
        return -EINVAL;

    const uint8_t *p = buf + sizeof(MAGIC);
    const uint8_t *end = buf + len;

    /* Sections are emitted in ascending id order and the memory section is id
     * 5. A declared length running past the buffer means the caller's window
     * stopped short of it, so report ENOENT rather than guessing. */
    while (p < end) {
        uint8_t id = *p++;
        uint32_t secLen;
        if (ulebU32(&p, end, &secLen) < 0)
            return -EINVAL;
        if (secLen > (uint32_t)(end - p))
            return id < 5 ? -ENOENT : -EINVAL;
        const uint8_t *secEnd = p + secLen;

        if (id == 5) {
            uint32_t count;
            if (ulebU32(&p, secEnd, &count) < 0)
                return -EINVAL;
            if (count == 0)
                return -ENOENT; /* declared, but no memory */
            if (p >= secEnd)
                return -EINVAL;
            uint8_t flags = *p++;
            uint32_t mn;
            if (ulebU32(&p, secEnd, &mn) < 0)
                return -EINVAL;
            *init = mn;
            *has_max = (flags & 0x01) != 0;
            *max = 0;
            if (*has_max && ulebU32(&p, secEnd, max) < 0)
                return -EINVAL;
            return 0;
        }
        if (id > 5)
            break; /* past where the memory section would be */
        p = secEnd;
    }
    return -ENOENT; /* no memory section (e.g. an imported memory) */
}

/* Append the linear-memory profile app.wasm declares to the descriptor JSON,
 * whose closing brace is at *n. False when the layers cannot be mapped; a
 * module that declares none adds nothing. */
static bool appendMemoryProfile(const reg_entry_t *entry, char *buf, int *n,
                                size_t bufLen) {
    uint8_t *layers[REGISTRY_META_MAX_LAYERS];
    size_t lens[REGISTRY_META_MAX_LAYERS];
    uint8_t count = 0;
    vfs_tarfs_ctx_t *fs;
    const uint8_t *wasm;
    size_t wasmLen = 0;
    uint32_t init = 0, max = 0;
    bool has_max = false;
    bool profiled;

    if (RegistryMapLayers(entry, layers, lens, &count) < 0)
        return false;
    fs = TarFsInit(layers, lens, count);
    wasm = fs != NULL ? TarFsEntrypointWasm(fs, &wasmLen) : NULL;

    PlatformFlashReadBegin();
    profiled = wasm != NULL && WantedWasmMemoryProfile(wasm, wasmLen, &init,
                                                       &has_max, &max) == 0;
    PlatformFlashReadEnd();
    if (profiled) {
        bool can_grow = !has_max || max > init;
        int w = snprintf(buf + *n, bufLen - (size_t)*n,
                         ",\"init_pages\":%u,\"can_grow\":%s", (unsigned)init,
                         can_grow ? "true" : "false");
        if (w > 0 && *n + w < (int)bufLen)
            *n += w;

        if (has_max)
            w = snprintf(buf + *n, bufLen - (size_t)*n, ",\"max_pages\":%u",
                         (unsigned)max);
        else
            w = snprintf(buf + *n, bufLen - (size_t)*n, ",\"max_pages\":null");
        if (w > 0 && *n + w < (int)bufLen)
            *n += w;

#if CONFIG_WANTED_WASM_MAX_MEMORY_PAGES > 0
        /* The build caps per-wapp linear memory; flag an image whose declared
         * initial memory already exceeds the cap, which load would refuse. */
        w = snprintf(buf + *n, bufLen - (size_t)*n, ",\"over_cap\":%s",
                     init > CONFIG_WANTED_WASM_MAX_MEMORY_PAGES ? "true"
                                                                : "false");
        if (w > 0 && *n + w < (int)bufLen)
            *n += w;
#endif
    }

    TarFsDestroy(fs);
    RegistryUnmapLayers(layers, count);
    return true;
}

int WantedRenderRegistryBlob(const uint8_t digest[REGISTRY_META_DIGEST_LEN],
                             char *buf, size_t bufLen) {
    registry_blob_info_t info;
    int rc = RegistryBlobInfo(digest, &info);
    int n;

    if (rc < 0)
        return rc;
    n = snprintf(buf, bufLen,
                 "{\"size\":%u,\"entries\":%u,\"mapped\":%s,"
                 "\"resident\":%s,\"store\":\"%s\"}\n",
                 (unsigned)info.size, (unsigned)info.entries,
                 info.mapped ? "true" : "false",
                 info.resident ? "true" : "false", info.store);
    if (n < 0 || (size_t)n >= bufLen)
        return -EMSGSIZE;
    return n;
}

int WantedLinkRegistryLayer(const char *ref, unsigned layer,
                            const uint8_t *payload, size_t payloadLen) {
    uint8_t digest[REGISTRY_META_DIGEST_LEN];
    size_t hexLen = REGISTRY_META_DIGEST_HEX_LEN;
    int rc;

    if (ref == NULL || payload == NULL)
        return -EINVAL;
    if (payloadLen == hexLen + 1 && payload[hexLen] == '\n')
        payloadLen = hexLen;
    rc = RegistryDigestFromHex((const char *)payload, payloadLen, digest);
    if (rc < 0)
        return rc;
    return RegistryLinkLayer(ref, layer, digest);
}

int WantedRenderRegistryCapacity(char *buf, size_t bufLen) {
    registry_capacity_t cap[REGISTRY_MAX_STORES];
    int n = RegistryCapacity(cap, REGISTRY_MAX_STORES);
    size_t used = 0;
    int w;

    if (buf == NULL || bufLen == 0)
        return -EINVAL;
    w = snprintf(buf, bufLen, "[");
    if (w < 0 || (size_t)w >= bufLen)
        return -EMSGSIZE;
    used = (size_t)w;
    for (int i = 0; i < n; i++) {
        w = snprintf(
            buf + used, bufLen - used,
            "%s{\"name\":\"%s\",\"kind\":\"%s\",\"unit\":%u,\"total\":%u,"
            "\"free\":%u,\"largest_free\":%u,\"mappable\":%s,"
            "\"scattered\":%s,\"removable\":%s,\"present\":%s}",
            i > 0 ? "," : "", cap[i].name, cap[i].kind, (unsigned)cap[i].unit,
            (unsigned)cap[i].total, (unsigned)cap[i].freeBytes,
            (unsigned)cap[i].largestFree,
            (cap[i].caps & REGISTRY_CAP_MAPPABLE) ? "true" : "false",
            (cap[i].caps & REGISTRY_CAP_SCATTERED) ? "true" : "false",
            (cap[i].caps & REGISTRY_CAP_REMOVABLE) ? "true" : "false",
            cap[i].present ? "true" : "false");
        if (w < 0 || used + (size_t)w >= bufLen)
            return -EMSGSIZE;
        used += (size_t)w;
    }
    w = snprintf(buf + used, bufLen - used, "]\n");
    if (w < 0 || used + (size_t)w >= bufLen)
        return -EMSGSIZE;
    return (int)(used + (size_t)w);
}

/* A time field: Unix seconds, or null when the record holds none. */
static void appendTime(char *buf, int *n, size_t bufLen, const char *key,
                       int64_t t) {
    int w;

    if (t > 0)
        w = snprintf(buf + *n, bufLen - (size_t)*n, ",\"%s\":%lld", key,
                     (long long)t);
    else
        w = snprintf(buf + *n, bufLen - (size_t)*n, ",\"%s\":null", key);
    if (w > 0 && *n + w < (int)bufLen)
        *n += w;
}

int WantedRenderRegistryDescriptor(const reg_entry_t *entry, uint8_t *buf,
                                   size_t bufLen) {
    if (entry == NULL || buf == NULL)
        return -EINVAL;

    /* The entry's verification state — see docs/control-plane-reference.md's
     * reg descriptor entry for what "none"/"unsigned"/"signed" each mean. */
    registry_meta_t meta;
    bool haveMeta = RegistryMetaRead(entry, &meta) == 0;
    bool mapped = haveMeta && RegistryIsMapped(entry);
    const char *verify = "none";
    if (haveMeta) {
        verify = (meta.flags & (REGISTRY_META_SIGNED | REGISTRY_META_SEEDED))
                     ? "signed"
                     : "unsigned";
    }

    int n = snprintf((char *)buf, bufLen,
                     "{\"name\":\"%s\",\"version\":\"%s\",\"size\":%zu,"
                     "\"verify\":\"%s\"",
                     entry->name, entry->version, entry->size, verify);
    if (n < 0)
        return -EIO;
    if (n >= (int)bufLen)
        return (int)bufLen;

    bool available = appendMemoryProfile(entry, (char *)buf, &n, bufLen);

    if (haveMeta) {
        int w = snprintf((char *)buf + n, bufLen - (size_t)n,
                         ",\"layers\":%u,\"clock_set\":%s", meta.layerCount,
                         (meta.flags & REGISTRY_META_CLOCK_UNSET) ? "false"
                                                                  : "true");
        if (w > 0 && n + w < (int)bufLen)
            n += w;
        appendTime((char *)buf, &n, bufLen, "installed", meta.installed);
        appendTime((char *)buf, &n, bufLen, "created", meta.created);
        w = snprintf((char *)buf + n, bufLen - (size_t)n,
                     ",\"mapped\":%s,\"available\":%s",
                     mapped ? "true" : "false", available ? "true" : "false");
        if (w > 0 && n + w < (int)bufLen)
            n += w;
    }

    int w = snprintf((char *)buf + n, bufLen - (size_t)n, "}");
    if (w > 0 && n + w < (int)bufLen)
        n += w;
    return n < (int)bufLen ? n : (int)bufLen;
}

/* Table adaptor: a config-named `platform` driver — a console backing or a
 * /dev singleton — is always read-write. The read-only bind mount is bound via
 * WasiCtxAddPreopen (the mounts[] path), not resolved through this table. */
static vfs_driver_t *platformFsInitRW(const wapp_t *wapp, const char *options) {
    return VfsPlatformFsInit(wapp, options, false);
}

/* Core driver table — the drivers whose tree and grammar are identical on every
 * target, with only the line, port or slot behind them per-platform. Searched
 * first, so no other table can shadow a security-relevant name. */
static const vfs_driver_table_t core_driver_table[] = {
    {"null", VfsNullInit},
    {"pipe", VfsPipeInit},
    {"log", VfsLogInit},
    {"platform", platformFsInitRW},
#ifdef CONFIG_WANTED_VFS_9P
    {"9p", Vfs9PInit},
#endif
#ifdef CONFIG_WANTED_VFS_CONFIG
    {"config", VfsConfigInit},
#endif
#ifdef CONFIG_WANTED_VFS_SOCKET
    {"socket", VfsSocketInit},
#endif
#ifdef CONFIG_WANTED_VFS_SHA256
    {"sha256", VfsSha256Init},
#endif
#ifdef CONFIG_WANTED_VFS_ED25519
    {"ed25519", VfsEd25519Init},
#endif
#ifdef CONFIG_WANTED_VFS_CRYPTO
    {"crypto", VfsCryptoInit},
#endif
#ifdef CONFIG_WANTED_VFS_INFLATE
    {"inflate", VfsInflateInit},
#endif
#ifdef CONFIG_WANTED_VFS_GPIO
    {"gpio", VfsGpioInit},
#endif
#ifdef CONFIG_WANTED_VFS_UART
    {"uart", VfsUartInit},
#endif
#ifdef CONFIG_WANTED_VFS_FB
    {"fb", VfsFbInit},
#endif
#ifdef CONFIG_WANTED_VFS_GRAPH
    {"graph", VfsGraphInit},
#endif
#ifdef CONFIG_WANTED_VFS_INPUT
    {"input", VfsInputInit},
#endif
#ifdef CONFIG_WANTED_VFS_LED
    {"led", VfsLedInit},
#endif
#ifdef CONFIG_WANTED_VFS_HAPTIC
    {"haptic", VfsHapticInit},
#endif
#ifdef CONFIG_WANTED_VFS_POWER
    {"power", VfsPowerInit},
#endif
#ifdef CONFIG_WANTED_VFS_RTC
    {"rtc", VfsRtcInit},
#endif
#ifdef CONFIG_WANTED_VFS_LORA
    {"lora", VfsLoraInit},
#endif
#ifdef CONFIG_WANTED_VFS_BLE
    {"ble", VfsBleInit},
#endif
#ifdef CONFIG_WANTED_VFS_OTA
    {"ota", VfsOtaInit},
#endif
#ifdef CONFIG_WANTED_VFS_WBUS
    {"wbus", VfsWbusInit},
#endif
#ifdef CONFIG_WANTED_VFS_WANTED
    {"wanted", VfsWantedInit},
#endif
    {NULL, NULL},
};

/* The tables a driver name resolves against, in search order: core, then the
 * platform's, then an out-of-tree tree's. Lowest priority last, so neither can
 * shadow a core driver. */
static const vfs_driver_table_t *driverTables(size_t i) {
    switch (i) {
    case 0:
        return core_driver_table;
    case 1:
        return PlatformDriverTable();
    case 2:
        return ExtraDriverTable();
    default:
        return NULL;
    }
}

#define DRIVER_TABLE_CNT 3

/* Resolve a config driver name to its init callback by exact match. Returns
 * NULL when no table offers the name — the driver is not available on this
 * build. */
static VfsInitFunction_t resolveDriver(const char *name) {
    for (size_t t = 0; t < DRIVER_TABLE_CNT; t++) {
        const vfs_driver_table_t *tab = driverTables(t);
        for (int i = 0; tab != NULL && tab[i].name != NULL; i++) {
            if (strcmp(tab[i].name, name) == 0)
                return tab[i].init;
        }
    }

    return NULL;
}

/* The driver and the grant a board's battery is read through. */
#define BATTERY_DRIVER "battery"
#define BATTERY_GRANT "devices=main"
#define BATTERY_DEVICE "main/"

static power_source_fn_t powerSource;
static void *powerSourceCtx;

void PowerSourceSet(power_source_fn_t fn, void *ctx) {
    powerSource = fn;
    powerSourceCtx = ctx;
}

/* Reads one node's line into `line` without its newline. Returns 0, or the
 * driver's error. */
static int batteryLine(const vfs_driver_t *drv, const char *path, char *line,
                       size_t cap) {
    int fd = drv->Open(drv->ctx, path, VFS_O_RDONLY);
    if (fd < 0)
        return fd;
    int n = drv->Read(drv->ctx, fd, line, cap - 1);
    if (drv->Close != NULL)
        (void)drv->Close(drv->ctx, fd);
    if (n < 0)
        return n;
    line[n] = '\0';
    line[strcspn(line, "\r\n")] = '\0';
    return 0;
}

/* The charge state from `status`: `idle` is a battery that neither charges nor
 * drains, so it is not charging. `draining` is set for `discharging` only. */
static power_charge_t batteryCharge(const vfs_driver_t *drv, bool *draining) {
    char line[16];
    *draining = false;
    if (batteryLine(drv, BATTERY_DEVICE "status", line, sizeof(line)) < 0)
        return POWER_CHARGE_UNKNOWN;
    if (strcmp(line, "charging") == 0)
        return POWER_CHARGE_YES;
    *draining = strcmp(line, "discharging") == 0;
    return *draining || strcmp(line, "idle") == 0 ? POWER_CHARGE_NO
                                                  : POWER_CHARGE_UNKNOWN;
}

/* `online` decides where the driver has it; unreadable, it names no supply.
 * Without it, a battery that is not discharging means external power. */
static power_supply_t batterySupply(const vfs_driver_t *drv,
                                    power_charge_t charging, bool draining) {
    char line[16];
    int rc = batteryLine(drv, BATTERY_DEVICE "online", line, sizeof(line));
    if (rc == 0) {
        if (strcmp(line, "1") == 0)
            return POWER_SUPPLY_GRID;
        return strcmp(line, "0") == 0 ? POWER_SUPPLY_BATTERY
                                      : POWER_SUPPLY_UNKNOWN;
    }
    if (rc != -ENOENT || charging == POWER_CHARGE_UNKNOWN)
        return POWER_SUPPLY_UNKNOWN;
    return draining ? POWER_SUPPLY_BATTERY : POWER_SUPPLY_GRID;
}

static int batteryLevel(const vfs_driver_t *drv) {
    char line[16];
    if (batteryLine(drv, BATTERY_DEVICE "capacity", line, sizeof(line)) < 0 ||
        line[0] < '0' || line[0] > '9')
        return POWER_LEVEL_UNKNOWN;
    char *end;
    long pct = strtol(line, &end, 10);
    return *end == '\0' && pct <= 100 ? (int)pct : POWER_LEVEL_UNKNOWN;
}

static const power_reading_t noPower = {
    POWER_SUPPLY_UNKNOWN, POWER_LEVEL_UNKNOWN, POWER_CHARGE_UNKNOWN};

void PowerReadBattery(const vfs_driver_t *drv, power_reading_t *out) {
    *out = noPower;
    if (drv->Open == NULL || drv->Read == NULL)
        return;
    bool draining;
    out->charging = batteryCharge(drv, &draining);
    out->supply = batterySupply(drv, out->charging, draining);
    out->levelPct = batteryLevel(drv);
}

static void readPower(power_reading_t *out) {
    *out = noPower;
    if (powerSource != NULL) {
        power_reading_t r = *out;
        if (powerSource(powerSourceCtx, &r) >= 0)
            *out = r;
        return;
    }
    VfsInitFunction_t init = resolveDriver(BATTERY_DRIVER);
    vfs_driver_t *drv = init != NULL ? init(NULL, BATTERY_GRANT) : NULL;
    if (drv == NULL)
        return;
    PowerReadBattery(drv, out);
    if (drv->Destroy != NULL)
        (void)drv->Destroy(drv);
}

/* /proc/power — the supply, the battery level, whether it charges, and the
 * alarm that ends the next sleep; `n/a` for what the board cannot tell. */
int WantedProcReadPower(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    if (!buf || bufLen < 1)
        return -EINVAL;
    power_reading_t r;
    readPower(&r);
    const char *source = "n/a";
    if (r.supply == POWER_SUPPLY_GRID)
        source = "grid";
    else if (r.supply == POWER_SUPPLY_BATTERY)
        source = "battery";
    char level[8] = "n/a";
    if (r.levelPct >= 0 && r.levelPct <= 100)
        snprintf(level, sizeof(level), "%d", r.levelPct);
    const char *charging = "n/a";
    if (r.charging == POWER_CHARGE_YES)
        charging = "yes";
    else if (r.charging == POWER_CHARGE_NO)
        charging = "no";
    const char *alarm = "n/a";
#ifdef CONFIG_WANTED_VFS_POWER
    char seconds[12];
    uint32_t alarmS = PowerWakeAlarmS();
    if (alarmS != 0) {
        snprintf(seconds, sizeof(seconds), "%lu", (unsigned long)alarmS);
        alarm = seconds;
    }
#endif
    char text[96];
    int w = snprintf(text, sizeof(text),
                     "source:\t%s\nlevel_pct:\t%s\ncharging:\t%s\n"
                     "wake_alarm_s:\t%s\n",
                     source, level, charging, alarm);
    if (w < 0)
        return -EIO;
    size_t n = (size_t)w < bufLen ? (size_t)w : bufLen;
    memcpy(buf, text, n);
    return (int)n;
}

int WantedListDrivers(char *buf, size_t bufLen) {
    if (buf == NULL || bufLen == 0)
        return -EINVAL;

    int w = 0;

    for (size_t t = 0; t < DRIVER_TABLE_CNT; t++) {
        const vfs_driver_table_t *tab = driverTables(t);
        for (int i = 0; tab != NULL && tab[i].name != NULL; i++) {
            int n = snprintf(buf + w, bufLen - (size_t)w, "%s%s",
                             w > 0 ? " " : "", tab[i].name);
            if (n < 0)
                return -EIO;
            w += n;
            if ((size_t)w >= bufLen)
                return (int)bufLen;
        }
    }

    return w;
}

/* Route a resolved driver to its mount target: /dev/<x> to DevFs, /net/<x> to
 * NetFs, a stdio token to a STREAM slot, any other absolute path to a general
 * mount. A malformed path destroys the driver and fails the launch loudly. */
static int installTo(struct vfs_ctx_t *c, const char *path,
                     const vfs_driver_t *drv) {
    if (strncmp(path, "/dev/", 5) == 0)
        return DevFs_Register(c, path + 5, drv);
    if (strncmp(path, "/net/", 5) == 0)
        return NetFs_Register(c, path + 5, drv);
    if (path[0] == '<')
        return VfsRegister(c, path, drv);
    if (path[0] == '/') {
        int r = VfsMountDriver(c, path, drv);
        if (r < 0 && drv->Destroy)
            drv->Destroy((vfs_driver_t *)drv);
        return r;
    }
    DEBUG_TRACE("installTo: unrouted path '%s', dropping driver", path);
    if (drv->Destroy)
        drv->Destroy((vfs_driver_t *)drv);
    return -EINVAL;
}

int WantedInstallDriver(struct vfs_ctx_t *c, const wapp_t *w, const char *name,
                        const char *path, const char *options) {
    const vfs_driver_t *drv = NULL;

    if (c == NULL || w == NULL || name == NULL || path == NULL) {
        return -EINVAL;
    }

    VfsInitFunction_t init = resolveDriver(name);
    if (init == NULL) {
        DEBUG_TRACE("driver '%s' not available on this platform", name);
        return -ENODEV;
    }

    errno = 0;
    drv = init(w, options);
    if (NULL == drv) {
        int err = errno > 0 ? errno : EINVAL;
        DEBUG_TRACE("can't load %s driver: %d", name, -err);
        return -err;
    }

    /* A driver that blocks watches this beside its own resource. */
    if (drv->SetWake != NULL) {
        drv->SetWake(drv->ctx, VfsWakeFd(c));
    }
    if (drv->SetReady != NULL) {
        drv->SetReady(drv->ctx, VfsReady(c));
    }

    return installTo(c, path, drv);
}

/* Parse one launch-config resource section into `arr`. Each entry reads "name",
 * "path", and the section's options field (`optKey`). A field a section forbids
 * is still read here, so install-time validation can reject it loudly. */
static void parseResourceArray(json_t const *params, const char *section,
                               const char *optKey, wapp_driver_t *arr,
                               size_t *cnt) {
    json_t const *a = json_getProperty(params, section);
    size_t i = 0;

    if (a && JSON_ARRAY == json_getType(a)) {
        for (json_t const *e = json_getChild(a);
             e && i < CONFIG_WANTED_MAX_DRIVERS_CNT; e = json_getSibling(e)) {
            if (JSON_OBJ != json_getType(e))
                continue;
            const char *name = json_getPropertyValue(e, "name");
            const char *path = json_getPropertyValue(e, "path");
            const char *opt = json_getPropertyValue(e, optKey);
            copyField(arr[i].name, sizeof(arr[i].name), name);
            copyField(arr[i].path, sizeof(arr[i].path), path);
            copyField(arr[i].options, sizeof(arr[i].options), opt);
            i++;
        }
    }
    *cnt = i;
}

/* Append ";<key>=<value>" to a socket entry's address, which is where the
 * socket driver reads role, backlog and max_conns from. A value that does not
 * fit is left off, and the driver rejects the truncated entry. */
static void appendSocketParam(char *opts, size_t cap, const char *key,
                              const char *val) {
    size_t used = strlen(opts);
    if (val == NULL || *val == '\0')
        return;
    if (used + strlen(key) + strlen(val) + 3 > cap)
        return;
    snprintf(opts + used, cap - used, ";%s=%s", key, val);
}

/* The sockets[] fields beyond name/address: direction and its listen-only
 * bounds. Read in the same order parseResourceArray filled the array, so entry
 * i here is entry i there. */
static void parseSocketRoles(json_t const *params, wapp_driver_t *arr,
                             size_t cnt) {
    json_t const *a = json_getProperty(params, "sockets");
    size_t i = 0;

    if (!a || JSON_ARRAY != json_getType(a))
        return;

    for (json_t const *e = json_getChild(a); e && i < cnt;
         e = json_getSibling(e)) {
        if (JSON_OBJ != json_getType(e))
            continue;
        appendSocketParam(arr[i].options, sizeof(arr[i].options), "role",
                          json_getPropertyValue(e, "role"));
        appendSocketParam(arr[i].options, sizeof(arr[i].options), "backlog",
                          json_getPropertyValue(e, "backlog"));
        appendSocketParam(arr[i].options, sizeof(arr[i].options), "max_conns",
                          json_getPropertyValue(e, "max_conns"));
        i++;
    }
}

/* Parse the launch-config body out of `params`. Shared by the bootstrap
 * envelope and the per-wapp config node. Wapp identity is not read here; it
 * travels in the path. */
static int parseWappParams(json_t const *params, wapp_config_t *cfg) {
    /* privileged: whether the wapp reads the privileged /proc entries. A value
     * that is not a boolean refuses the config. */
    json_t const *priv = json_getProperty(params, "privileged");
    if (priv) {
        if (JSON_BOOLEAN != json_getType(priv)) {
            LOG_ERROR("launch config: \"privileged\" must be a boolean");
            return -EINVAL;
        }
        cfg->privileged = json_getBoolean(priv);
    }

    /* burstMs: this wapp's run budget between waits, 0 for the engine default.
     * Anything else out of range, or a build without the watchdog, refuses the
     * config. */
    json_t const *burst = json_getProperty(params, "burstMs");
    if (burst) {
#ifdef CONFIG_WANTED_EXEC_WATCHDOG
        int64_t ms =
            JSON_INTEGER == json_getType(burst) ? json_getInteger(burst) : -1;
        if (ms != 0 && (ms < WAPP_BURST_MIN_MS || ms > WAPP_BURST_CEILING_MS)) {
            LOG_ERROR("launch config: \"burstMs\" must be 0 or %d to %d",
                      WAPP_BURST_MIN_MS, WAPP_BURST_CEILING_MS);
            return -EINVAL;
        }
        cfg->burstMs = (uint32_t)ms;
#else
        LOG_ERROR("launch config: \"burstMs\" needs the execution watchdog");
        return -EINVAL;
#endif
    }

    /* image: the registry image this instance runs, as "<name>[:<tag>]".
     * Optional — the launch path defaults it to the instance name. A bare name
     * takes the first match, a pinned tag resolves exactly. */
    const char *image = json_getPropertyValue(params, "image");
    if (image != NULL) {
        strncpy(cfg->image, image, WAPP_MAX_IMAGE_REF_LEN - 1);
        cfg->image[WAPP_MAX_IMAGE_REF_LEN - 1] = '\0';
    }

    json_t const *console = json_getProperty(params, "console");
    if (console && JSON_OBJ == json_getType(console)) {
        json_t const *in = json_getProperty(console, "in");
        if (in && JSON_OBJ == json_getType(in)) {
            copyField(cfg->console[0].name, sizeof(cfg->console[0].name),
                      json_getPropertyValue(in, "name"));
            copyField(cfg->console[0].options, sizeof(cfg->console[0].options),
                      json_getPropertyValue(in, "options"));
        }

        json_t const *out = json_getProperty(console, "out");
        if (out && JSON_OBJ == json_getType(out)) {
            copyField(cfg->console[1].name, sizeof(cfg->console[1].name),
                      json_getPropertyValue(out, "name"));
            copyField(cfg->console[1].options, sizeof(cfg->console[1].options),
                      json_getPropertyValue(out, "options"));
        }

        json_t const *err = json_getProperty(console, "err");
        if (err && JSON_OBJ == json_getType(err)) {
            copyField(cfg->console[2].name, sizeof(cfg->console[2].name),
                      json_getPropertyValue(err, "name"));
            copyField(cfg->console[2].options, sizeof(cfg->console[2].options),
                      json_getPropertyValue(err, "options"));
        }
    }

    /* The launch config addresses resources through three purpose-specific
     * sections, each parsed into its own array. Per-section validation happens
     * at install time; here only the fields a section may carry are read. */
    parseResourceArray(params, "drivers", "options", cfg->drivers,
                       &cfg->driversCnt);
    parseResourceArray(params, "mounts", "options", cfg->mounts,
                       &cfg->mountsCnt);
    parseResourceArray(params, "sockets", "address", cfg->sockets,
                       &cfg->socketsCnt);
    parseSocketRoles(params, cfg->sockets, cfg->socketsCnt);

    /* args[]: optional command-line arguments, occupying argv[1..]. argv[0] is
     * the wapp name, set by the engine at launch. */
    json_t const *args = json_getProperty(params, "args");
    if (args && JSON_ARRAY == json_getType(args)) {
        json_t const *a;
        int ai = 0;
        for (a = json_getChild(args); a && ai < WAPP_MAX_ARGS;
             a = json_getSibling(a)) {
            if (JSON_TEXT != json_getType(a))
                continue;
            const char *v = json_getValue(a);
            size_t vlen = v ? strnlen(v, WAPP_MAX_ARG_LEN) : WAPP_MAX_ARG_LEN;
            if (!v || vlen >= WAPP_MAX_ARG_LEN) {
                LOG_ERROR("args[%d] dropped: longer than %d bytes", ai,
                          WAPP_MAX_ARG_LEN - 1);
                continue;
            }
            memcpy(cfg->args[ai], v, vlen);
            cfg->args[ai][vlen] = '\0';
            ai++;
        }
        cfg->argsCnt = (size_t)ai;
    }

    /* envs[]: optional environment, each a POSIX "KEY=VALUE" string. */
    json_t const *envs = json_getProperty(params, "envs");
    if (envs && JSON_ARRAY == json_getType(envs)) {
        json_t const *e;
        int ei = 0;
        for (e = json_getChild(envs); e && ei < WAPP_MAX_ENVS;
             e = json_getSibling(e)) {
            if (JSON_TEXT != json_getType(e))
                continue;
            const char *v = json_getValue(e);
            size_t vlen = v ? strnlen(v, WAPP_MAX_ENV_LEN) : WAPP_MAX_ENV_LEN;
            if (!v || vlen >= WAPP_MAX_ENV_LEN) {
                LOG_ERROR("envs[%d] dropped: longer than %d bytes", ei,
                          WAPP_MAX_ENV_LEN - 1);
                continue;
            }
            memcpy(cfg->envs[ei], v, vlen);
            cfg->envs[ei][vlen] = '\0';
            ei++;
        }
        cfg->envsCnt = (size_t)ei;
    }
    return 0;
}

int WantedParseCtrlAction(json_t const *json, char *wappName,
                          wapp_action_t *act, wapp_config_t *cfg) {
    if (NULL == cfg)
        return -EINVAL;

    if (NULL != act) {
        json_t const *action = json_getProperty(json, "action");
        if (!action || JSON_TEXT != json_getType(action)) {
            DEBUG_TRACE(".action property not found in json");
            return -EINVAL;
        }
        if (strcmp("start", json_getValue(action)) == 0) {
            *act = WAPP_START;
        } else if (strcmp("stop", json_getValue(action)) == 0) {
            *act = WAPP_STOP;
        } else {
            DEBUG_TRACE(".action property has wrong value");
            return -EINVAL;
        }
    }

    json_t const *params = json_getProperty(json, "params");
    if (!params || JSON_OBJ != json_getType(params)) {
        DEBUG_TRACE(".params property not found in json");
        return -EINVAL;
    }

    if (wappName != NULL) {
        json_t const *name = json_getProperty(params, "name");
        if (!name || JSON_TEXT != json_getType(name)) {
            DEBUG_TRACE(".params.name property not found in json");
            return -EINVAL;
        }
        copyField(wappName, WAPP_MAX_NAME_LEN, json_getValue(name));
    }

    return parseWappParams(params, cfg);
}

int WantedParseCtrlActionJson(const char *buf, size_t bufLen, char *wappName,
                              wapp_action_t *act, wapp_config_t *cfg) {
    if (NULL == buf || NULL == cfg)
        return -EINVAL;
    /* Parses the compiled-in supervisor bootstrap config, which sits well
     * under the cap. */
    if (bufLen >= WANTED_CTRL_JSON_MAX)
        return -EMSGSIZE;

    memset(cfg, 0, sizeof(wapp_config_t));

    json_scratch_t scratch;
    json_t const *json;
    int ret = jsonScratchParse(&scratch, buf, bufLen, &json);
    if (ret < 0)
        return ret;

    ret = WantedParseCtrlAction(json, wappName, act, cfg);
    jsonScratchRelease(&scratch);
    return ret;
}

int WantedParseWappConfigJson(const char *buf, size_t bufLen,
                              wapp_config_t *cfg) {
    if (NULL == buf || NULL == cfg)
        return -EINVAL;
    if (bufLen >= WANTED_CTRL_JSON_MAX)
        return -EMSGSIZE;

    memset(cfg, 0, sizeof(wapp_config_t));

    json_scratch_t scratch;
    json_t const *json;
    int ret = jsonScratchParse(&scratch, buf, bufLen, &json);
    if (ret < 0)
        return ret;

    /* The decomposed config node carries the bare launch-config body: the
     * object itself plays the role a wrapping `params` block would. */
    ret = parseWappParams(json, cfg);

    jsonScratchRelease(&scratch);
    return ret;
}

/* Launch-config overlay: the addresses a provisioning blob carries, written by
 * the supervisor beside the blob and merged here on a supervisor reload. It
 * uses the blob's own `key=value` grammar. */
#define CONFIG_OVERLAY_NAME "overlay"
#define CONFIG_OVERLAY_MAX 512

/* The only keys an overlay may carry. It is addresses and nothing else — a
 * document naming anything further is refused whole, since a silently ignored
 * key would be a grant the operator believes was applied. */
static const char *const kOverlayKeys[] = {"manager", "registry"};

static bool overlayKeyKnown(const char *key, size_t len) {
    for (size_t i = 0; i < sizeof(kOverlayKeys) / sizeof(kOverlayKeys[0]);
         i++) {
        if (strlen(kOverlayKeys[i]) == len &&
            strncmp(key, kOverlayKeys[i], len) == 0)
            return true;
    }
    return false;
}

/* True when `val` already opens with a "<scheme>://" (a blob author choosing
 * TLS, say) — bounded to a realistic scheme length so a bare "host:port" is
 * never mistaken for one. */
static bool hasScheme(const char *val, size_t valLen) {
    size_t max = valLen < 8 ? valLen : 8;
    for (size_t i = 0; i + 2 < max; i++) {
        if (val[i] == ':' && val[i + 1] == '/' && val[i + 2] == '/')
            return true;
    }
    return false;
}

/* Index of the sockets[] entry named `name` (length-bounded), or -1. */
static int socketIndex(const wapp_config_t *cfg, const char *name, size_t len) {
    for (size_t i = 0; i < cfg->socketsCnt; i++) {
        if (strlen(cfg->sockets[i].name) == len &&
            strncmp(cfg->sockets[i].name, name, len) == 0)
            return (int)i;
    }
    return -1;
}

/* One `key=value` line, trimmed of trailing spaces. Returns -EINVAL on a line
 * that is not a known key with a non-empty value. */
static int overlayLine(const char *line, size_t len, const char **key,
                       size_t *keyLen, const char **val, size_t *valLen) {
    const char *eq = memchr(line, '=', len);
    if (eq == NULL)
        return -EINVAL;

    *key = line;
    *keyLen = (size_t)(eq - line);
    *val = eq + 1;
    *valLen = len - *keyLen - 1;

    while (*valLen > 0 &&
           ((*val)[*valLen - 1] == ' ' || (*val)[*valLen - 1] == '\t'))
        (*valLen)--;

    if (*keyLen == 0 || *valLen == 0)
        return -EINVAL;
    if (!overlayKeyKnown(*key, *keyLen))
        return -EINVAL;
    return 0;
}

int WantedMergeConfigOverlay(wapp_config_t *cfg, const char *dir) {
    char path[CONFIG_WANTED_MAX_PATH_LEN];
    char body[CONFIG_OVERLAY_MAX];

    if (cfg == NULL || dir == NULL || *dir == '\0')
        return -EINVAL;

    int w = snprintf(path, sizeof(path), "%s/%s", dir, CONFIG_OVERLAY_NAME);
    if (w < 0 || w >= (int)sizeof(path))
        return -ENAMETOOLONG;

    int n = PlatformReadSmallFile(path, body, sizeof(body));
    /* No overlay is the ordinary case: an unprovisioned device, and every
     * device provisioned before the mechanism existed. */
    if (n == -ENOENT)
        return 0;
    if (n < 0)
        return n;

    /* Validate every line before applying any, so a refused document leaves
     * the caller's copy exactly as it found it. */
    for (int pass = 0; pass < 2; pass++) {
        const char *p = body;
        while (*p != '\0') {
            const char *nl = strchr(p, '\n');
            size_t len = (nl != NULL) ? (size_t)(nl - p) : strlen(p);
            const char *key, *val;
            size_t keyLen, valLen;

            if (len == 0)
                goto next;

            if (overlayLine(p, len, &key, &keyLen, &val, &valLen) < 0) {
                if (pass == 0)
                    LOG_ERROR("config overlay: refusing line '%.*s'", (int)len,
                              p);
                return -EINVAL;
            }
            if (pass == 0)
                goto next;

            /* Apply only what the launch config leaves unset, so an address the
             * operator pinned by hand keeps precedence over the blob's. */
            if (socketIndex(cfg, key, keyLen) >= 0)
                goto next;
            if (cfg->socketsCnt >= CONFIG_WANTED_MAX_DRIVERS_CNT) {
                LOG_ERROR("config overlay: no socket slot left");
                return -ENOSPC;
            }

            /* The overlay's address (enrol.zig's `put`) may arrive bare or
             * already spec'd; the installer's spec parser requires a scheme
             * either way, so a bare "host:port" defaults to plain TCP. */
            static const char SCHEME[] = "tcp://";
            bool needsScheme = !hasScheme(val, valLen);
            size_t prefixLen = needsScheme ? sizeof(SCHEME) - 1 : 0;
            wapp_driver_t *s = &cfg->sockets[cfg->socketsCnt];
            memset(s, 0, sizeof(*s));
            if (keyLen >= sizeof(s->name) ||
                prefixLen + valLen >= sizeof(s->options))
                return -EINVAL;
            memcpy(s->name, key, keyLen);
            if (needsScheme)
                memcpy(s->options, SCHEME, prefixLen);
            memcpy(s->options + prefixLen, val, valLen);
            cfg->socketsCnt++;

        next:
            if (nl == NULL)
                break;
            p = nl + 1;
        }
    }

    return 0;
}
