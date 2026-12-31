/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wasm_export.h>

#include <wanted_wasm_api.h>
#include <wasi.h>

#include <debug_trace.h>
#include <wanted-autoconf.h>
#include <wanted-image-verify.h>
#include <wanted_log.h>
#include <wanted_malloc.h>

#include <vfs-devfs.h>
#include <vfs-drivers.h>
#include <vfs-pipe.h>
#ifdef CONFIG_WANTED_VFS_WBUS
#include <vfs-wbus.h>
#endif
#include <vfs-procfs.h>
#ifdef CONFIG_WANTED_VFS_RTC
#include <vfs-rtc.h>
#endif
#ifdef CONFIG_WANTED_VFS_BLE
#include <vfs-ble.h>
#endif
#include <vfs-stdio.h>
#include <vfs-tarfs.h>
#include <vfs.h>
#include <wanted-api.h>
#include <wanted-version.h>
#include <wanted-vfs-api.h>
#include <wanted.h>
#include <wapp-burst.h>
#include <wapp-ram.h>

#include <log-store.h>
#include <platform.h>
#include <registry.h>

struct wamrData_t {
    wasm_module_t module;
    wasm_module_inst_t instance;
    wasm_exec_env_t exec_env;
    uint8_t *wasm_bytes; /* writable copy passed to wasm_runtime_load */
};

/* The layers of an image the platform copied to RAM. A stopped wapp keeps them
 * until its slot is reused, and wapps of one image each count them. */
static size_t imageRam(const wapp_t *wapp) {
    size_t bytes = 0;

    if (wapp == NULL || !PlatformImageInRam())
        return 0;
    for (uint8_t i = 0; i < wapp->layer_cnt && i < TARFS_MAX_LAYERS; i++)
        bytes += wapp->layer_lens[i];
    return bytes;
}

/* Default backing for a stdio slot the config leaves unset: `null` for stdin,
 * `log` for stdout/stderr, so output is captured rather than silently lost.
 * All three fds must be wired or the wapp fails to launch. */
#define DEFAULT_CONSOLE_IN "null"
#define DEFAULT_CONSOLE_OUT "log"
#define DEFAULT_CONSOLE_ERR "log"

/* Launch-config resource mount templates. A device singleton (drivers[]) mounts
 * at /dev/<name>; a socket (sockets[]) is created at /net/<name>. */
#define WANTED_DEV_MOUNT_FMT "/dev/%s"
#define WANTED_NET_MOUNT_FMT "/net/%s"

/* Namespace segments for engine-managed volumes. The fixed `priv`/`shared`
 * segments keep the private and shared namespaces disjoint, so no wapp name
 * can collide with a shared volume name. */
#define WANTED_VOLUME_DEFAULT_NAME "default"
#define WANTED_VOLUME_PRIV_FMT "%s/priv/%s/%s"  /* <root>/priv/<wapp>/<vol> */
#define WANTED_VOLUME_SHARED_FMT "%s/shared/%s" /* <root>/shared/<vol> */

/* A console slot with no driver name falls back to its default backing. */
static const char *resolveConsole(const char *name, const char *fallback) {
    return (name == NULL || name[0] == '\0') ? fallback : name;
}

/* Orders WantedWappTerminate against the worker freeing what it touches. */
static platform_mutex_t *wappTeardownLock;

/* Called from WantedStart and WantedWappRun, so a direct caller (a test) of
 * WantedWappRun gets the lock too. */
static void ensureTeardownLock(void) {
    if (wappTeardownLock == NULL)
        wappTeardownLock = PlatformMutexNew();
}

static void setEnding(wapp_data_t *ctx, bool ending) {
    PlatformMutexLock(wappTeardownLock);
    ctx->ending = ending;
    PlatformMutexUnlock(wappTeardownLock);
}

static void resetRunState(wapp_data_t *ctx) {
    PlatformMutexLock(wappTeardownLock);
    ctx->ending = false;
    ctx->stopRequested = false;
    PlatformMutexUnlock(wappTeardownLock);
}

static bool isStopRequested(const wapp_data_t *ctx) {
    PlatformMutexLock(wappTeardownLock);
    bool stop = ctx->stopRequested;
    PlatformMutexUnlock(wappTeardownLock);
    return stop;
}

/* Per-slot label used to auto-name a `pipe` console's pipe (<wapp>.<slot>). */
static const char *const CONSOLE_SLOT[] = {"in", "out", "err"};

/* Install one console slot. A `pipe` backing auto-creates a named pipe in the
 * shared store and binds the stream fd to it; every other backing resolves
 * through the driver table. */
/* A driver that blocks watches the wapp's wake descriptor beside its own. */
static const vfs_driver_t *withWake(vfs_ctx_t vfs, const vfs_driver_t *drv) {
    if (drv != NULL && drv->SetWake != NULL)
        drv->SetWake(drv->ctx, VfsWakeFd(vfs));
    if (drv != NULL && drv->SetReady != NULL)
        drv->SetReady(drv->ctx, VfsReady(vfs));
    return drv;
}

static int installConsoleSlot(wapp_data_t *ctx, const wapp_t *wapp, int idx,
                              const char *fallback, const char *path) {
    const char *name = resolveConsole(wapp->cfg.console[idx].name, fallback);
    const char *options = wapp->cfg.console[idx].options;

    if (strcmp(name, "pipe") == 0) {
        char pname[PIPE_NAME_MAX + 2];
        pipe_eof_t eof;
        int rc = PipeConsoleOptions(options, pname, sizeof(pname), &eof);
        if (rc < 0) {
            LOG_ERROR("console.%s: bad pipe options '%s': %s",
                      CONSOLE_SLOT[idx], options ? options : "", strerror(-rc));
            return rc;
        }
        if (pname[0] == '\0')
            snprintf(pname, sizeof(pname), "%s.%s", wapp->name,
                     CONSOLE_SLOT[idx]);
        rc = PipeNameCheck(pname);
        if (rc < 0) {
            LOG_ERROR("console.%s: bad pipe name '%s': %s", CONSOLE_SLOT[idx],
                      pname, strerror(-rc));
            return rc;
        }
        vfs_driver_t *drv =
            VfsPipeConsoleCreate(PipeStoreShared(), pname, idx == 0,
                                 VFS_O_RDONLY, eof, &ctx->exit_code, &rc);
        if (drv == NULL) {
            LOG_ERROR("console.%s: pipe '%s' cannot be created: %s",
                      CONSOLE_SLOT[idx], pname, strerror(-rc));
            return rc;
        }
        PipeConsoleOwner(drv, wapp->name);
        return VfsRegister(ctx->vfs, path, withWake(ctx->vfs, drv));
    }

    int rc = WantedInstallDriver(ctx->vfs, wapp, name, path, options);
    if (rc < 0)
        LOG_ERROR("console.%s '%s': cannot install: %s", CONSOLE_SLOT[idx],
                  name, strerror(-rc));
    return rc;
}

/* `driver` selects the backing; `label` is the entry's own config name, and
 * a socket entry is served by the `socket` driver regardless of its label.
 * Logs the section, index, and label of an entry whose driver fails. */
static int installEntry(vfs_ctx_t vfs, const wapp_t *wapp, const char *section,
                        size_t idx, const char *driver, const char *label,
                        const char *path, const char *options) {
    int rc = WantedInstallDriver(vfs, wapp, driver, path, options);
    if (rc < 0)
        LOG_ERROR("%s[%zu] '%s': cannot install at %s: %s", section, idx, label,
                  path, strerror(-rc));
    return rc;
}

/* True when `path` is the reserved namespace `ns` itself or a path beneath it
 * ("/dev", "/dev/x"), without matching unrelated names that merely share the
 * prefix ("/development"). Used to keep mounts[] out of /dev and /net. */
static bool isReservedNamespace(const char *path, const char *ns) {
    size_t n = strlen(ns);
    return strncmp(path, ns, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/* Parse `src=<hostpath>` and `ro`/`rw`; a relative src resolves against
 * PlatformVolumeRoot(). An empty or oversized src, or an unknown token, gives
 * -EINVAL. */
static int parsePlatformMountOptions(const char *options, char *hostBuf,
                                     size_t hostBufLen, bool *readonly) {
    *readonly = false;
    hostBuf[0] = '\0';
    if (options == NULL || options[0] == '\0')
        return 0;

    char buf[CONFIG_WANTED_MAX_OPTIONS_SIZE];
    size_t olen = strnlen(options, sizeof(buf));
    if (olen >= sizeof(buf))
        return -EINVAL;
    memcpy(buf, options, olen + 1);

    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL;
         tok = strtok_r(NULL, ",", &save)) {
        if (strncmp(tok, "src=", 4) == 0) {
            const char *src = tok + 4;
            if (src[0] == '\0')
                return -EINVAL;
            int n = (src[0] == '/') ? snprintf(hostBuf, hostBufLen, "%s", src)
                                    : snprintf(hostBuf, hostBufLen, "%s/%s",
                                               PlatformVolumeRoot(), src);
            if (n < 0 || (size_t)n >= hostBufLen)
                return -EINVAL;
        } else if (strcmp(tok, "ro") == 0) {
            *readonly = true;
        } else if (strcmp(tok, "rw") == 0) {
            *readonly = false;
        } else {
            return -EINVAL;
        }
    }
    return 0;
}

/* A volume name must be a single safe path component: non-empty, free of '/',
 * and not "." or "..". It is concatenated into a host path, so a separator or
 * parent ref would escape the wapp's volume namespace. */
static bool isSafeVolumeName(const char *name) {
    if (name == NULL || name[0] == '\0')
        return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return false;
    return strchr(name, '/') == NULL;
}

/* Parse a `volume` mount's options: `name=<volname>` (default "default"),
 * `ro`/`rw` (default rw), and `shared` (default private). An unsafe or
 * oversized name, or an unknown token, gives -EINVAL. */
static int parseVolumeMountOptions(const char *options, char *nameBuf,
                                   size_t nameBufLen, bool *readonly,
                                   bool *shared) {
    *readonly = false;
    *shared = false;
    snprintf(nameBuf, nameBufLen, "%s", WANTED_VOLUME_DEFAULT_NAME);
    if (options == NULL || options[0] == '\0')
        return 0;

    char buf[CONFIG_WANTED_MAX_OPTIONS_SIZE];
    size_t olen = strnlen(options, sizeof(buf));
    if (olen >= sizeof(buf))
        return -EINVAL;
    memcpy(buf, options, olen + 1);

    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL;
         tok = strtok_r(NULL, ",", &save)) {
        if (strncmp(tok, "name=", 5) == 0) {
            const char *vn = tok + 5;
            if (!isSafeVolumeName(vn))
                return -EINVAL;
            size_t vlen = strlen(vn);
            if (vlen >= nameBufLen)
                return -EINVAL;
            memcpy(nameBuf, vn, vlen + 1);
        } else if (strcmp(tok, "ro") == 0) {
            *readonly = true;
        } else if (strcmp(tok, "rw") == 0) {
            *readonly = false;
        } else if (strcmp(tok, "shared") == 0) {
            *shared = true;
        } else {
            return -EINVAL;
        }
    }
    return 0;
}

/* Build the WASI argv/envp pointer arrays; argv[0] is the wapp name. Strings
 * point into the wapp's persistent launch-config storage, which outlives the
 * wasi context, so none are copied. FreeWasiContext releases the arrays. */
static int buildWasiArgs(wasi_ctx_t *wasiCtx, const wapp_t *wapp) {
    uint32_t argc = 1 + (uint32_t)wapp->cfg.argsCnt;
    const char **argv = (const char **)WantedMalloc(argc * sizeof(char *));
    if (!argv)
        return -ENOMEM;
    argv[0] = wapp->name;
    for (size_t i = 0; i < wapp->cfg.argsCnt; i++)
        argv[1 + i] = wapp->cfg.args[i];

    const char **envp = NULL;
    uint32_t envc = (uint32_t)wapp->cfg.envsCnt;
    if (envc > 0) {
        envp = (const char **)WantedMalloc(envc * sizeof(char *));
        if (!envp) {
            WantedFree((void *)argv);
            return -ENOMEM;
        }
        for (size_t i = 0; i < wapp->cfg.envsCnt; i++)
            envp[i] = wapp->cfg.envs[i];
    }

    wasiCtx->argc = argc;
    wasiCtx->argv = argv;
    wasiCtx->envc = envc;
    wasiCtx->envp = envp;
    return 0;
}

/* WAMR runtime init is global and one-shot. Called lazily from both
 * WantedStart and WantedWappRun so direct callers (tests) work too. */
static int ensureWamrInit(void) {
    static bool initialized = false;
    if (initialized)
        return 0;

    RuntimeInitArgs init_args;
    memset(&init_args, 0, sizeof(init_args));
    /* Allocate WAMR's runtime and linear memory from external RAM so internal
     * RAM is left for worker task stacks. Without external RAM these resolve to
     * the ordinary heap. The hooks also count what each wapp holds. */
    init_args.mem_alloc_type = Alloc_With_Allocator;
    init_args.mem_alloc_option.allocator.malloc_func = (void *)WappRamMalloc;
    init_args.mem_alloc_option.allocator.realloc_func = (void *)WappRamRealloc;
    init_args.mem_alloc_option.allocator.free_func = (void *)WappRamFree;
    if (!wasm_runtime_full_init(&init_args)) {
        DEBUG_TRACE("wasm_runtime_full_init failed");
        return -1;
    }
    RegisterWASINatives();
    RegisterWantedNatives();
    initialized = true;
    return 0;
}

/* /proc/cpu — the scheduler's per-task run times via PlatformCpuStats. */
static int procReadCpu(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    if (bufLen == 0)
        return 0;
    return PlatformCpuStats((char *)buf, bufLen);
}

/* One kind of RAM as two lines, or nothing where the platform reports none. */
static int renderRam(char *out, size_t cap, const char *kind,
                     const platform_ram_t *ram) {
    out[0] = '\0';
    if (ram->total_b == 0)
        return 0;
    return snprintf(out, cap, "%s_free:\t%zu B\n%s_total:\t%zu B\n", kind,
                    ram->free_b, kind, ram->total_b);
}

/* Two lines of renderRam with 64-bit sizes. */
#define RAM_LINES_MAX 96

/* The RAM lines stay last: a reader with a short buffer loses the end. */
int WantedProcReadMemory(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    size_t heap_used = 0, heap_total = 0;
    size_t store_free = 0, store_total = 0;
    PlatformMemoryStats(&heap_used, &heap_total);
    PlatformStorageStats(&store_free, &store_total);

    /* Free WASM linear-memory pages the engine can still commit. Loaded-wapp
     * headroom alone reads zero forever: an image declaring max == initial is
     * at its ceiling the moment it instantiates. Free slots are the other. */
    wapp_state_t states[CONFIG_WANTED_MAX_WAPPS];
    int n = PlatformWappGetState(states, CONFIG_WANTED_MAX_WAPPS);
    uint64_t wasm_pages_free = 0;
    for (int i = 0; i < n; i++) {
        if (states[i].mem_pages_max > states[i].mem_pages_cur)
            wasm_pages_free +=
                states[i].mem_pages_max - states[i].mem_pages_cur;
    }
    /* Plus every wapp slot still free, each able to take up to the per-wapp
     * ceiling. A ceiling of 0 is "uncapped", which is not a page count, so
     * an uncapped build contributes nothing here rather than a wrong figure. */
    if (CONFIG_WANTED_WASM_MAX_MEMORY_PAGES > 0 && n < CONFIG_WANTED_MAX_WAPPS)
        wasm_pages_free += (uint64_t)(CONFIG_WANTED_MAX_WAPPS - n) *
                           CONFIG_WANTED_WASM_MAX_MEMORY_PAGES;

    platform_ram_t internal, external;
    char internal_lines[RAM_LINES_MAX], external_lines[RAM_LINES_MAX];
    PlatformRamStats(&internal, &external);
    if (renderRam(internal_lines, sizeof(internal_lines), "internal",
                  &internal) < 0 ||
        renderRam(external_lines, sizeof(external_lines), "external",
                  &external) < 0)
        return -EIO;

    int w =
        snprintf((char *)buf, bufLen,
                 "stack_size:\t%d B\nheap_used:\t%zu B\nheap_total:\t%zu B\n"
                 "store_free:\t%zu B\nstore_total:\t%zu B\n"
                 "wasm_pages_free:\t%llu\n%s%s",
                 CONFIG_WANTED_WASM_STACK_SIZE, heap_used, heap_total,
                 store_free, store_total, (unsigned long long)wasm_pages_free,
                 internal_lines, external_lines);
    if (w < 0)
        return -EIO;
    return w < (int)bufLen ? w : (int)bufLen;
}

#ifndef WANTED_VERSION
#define WANTED_VERSION "unknown"
#endif
#ifndef WANTED_FIRMWARE_BOARD
#define WANTED_FIRMWARE_BOARD ""
#endif
#ifndef WANTED_FIRMWARE_VARIANT
#define WANTED_FIRMWARE_VARIANT ""
#endif

int WantedProcAppendFirmware(char *buf, size_t bufLen, int w, const char *board,
                             const char *variant) {
    const char *keys[] = {"firmware_board", "firmware_variant"};
    const char *values[] = {board, variant};
    for (size_t i = 0; i < 2; i++) {
        if (values[i] == NULL || values[i][0] == '\0' || w >= (int)bufLen)
            continue;
        int n = snprintf(buf + w, bufLen - (size_t)w, "%s:\t%s\n", keys[i],
                         values[i]);
        if (n > 0 && w + n < (int)bufLen)
            w += n;
    }
    return w;
}

/* /proc/wanted — engine identity and compile-time resource ceilings. One
 * key:\tvalue line per field: human-readable, trivially split on the tab. */
/* The reset reason as a token, or "unknown" where the platform cannot tell —
 * a field that vanished would move every field after it. */
static const char *resetReason(void) {
    static char reason[24];
    if (PlatformResetReason(reason, sizeof(reason)) == 0) {
        return "unknown";
    }
    return reason;
}

/* /proc/uptime — milliseconds since the engine started, the origin captured log
 * lines are stamped from. */
int WantedProcReadUptime(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    int w = snprintf((char *)buf, bufLen, "uptime_ms:\t%llu\n",
                     (unsigned long long)LogStoreUptimeMs());
    if (w < 0)
        return -EIO;
    return w < (int)bufLen ? w : (int)bufLen;
}

int WantedProcReadInfo(vfs_ctx_t c, void *buf, size_t bufLen) {
    (void)c;
    int w = snprintf(
        (char *)buf, bufLen,
        "platform:\t%s\n"
        "version:\t%s\n"
        "supervisor_abi:\t%d\n"
        "max_wapps:\t%d\n"
        "max_wapp_name:\t%d B\n"
        "max_path:\t%d B\n"
        "wasm_stack:\t%d B\n"
        "wasm_heap:\t%d B\n"
        "wasm_worker_stack:\t%zu B\n"
        "wasm_max_pages:\t%d\n"
        "max_drivers:\t%d\n"
        "max_options:\t%d B\n"
        "max_layers:\t%d\n"
        "max_args:\t%d\n"
        "max_envs:\t%d\n"
        "log_slots:\t%d\n"
        "reg_slots:\t%d\n"
        "image_verify:\t%s\n"
        "image_verify_floor:\t%s\n"
        "reset_reason:\t%s\n",
        PlatformName(), WANTED_VERSION, WANTED_SUPERVISOR_ABI,
        CONFIG_WANTED_MAX_WAPPS, WAPP_MAX_NAME_LEN, CONFIG_WANTED_MAX_PATH_LEN,
        CONFIG_WANTED_WASM_STACK_SIZE, CONFIG_WANTED_WASM_HEAP_SIZE,
        PlatformWorkerStackSize(), CONFIG_WANTED_WASM_MAX_MEMORY_PAGES,
        CONFIG_WANTED_MAX_DRIVERS_CNT, CONFIG_WANTED_MAX_OPTIONS_SIZE,
        TARFS_MAX_LAYERS, WAPP_MAX_ARGS, WAPP_MAX_ENVS, CONFIG_WANTED_LOG_SLOTS,
        REGISTRY_MAX_ENTRIES,
        WantedImageVerifyEnforced() ? "enforcing" : "reporting",
        WantedImageVerifyFloor() ? "enforcing" : "reporting", resetReason());

    if (w < 0)
        return -EIO;

#ifdef CONFIG_WANTED_VFS_WBUS
    /* The largest wbus payload, which sizes a reader's buffer. Absent without
     * the driver. */
    if (w < (int)bufLen) {
        int n = snprintf((char *)buf + w, (size_t)((int)bufLen - w),
                         "wbus_payload:\t%d\n", CONFIG_WANTED_WBUS_PAYLOAD_MAX);
        if (n > 0 && w + n < (int)bufLen)
            w += n;
    }
#endif

    /* Build-time image digest, on a platform that stamps one. The line is
     * absent elsewhere, so a reader never mistakes an empty value for an
     * image that hashes to nothing. */
    char digest[FIRMWARE_DIGEST_HEX_LEN + 1];
    if (w < (int)bufLen && PlatformFirmwareDigest(digest, sizeof(digest)) > 0) {
        int n = snprintf((char *)buf + w, (size_t)((int)bufLen - w),
                         "digest:\t%s\n", digest);
        if (n > 0 && w + n < (int)bufLen)
            w += n;
    }

    /* The unit's own hardware identity, where the platform has a source for
     * one. Absent rather than empty, so a reader never takes a blank for an
     * identity the device does not have. */
    char serial[PLATFORM_SERIAL_MAX_LEN + 1];
    if (w < (int)bufLen && PlatformSerialNumber(serial, sizeof(serial)) > 0) {
        int n = snprintf((char *)buf + w, (size_t)((int)bufLen - w),
                         "serial:\t%s\n", serial);
        if (n > 0 && w + n < (int)bufLen)
            w += n;
    }

    w = WantedProcAppendFirmware((char *)buf, bufLen, w, WANTED_FIRMWARE_BOARD,
                                 WANTED_FIRMWARE_VARIANT);

    /* Available drivers: the merged core + platform table a launch config can
     * request on this build, so a supervisor can discover capability before
     * configuring a wapp. */
    if (w < (int)bufLen) {
        int n =
            snprintf((char *)buf + w, (size_t)((int)bufLen - w), "drivers:\t");
        if (n > 0 && w + n < (int)bufLen) {
            w += n;
            int d =
                WantedListDrivers((char *)buf + w, (size_t)((int)bufLen - w));
            if (d > 0)
                w += d;
/* A socket-driver capability listed with the driver names, so a supervisor
 * can gate a `role: listen` grant on it before a launch. */
#ifdef CONFIG_WANTED_VFS_SOCKET_LISTEN
            if (w < (int)bufLen)
                w += snprintf((char *)buf + w, (size_t)((int)bufLen - w),
                              " listen");
#endif
            if (w < (int)bufLen)
                w += snprintf((char *)buf + w, (size_t)((int)bufLen - w), "\n");
        }
    }

    /* One line for each registry store, last so a short reader loses these
     * before any other field. */
    registry_capacity_t cap[REGISTRY_MAX_STORES];
    int stores = RegistryCapacity(cap, REGISTRY_MAX_STORES);
    for (int i = 0; i < stores && w < (int)bufLen; i++) {
        int n = snprintf((char *)buf + w, (size_t)((int)bufLen - w),
                         "reg_store:\t%s %s unit=%u total=%u free=%u "
                         "largest_free=%u\n",
                         cap[i].name, cap[i].kind, (unsigned)cap[i].unit,
                         (unsigned)cap[i].total, (unsigned)cap[i].freeBytes,
                         (unsigned)cap[i].largestFree);
        if (n > 0 && w + n < (int)bufLen)
            w += n;
    }

    return w < (int)bufLen ? w : (int)bufLen;
}

/* Build a one-shot tarfs ctx (caller calls TarFsDestroy). Returns NULL with
 * *err=ENOEXEC for missing/empty/excess layers, or ENOMEM on index failure. */
static vfs_tarfs_ctx_t *wappTarfsInit(const wapp_t *w, int *err) {
    *err = ENOEXEC;
    if (!w || w->layer_cnt == 0 || w->layer_cnt > TARFS_MAX_LAYERS)
        return NULL;
    for (uint8_t i = 0; i < w->layer_cnt; i++)
        if (w->layers[i] == NULL || w->layer_lens[i] == 0)
            return NULL;
    vfs_tarfs_ctx_t *tarfs =
        TarFsInit((uint8_t *const *)w->layers, w->layer_lens, w->layer_cnt);
    if (tarfs == NULL)
        *err = ENOMEM;
    return tarfs;
}

#if CONFIG_WANTED_WASM_MAX_MEMORY_PAGES > 0
/* Largest initial linear-memory page count among a loaded module's memories,
 * or 0 if none: the fallback for a memory the bytes declare no section for,
 * such as an imported one. WAMR reports a shrunk memory here as one page. */
static uint32_t wappInitMemoryPages(wasm_module_t module) {
    uint32_t pages = 0, init;
    int32_t i, n;

    n = wasm_runtime_get_export_count(module);
    for (i = 0; i < n; i++) {
        wasm_export_t e;
        wasm_runtime_get_export_type(module, i, &e);
        if (e.kind == WASM_IMPORT_EXPORT_KIND_MEMORY) {
            init = wasm_memory_type_get_init_page_count(e.u.memory_type);
            if (init > pages)
                pages = init;
        }
    }
    n = wasm_runtime_get_import_count(module);
    for (i = 0; i < n; i++) {
        wasm_import_t im;
        wasm_runtime_get_import_type(module, i, &im);
        if (im.kind == WASM_IMPORT_EXPORT_KIND_MEMORY) {
            init = wasm_memory_type_get_init_page_count(im.u.memory_type);
            if (init > pages)
                pages = init;
        }
    }
    return pages;
}

/* The module's own declared max linear pages, or 0 when it declares none. */
static uint32_t wappMaxMemoryPages(wasm_module_t module) {
    uint32_t pages = 0, max;
    int32_t i, n;

    n = wasm_runtime_get_export_count(module);
    for (i = 0; i < n; i++) {
        wasm_export_t e;
        wasm_runtime_get_export_type(module, i, &e);
        if (e.kind == WASM_IMPORT_EXPORT_KIND_MEMORY) {
            max = wasm_memory_type_get_max_page_count(e.u.memory_type);
            if (max > pages)
                pages = max;
        }
    }
    n = wasm_runtime_get_import_count(module);
    for (i = 0; i < n; i++) {
        wasm_import_t im;
        wasm_runtime_get_import_type(module, i, &im);
        if (im.kind == WASM_IMPORT_EXPORT_KIND_MEMORY) {
            max = wasm_memory_type_get_max_page_count(im.u.memory_type);
            if (max > pages)
                pages = max;
        }
    }
    return pages;
}
#endif

/* Record why a launch ended before the wapp ran, and say so in the log. */
static void launchFailed(wapp_data_t *ctx, int err, const char *why) {
    if (ctx->launch_error == 0)
        ctx->launch_error = err;
    LOG_ERROR("wapp '%s': not launched, %s: %s", ctx->wapp->name, why,
              strerror(err));
}

/* Keep the first grant error; pass the result through. */
static int noteGrantError(wapp_data_t *ctx, int rc) {
    if (rc < 0 && ctx->launch_error == 0)
        ctx->launch_error = -rc;
    return rc;
}

static int wappRun(wapp_data_t *ctx) {
    wasm_function_inst_t f = NULL;
    wapp_t *wapp;
    vfs_tarfs_ctx_t *tarfs = NULL;
    const uint8_t *wasm = NULL;
    size_t wasmLen = 0;
    char err_buf[128];
    wasi_ctx_t *wasiCtx = NULL;
    int ret = 0;

    if (ctx == NULL) {
        DEBUG_TRACE("ctx is NULL");
        return -1;
    }

    /* exit_code is authoritative only on a clean exit; default to the sentinel
     * so a trap, or a launch that fails first, stays distinguishable. A pipe
     * console with `eof=ok` reads it when the wapp's VFS goes. */
    ensureTeardownLock();
    ctx->exit_code = WAPP_EXIT_CODE_NONE;
    ctx->launch_error = 0;
    resetRunState(ctx);

    if (ensureWamrInit() < 0) {
        launchFailed(ctx, EIO, "the runtime did not start");
        return -1;
    }

    /* WAMR's hardware bound check installs per-thread SIGSEGV trap
     * environment. Each worker thread that calls into wasm must initialise
     * its own env (idempotent if already done). */
    if (!wasm_runtime_init_thread_env()) {
        launchFailed(ctx, ENOMEM, "no runtime thread environment");
        return -1;
    }

    WappRamBind(ctx->id);
    wapp = ctx->wapp;

    DEBUG_TRACE("entering thread: %d", ctx->id);

    /* Build the per-wapp tarfs index once. The pre-fetched entrypoint feeds
     * the wasm load below, and the same ctx is attached to the vfs so the
     * prefix router resolves paths into the same layer stack. */
    int tarfsErr = 0;
    tarfs = wappTarfsInit(wapp, &tarfsErr);
    if (!tarfs) {
        launchFailed(ctx, tarfsErr, "cannot index the image");
        return -1;
    }

    if (TarFsSkipped(tarfs) > 0)
        LOG_ERROR("wapp '%s': the image holds %u entries that cannot be served"
                  " (links, devices, fifos)",
                  wapp->name, (unsigned)TarFsSkipped(tarfs));

    wasm = TarFsEntrypointWasm(tarfs, &wasmLen);
    if (!wasm) {
        launchFailed(ctx, ENOEXEC, "app.wasm absent from the image");
        ret = -1;
        goto _freeTarfs;
    }

    struct wamrData_t *wamr = WantedMalloc(sizeof(*wamr));
    if (!wamr) {
        launchFailed(ctx, ENOMEM, "out of memory for the runtime state");
        ret = -1;
        goto _freeTarfs;
    }
    /* Zeroed first: PlatformWappGetState can sample it once it is set. */
    memset(wamr, 0, sizeof(*wamr));
    ctx->wamr = wamr;

    /* WAMR's loader patches the buffer in place and holds references into it
     * for the module's lifetime. TarFS layer memory is shared with other
     * consumers, so copy to a heap buffer freed after wasm_runtime_unload. */
    ctx->wamr->wasm_bytes = WappRamMalloc((unsigned int)wasmLen);
    if (!ctx->wamr->wasm_bytes) {
        launchFailed(ctx, ENOMEM, "out of memory for the module");
        ret = -1;
        goto _freeWamr;
    }
    PlatformMappedCopy(ctx->wamr->wasm_bytes, wasm, wasmLen);
#if CONFIG_WANTED_WASM_MAX_MEMORY_PAGES > 0
    /* Read before the load: WAMR shrinks a memory the module never grows to
     * one page of the size it uses, which would pass any page cap. */
    uint32_t declared_pages = 0, declared_max;
    bool declared_has_max;
    const bool declared =
        WantedWasmMemoryProfile(ctx->wamr->wasm_bytes, wasmLen, &declared_pages,
                                &declared_has_max, &declared_max) == 0;
#endif

    DEBUG_TRACE("loading wasm: %p (%zu)", ctx->wamr->wasm_bytes, wasmLen);
    ctx->wamr->module = wasm_runtime_load(
        ctx->wamr->wasm_bytes, (uint32_t)wasmLen, err_buf, sizeof(err_buf));
    if (!ctx->wamr->module) {
        LOG_ERROR("wapp '%s': cannot load app.wasm: %s", wapp->name, err_buf);
        ctx->launch_error = strstr(err_buf, "allocate") ? ENOMEM : ENOEXEC;
        ret = -1;
        goto _freeWasmBytes;
    }

    uint32_t max_pages = CONFIG_WANTED_WASM_MAX_MEMORY_PAGES;
#if CONFIG_WANTED_WASM_MAX_MEMORY_PAGES > 0
    /* Refuse an image whose declared initial linear memory already exceeds the
     * per-wapp cap (the runtime cap only bounds later growth). */
    {
        uint32_t init_pages =
            declared ? declared_pages : wappInitMemoryPages(ctx->wamr->module);
        if (init_pages > CONFIG_WANTED_WASM_MAX_MEMORY_PAGES) {
            LOG_ERROR("wapp '%s': initial memory %u pages exceeds the %u-page "
                      "cap",
                      wapp->name, init_pages,
                      CONFIG_WANTED_WASM_MAX_MEMORY_PAGES);
            launchFailed(ctx, EFBIG, "initial memory over the cap");
            ret = -1;
            goto _unloadModule;
        }
        /* The cap only lowers: the runtime rejects an override above the
         * module's declared max. */
        uint32_t mod_max = wappMaxMemoryPages(ctx->wamr->module);
        if (mod_max > 0 && mod_max < max_pages)
            max_pages = mod_max;
    }
#endif

    InstantiationArgs inst_args;
    memset(&inst_args, 0, sizeof(inst_args));
    inst_args.default_stack_size = CONFIG_WANTED_WASM_STACK_SIZE;
    inst_args.host_managed_heap_size = CONFIG_WANTED_WASM_HEAP_SIZE;
    /* Cap linear-memory growth per wapp (0 = use the module's declared max). */
    inst_args.max_memory_pages = max_pages;
    ctx->wamr->instance = wasm_runtime_instantiate_ex(
        ctx->wamr->module, &inst_args, err_buf, sizeof(err_buf));
    if (!ctx->wamr->instance) {
        LOG_ERROR("wapp '%s': cannot instantiate: %s", wapp->name, err_buf);
        ctx->launch_error = strstr(err_buf, "allocate") ? ENOMEM : ENOEXEC;
        ret = -1;
        goto _unloadModule;
    }

    ctx->wamr->exec_env = wasm_runtime_create_exec_env(
        ctx->wamr->instance, CONFIG_WANTED_WASM_STACK_SIZE);
    if (!ctx->wamr->exec_env) {
        launchFailed(ctx, ENOMEM, "out of memory for the stack");
        ret = -1;
        goto _deinstantiate;
    }

    DEBUG_TRACE("getting context");
    wasiCtx = InitWasiContext();
    if (!wasiCtx) {
        launchFailed(ctx, ENOMEM, "out of memory for the WASI context");
        ret = -1;
        goto _destroyExecEnv;
    }

    ctx->vfs = VfsInit();
    if (!ctx->vfs) {
        launchFailed(ctx, ENOMEM, "out of memory for the namespace");
        ret = -1;
        goto _freeWasiCtx;
    }

    /* Hand the tarfs ctx off — VfsDestroy now frees it. */
    VfsAttachTarfs(ctx->vfs, tarfs);
    tarfs = NULL;

    /* Builtin /dev entries — always present regardless of wapp config. The
     * stdin/stdout/stderr aliases are registered after the console is installed
     * (below), so they can forward to the wapp's actual stream backing. */
    /* A blocking driver watches this beside its own resource, so a stop reaches
     * a wapp parked in a host call. */
    VfsSetWakeFd(ctx->vfs, PlatformWakeCreate());
    VfsSetReady(ctx->vfs, PlatformReadyNew());
    DevFs_Register(ctx->vfs, "null", VfsNullInit(wapp, NULL));

    /* The launch config decides whether this wapp reads the privileged /proc
     * entries. */
    VfsSetPrivileged(ctx->vfs, wapp->cfg.privileged);
    ProcFs_RegisterDir(ctx->vfs, "wapps", &WappsProcDirOps, true);
    ProcFs_Register(ctx->vfs, "memory", WantedProcReadMemory, true);
    if (PlatformCpuStats(NULL, 0) != -ENOTSUP)
        ProcFs_Register(ctx->vfs, "cpu", procReadCpu, true);
    /* clock_quality is unprivileged — any wapp may read it to decide whether
     * to trust the wall clock. */
    ProcFs_Register(ctx->vfs, "clock_quality", WantedProcReadClockQuality,
                    false);
    /* wanted exposes engine identity and resource ceilings; unprivileged so any
     * wapp can introspect the host it runs on. */
    ProcFs_Register(ctx->vfs, "wanted", WantedProcReadInfo, false);
    /* uptime is runtime state rather than identity, so it gets its own node;
     * unprivileged for the same reason /proc/wanted is. */
    ProcFs_Register(ctx->vfs, "uptime", WantedProcReadUptime, false);
    /* power is unprivileged so any wapp can show a battery icon. */
    ProcFs_Register(ctx->vfs, "power", WantedProcReadPower, false);
#ifdef CONFIG_WANTED_VFS_SOCKET
    /* net shows only the wapp's own sockets[] grants, which it already reaches
     * by fd, so it is unprivileged. */
    ProcFs_RegisterDir(ctx->vfs, "net", &NetProcDirOps, false);
#endif

    wasiCtx->vfsCtx = ctx->vfs;
    /* Before any mounts[] grant below can claim a preopen fd: guarantees root
     * gets the lowest one. See WasiCtxBindRoot's doc comment. */
    WasiCtxBindRoot(wasiCtx);

    /* Pass the launch config's args/envs through as WASI argv/envp. argv[0] is
     * the wapp name; user args occupy argv[1..]. */
    if (buildWasiArgs(wasiCtx, wapp) < 0) {
        launchFailed(ctx, ENOMEM, "out of memory for the arguments");
        ret = -1;
        goto _freeVfs;
    }
    wasm_runtime_set_user_data(ctx->wamr->exec_env, wasiCtx);

    /* install console (an unset slot falls back to its default backing) */
    ret = noteGrantError(
        ctx, installConsoleSlot(ctx, wapp, 0, DEFAULT_CONSOLE_IN, "<stdin>"));
    ret += noteGrantError(
        ctx, installConsoleSlot(ctx, wapp, 1, DEFAULT_CONSOLE_OUT, "<stdout>"));
    ret += noteGrantError(
        ctx, installConsoleSlot(ctx, wapp, 2, DEFAULT_CONSOLE_ERR, "<stderr>"));

    /* /dev/std{in,out,err} alias the just-installed console streams — opening
     * the /dev path reaches the same backing as the matching WASI fd (0/1/2).
     */
    DevFs_Register(
        ctx->vfs, "stdin",
        VfsStdioAliasInit(VfsStreamDriver(ctx->vfs, VFS_STDIN), VFS_STDIN));
    DevFs_Register(
        ctx->vfs, "stdout",
        VfsStdioAliasInit(VfsStreamDriver(ctx->vfs, VFS_STDOUT), VFS_STDOUT));
    DevFs_Register(
        ctx->vfs, "stderr",
        VfsStdioAliasInit(VfsStreamDriver(ctx->vfs, VFS_STDERR), VFS_STDERR));

#ifdef CONFIG_WANTED_VFS_WBUS
    /* The bus store exists from the first wbus grant on. Wapps launch on their
     * own threads, so the lock orders its creation. */
    for (size_t i = 0; i < wapp->cfg.driversCnt; i++) {
        if (strcmp(wapp->cfg.drivers[i].name, "wbus") != 0)
            continue;
        PlatformMutexLock(wappTeardownLock);
        (void)WbusStoreShared();
        PlatformMutexUnlock(wappTeardownLock);
        break;
    }
#endif

    /* drivers[]: device singletons. Each mounts at /dev/<name>; the name alone
     * determines the mount, so a config-supplied path is meaningless and
     * rejected. */
    vfs_driver_t *pipeDrv = NULL;
    for (size_t i = 0; i < wapp->cfg.driversCnt; i++) {
        const wapp_driver_t *d = &wapp->cfg.drivers[i];
        if (strcmp(d->name, "pipe") == 0) {
            /* Entries of a pipe grant merge into one /dev/pipe. */
            int rc = d->path[0] != '\0' || d->options[0] == '\0' ? -EINVAL : 0;
            if (rc == 0 && pipeDrv == NULL) {
                pipeDrv = PipeDriverCreateScoped(PipeStoreShared(), NULL);
                rc = pipeDrv != NULL ? 0 : -ENOMEM;
            }
            if (rc == 0)
                rc = PipeDriverGrant(pipeDrv, d->options);
            if (rc < 0)
                LOG_ERROR("drivers[%zu] 'pipe': bad grant '%s': %s", i,
                          d->options, strerror(-rc));
            ret += noteGrantError(ctx, rc);
            continue;
        }
        if (d->path[0] != '\0') {
            DEBUG_TRACE("drivers[%zu] '%s': path not allowed", i, d->name);
            ret += noteGrantError(ctx, -EINVAL);
            continue;
        }
        char mount[CONFIG_WANTED_MAX_PATH_LEN];
        snprintf(mount, sizeof(mount), WANTED_DEV_MOUNT_FMT, d->name);
        ret += noteGrantError(ctx, installEntry(ctx->vfs, wapp, "drivers", i,
                                                d->name, d->name, mount,
                                                d->options));
    }

    /* A wapp with no pipe grant reaches no pipe; /dev/pipe is present. */
    if (pipeDrv == NULL)
        pipeDrv = PipeDriverCreateScoped(PipeStoreShared(), NULL);
    if (pipeDrv == NULL ||
        DevFs_Register(ctx->vfs, "pipe", withWake(ctx->vfs, pipeDrv)) < 0)
        ret += noteGrantError(ctx, -ENOMEM);
    else if (wapp->name[0] != '\0' && PipeDriverBind(pipeDrv, wapp->name) < 0)
        ret += noteGrantError(ctx, -ENOSPC);

    /* sockets[]: named sockets created at /net/<name>. The transport spec is
     * the entry's address (carried in options, with its role and listen bounds
     * appended); a config-supplied path is rejected. */
    for (size_t i = 0; i < wapp->cfg.socketsCnt; i++) {
        const wapp_driver_t *s = &wapp->cfg.sockets[i];
        if (s->path[0] != '\0') {
            LOG_ERROR("sockets[%zu] '%s': name not allowed", i, s->name);
            ret += noteGrantError(ctx, -EINVAL);
            continue;
        }
        char mount[CONFIG_WANTED_MAX_PATH_LEN];
        snprintf(mount, sizeof(mount), WANTED_NET_MOUNT_FMT, s->name);
        ret += noteGrantError(ctx, installEntry(ctx->vfs, wapp, "sockets", i,
                                                "socket", s->name, mount,
                                                s->options));
    }

    /* mounts[]: file/backend drivers bound at an arbitrary absolute path. The
     * path is required, must be absolute, and must not fall under the fixed
     * /dev, /net or /proc namespaces. */
    for (size_t i = 0; i < wapp->cfg.mountsCnt; i++) {
        const wapp_driver_t *m = &wapp->cfg.mounts[i];
        if (m->path[0] != '/' || isReservedNamespace(m->path, "/dev") ||
            isReservedNamespace(m->path, "/net") ||
            isReservedNamespace(m->path, "/proc")) {
            LOG_ERROR("mounts[%zu] '%s': path '%s' must be absolute and "
                      "outside /dev, /net and /proc",
                      i, m->name, m->path);
            ret += noteGrantError(ctx, -EINVAL);
            continue;
        }
        if (strcmp(m->name, "platform") == 0) {
            /* A `platform` mount is a bind mount: the host dir named by
             * `options` is bound as a WASI preopen at m->path. A malformed
             * options string fails the launch. */
            char hostPath[CONFIG_WANTED_MAX_PATH_LEN];
            bool readonly;
            int rc = parsePlatformMountOptions(m->options, hostPath,
                                               sizeof(hostPath), &readonly);
            if (rc < 0) {
                LOG_ERROR("mounts[%zu] '%s': malformed options '%s'", i,
                          m->name, m->options);
                ret += noteGrantError(ctx, rc);
                continue;
            }
            const char *src = (hostPath[0] != '\0') ? hostPath : m->path;
            int host_fd = PlatformOpenStateDir(src, readonly);
            if (host_fd < 0) {
                LOG_ERROR("mounts[%zu] '%s': host dir '%s' unusable: %s", i,
                          m->name, src, strerror(-host_fd));
                /* A missing backing dir is a deployment error on a read-only
                 * mount and surfaced loudly. A read-write mount creates its
                 * dir, so an open failure there is environmental. */
                if (readonly)
                    ret += noteGrantError(ctx, host_fd);
                continue;
            }
            rc = WasiCtxAddPreopen(wasiCtx, m->path, src, host_fd, readonly);
            if (rc < 0) {
                DEBUG_TRACE("WasiCtxAddPreopen(%s) failed: %d", m->path, rc);
            }
        } else if (strcmp(m->name, "volume") == 0) {
            /* A `volume` mount is an engine-managed named store: the engine
             * owns the host location and the wapp names only the volume, so
             * the store is portable across hosts. */
            char volName[CONFIG_WANTED_MAX_PATH_LEN];
            bool readonly, shared;
            int rc = parseVolumeMountOptions(
                m->options, volName, sizeof(volName), &readonly, &shared);
            if (rc < 0) {
                LOG_ERROR("mounts[%zu] '%s': malformed options '%s'", i,
                          m->name, m->options);
                ret += noteGrantError(ctx, rc);
                continue;
            }
            char hostPath[CONFIG_WANTED_MAX_PATH_LEN];
            int n = shared
                        ? snprintf(hostPath, sizeof(hostPath),
                                   WANTED_VOLUME_SHARED_FMT,
                                   PlatformVolumeRoot(), volName)
                        : snprintf(hostPath, sizeof(hostPath),
                                   WANTED_VOLUME_PRIV_FMT, PlatformVolumeRoot(),
                                   wapp->name, volName);
            if (n < 0 || (size_t)n >= sizeof(hostPath)) {
                DEBUG_TRACE("mounts[%zu] '%s': volume path too long", i,
                            m->name);
                ret += noteGrantError(ctx, -ENAMETOOLONG);
                continue;
            }
            /* The engine provisions the volume, so the backing dir is created
             * even for a read-only grant; `readonly` governs only the wapp's
             * access. A provisioning failure fails the launch. */
            int host_fd = PlatformOpenStateDir(hostPath, false);
            if (host_fd < 0) {
                LOG_ERROR("mounts[%zu] '%s': volume dir '%s' unusable: %s", i,
                          m->name, hostPath, strerror(-host_fd));
                ret += noteGrantError(ctx, host_fd);
                continue;
            }
            rc = WasiCtxAddPreopen(wasiCtx, m->path, hostPath, host_fd,
                                   readonly);
            if (rc < 0) {
                DEBUG_TRACE("WasiCtxAddPreopen(%s) failed: %d", m->path, rc);
            }
#ifdef CONFIG_WANTED_VFS_LOGMOUNT
        } else if (strcmp(m->name, "log") == 0) {
            /* A `log` mount is the read-only directory view over the per-wapp
             * LogStore. `options` may carry `name=<wapp>` to scope the view to
             * one wapp; absent, it exposes every wapp's log. */
            vfs_driver_t *drv = VfsLogMountInit(wapp, m->options);
            if (drv == NULL) {
                LOG_ERROR("mounts[%zu] '%s': can't create log mount", i,
                          m->name);
                ret += noteGrantError(ctx, -EINVAL);
                continue;
            }
            int rc = VfsMountDriver(ctx->vfs, m->path, drv);
            if (rc < 0) {
                DEBUG_TRACE("VfsMountDriver(%s) failed: %d", m->path, rc);
                if (drv->Destroy)
                    drv->Destroy(drv);
                ret += noteGrantError(ctx, rc);
            }
#endif /* CONFIG_WANTED_VFS_LOGMOUNT */
        } else {
            ret += noteGrantError(ctx, installEntry(ctx->vfs, wapp, "mounts", i,
                                                    m->name, m->name, m->path,
                                                    m->options));
        }
    }

    if (ret < 0) {
        /* Every grant site records its errno; EINVAL stands in for one that
         * does not, so a failed grant never reads as a launch that began. */
        if (ctx->launch_error == 0)
            ctx->launch_error = EINVAL;
        LOG_ERROR("wapp '%s': not launched, a grant could not be installed",
                  wapp->name);
        goto _freeVfs;
    }

    f = wasm_runtime_lookup_function(ctx->wamr->instance, "entry");
    if (!f)
        f = wasm_runtime_lookup_function(ctx->wamr->instance, "_start");
    if (!f) {
        launchFailed(ctx, ENOEXEC, "no entry or _start export");
        ret = -1;
        goto _freeVfs;
    }

    DEBUG_TRACE("starting wapp: %d", ctx->id);
    uint32_t callArgv[1] = {(uint32_t)ctx->id};

    WappBurstBind(ctx, WantedIsSupervisor(wapp));
    bool called = wasm_runtime_call_wasm(ctx->wamr->exec_env, f, 1, callArgv);
    WappBurstUnbind(ctx);
    if (called) {
        /* Returned without trapping — a clean exit. A WASI wapp leaves through
         * proc_exit; a bare wapp just returns. The recorded code is
         * authoritative (0 if proc_exit was never called). */
        ctx->exit_code = wasiCtx->exit_code;
    } else {
        const char *exc = wasm_runtime_get_exception(ctx->wamr->instance);
        /* WAMR prefixes the stored string ("Exception: proc_exit"), so match a
         * substring rather than the bare token. */
        if (exc && strstr(exc, "proc_exit") != NULL) {
            /* Clean exit via proc_exit (explicit exit() or return from _start);
             * proc_exit recorded the code on the wasi context. */
            DEBUG_TRACE("normal exit via proc_exit");
            ctx->exit_code = wasiCtx->exit_code;
        } else if (isStopRequested(ctx) && exc &&
                   strstr(exc, "terminated by user") != NULL) {
            /* A requested stop leaves no exit code, like a trap, but ends
             * cleanly. */
            DEBUG_TRACE("stopped");
        } else {
            /* Genuine trap: no WASI exit code exists. Leave the sentinel and
             * report failure so the slot transitions RUNNING -> FAILURE. */
            LOG_ERROR("wapp '%s' trapped: %s", wapp->name,
                      exc ? exc : "(no exception)");
            ret = -1;
            goto _freeVfs;
        }
    }

    DEBUG_TRACE("normal exit");

    return 0;

_freeVfs:
    setEnding(ctx, true);
    VfsDestroy(&ctx->vfs);
_freeWasiCtx:
    FreeWasiContext(wasiCtx);
_destroyExecEnv:
    wasm_runtime_destroy_exec_env(ctx->wamr->exec_env);
_deinstantiate:
    setEnding(ctx, true);
    wasm_runtime_deinstantiate(ctx->wamr->instance);
_unloadModule:
    wasm_runtime_unload(ctx->wamr->module);
_freeWasmBytes:
    WappRamFree(ctx->wamr->wasm_bytes);
_freeWamr:
    setEnding(ctx, true);
    WantedFree(ctx->wamr);
    /* The platform slot keeps pointing at this wapp_data_t; null the freed WAMR
     * handle so a later PlatformWappGetState (which samples per-wapp memory)
     * never dereferences a dangling instance. */
    ctx->wamr = NULL;
_freeTarfs:
    if (tarfs)
        TarFsDestroy(tarfs);

    DEBUG_TRACE("end");

    return ret < 0 ? ret : -1;
}

/* Each slot's thread CPU clock, taken as its run starts; guarded by
 * wappTeardownLock, which the run creates first. */
static plat_cpu_clock_t wappCpu[CONFIG_WANTED_MAX_WAPPS];

int WantedWappRun(wapp_data_t *ctx) {
    if (ctx == NULL || ctx->id >= CONFIG_WANTED_MAX_WAPPS)
        return wappRun(ctx);
    ensureTeardownLock();
    PlatformMutexLock(wappTeardownLock);
    PlatformThreadCpuClock(&wappCpu[ctx->id]);
    PlatformMutexUnlock(wappTeardownLock);
    int r = wappRun(ctx);
    /* The thread ends after this, and a clock must not outlive its task. */
    PlatformMutexLock(wappTeardownLock);
    wappCpu[ctx->id].valid = false;
    PlatformMutexUnlock(wappTeardownLock);
    return r;
}

/* Fill the figures of a live instance. The caller holds wappTeardownLock. */
static void instanceMemStats(const wapp_data_t *ctx, wapp_state_t *out) {
    const struct wamrData_t *wamr = ctx->wamr;
    if (wamr == NULL || wamr->instance == NULL)
        return;

    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(wamr->instance);
    if (mem == NULL)
        return; /* a module that declares no linear memory */

    uint64_t pages_cur = wasm_memory_get_cur_page_count(mem);
    uint64_t pages_max = wasm_memory_get_max_page_count(mem);
    uint64_t bytes_per_page = wasm_memory_get_bytes_per_page(mem);

    out->mem_pages_cur = (uint32_t)pages_cur;
    out->mem_pages_max = (uint32_t)pages_max;
    out->mem_bytes_cur = (size_t)(pages_cur * bytes_per_page);
    out->mem_bytes_max = (size_t)(pages_max * bytes_per_page);
    out->ram_bytes += out->mem_bytes_cur;
}

void WantedWappMemStats(const wapp_data_t *ctx, bool running,
                        wapp_state_t *out) {
    out->mem_pages_cur = 0;
    out->mem_pages_max = 0;
    out->mem_bytes_cur = 0;
    out->mem_bytes_max = 0;
    out->ram_bytes = 0;
    if (ctx == NULL)
        return;
    out->ram_bytes = imageRam(ctx->wapp);
    if (!running)
        return;
    out->ram_bytes += PlatformWorkerStackSize() + WappRamHeld(ctx->id);
    if (wappTeardownLock == NULL)
        return;
    /* A wapp reads RUNNING until its teardown is over; `ending` is set first,
     * under this lock. */
    PlatformMutexLock(wappTeardownLock);
    if (!ctx->ending)
        instanceMemStats(ctx, out);
    PlatformMutexUnlock(wappTeardownLock);
}

void WantedWappCpuStats(const wapp_data_t *ctx, bool running,
                        wapp_state_t *out) {
    out->cpu_us = -1;
    if (!running || ctx == NULL || ctx->id >= CONFIG_WANTED_MAX_WAPPS ||
        wappTeardownLock == NULL)
        return;
    PlatformMutexLock(wappTeardownLock);
    int64_t ns = PlatformThreadCpuNs(&wappCpu[ctx->id]);
    PlatformMutexUnlock(wappTeardownLock);
    if (ns >= 0)
        out->cpu_us = ns / 1000;
}

void WantedWappStop(wapp_data_t *ctx) {
    /* Instance teardown only applies to a wapp that ran to completion; on the
     * failure path WantedWappRun has already unwound the WAMR instance. */
    if (ctx->lastStatus == 0) {
        DEBUG_TRACE("start");

        setEnding(ctx, true);
        VfsDestroy(&ctx->vfs);

        wasi_ctx_t *wasiCtx =
            (wasi_ctx_t *)wasm_runtime_get_user_data(ctx->wamr->exec_env);
        FreeWasiContext(wasiCtx);

        wasm_runtime_destroy_exec_env(ctx->wamr->exec_env);
        wasm_runtime_deinstantiate(ctx->wamr->instance);
        wasm_runtime_unload(ctx->wamr->module);
        WappRamFree(ctx->wamr->wasm_bytes);
        WantedFree(ctx->wamr);
        ctx->wamr = NULL;

        DEBUG_TRACE("end");
    }

    WappRamUnbind(ctx->id);

    /* Symmetric counterpart to wasm_runtime_init_thread_env(), run on every
     * exit path: it restores this thread's stack guard pages and frees its
     * signal alternate stack. Self-guards when no env was initialised. */
    wasm_runtime_destroy_thread_env();
}

static void terminateWapp(wapp_data_t *ctx, bool requested) {
    if (ctx == NULL)
        return;
    PlatformMutexLock(wappTeardownLock);
    if (!ctx->ending) {
        if (requested)
            ctx->stopRequested = true;
        /* The terminate flag ends the WASM call at its next instruction; the
         * wake and the ready stop end a blocked host call. */
        if (ctx->wamr != NULL && ctx->wamr->instance != NULL)
            wasm_runtime_terminate(ctx->wamr->instance);
        PlatformWakeRaise(VfsWakeFd(ctx->vfs));
        PlatformReadyStop(VfsReady(ctx->vfs));
    }
    PlatformMutexUnlock(wappTeardownLock);
}

void WantedWappTerminate(wapp_data_t *ctx) { terminateWapp(ctx, true); }

void WantedWappAbort(wapp_data_t *ctx) { terminateWapp(ctx, false); }

/* Reload state. Single bytes are atomic on every target; `volatile` keeps the
 * run loop from caching a value the supervisor's thread changed. `reloadArmed`
 * is consumed at the next respawn; `pinBuiltin` survives a reload. */
static volatile uint8_t supervisorReloadArmed;
static volatile uint8_t supervisorPinBuiltin;
/* Which image the last load took, so the health machine judges what is
 * running rather than what the configuration asked for. */
static bool supervisorRanBuiltin;

/* Image path to read: configured normally, compiled-in once rolled back. */
static const char *supervisorImagePath(const wantedConfig_t *cfg) {
    if (supervisorPinBuiltin)
        return SUPERVISOR_IMAGE_PATH;
    return (cfg && cfg->supervisorImagePath[0]) ? cfg->supervisorImagePath
                                                : SUPERVISOR_IMAGE_PATH;
}

/* A supervisor image named "registry:<name>[:<version>]" comes from the
 * wapp registry, which is what a control plane can install into.
 * Anything else is a platform image path. */
#define SUPERVISOR_REGISTRY_PREFIX "registry:"

static bool supervisorIsRegistryRef(const char *path) {
    const size_t prefix = sizeof(SUPERVISOR_REGISTRY_PREFIX) - 1;

    return strncmp(path, SUPERVISOR_REGISTRY_PREFIX, prefix) == 0 &&
           path[prefix] != '\0';
}

/* Load a supervisor image the registry holds. The reference is the one a
 * launch config's `image` uses, so a supervisor is stored and named the
 * same way as every other image. */
static int loadSupervisorFromRegistry(const char *path, wapp_t *w) {
    const size_t prefix = sizeof(SUPERVISOR_REGISTRY_PREFIX) - 1;
    reg_entry_t e;
    const char *ref = path + prefix;
    const char *colon;

    memset(&e, 0, sizeof(e));
    colon = strchr(ref, ':');
    if (colon != NULL) {
        size_t nlen = (size_t)(colon - ref);

        if (nlen >= WAPP_MAX_NAME_LEN) {
            nlen = WAPP_MAX_NAME_LEN - 1;
        }

        memcpy(e.name, ref, nlen);
        e.name[nlen] = '\0';
        strncpy(e.version, colon + 1, WAPP_MAX_VERSION_LEN - 1);
        e.version[WAPP_MAX_VERSION_LEN - 1] = '\0';
    } else {
        strncpy(e.name, ref, WAPP_MAX_NAME_LEN - 1);
        e.name[WAPP_MAX_NAME_LEN - 1] = '\0';
    }

    int ret = RegistryLoad(&e, w);
    if (ret < 0)
        return ret;

    int gate = WantedImageVerifyGate(&e, w);
    if (gate < 0) {
        PlatformWappUnload(w);
        memset((void *)w->layers, 0, sizeof(w->layers));
        memset(w->layer_lens, 0, sizeof(w->layer_lens));
        w->layer_cnt = 0;
        return gate;
    }
    return ret;
}

/* Version the firmware's own supervisor image was built from. Empty where the
 * build does not stamp one, which reads as unordered and changes nothing. */
#ifndef WANTED_SUPERVISOR_BUNDLED_VERSION
#define WANTED_SUPERVISOR_BUNDLED_VERSION ""
#endif

/* Version a versionless `registry:<name>` reference resolves to, by the same
 * first-name-match rule the loader uses. False when the registry holds none. */
static bool installedSupervisorVersion(const char *ref, char *out, size_t len) {
    reg_entry_t list[CONFIG_WANTED_MAX_WAPPS];

    if (strchr(ref, ':') != NULL) /* pinned by the config; not ours to judge */
        return false;

    int num = RegistryRead(list, CONFIG_WANTED_MAX_WAPPS);
    if (num < 0)
        return false;
    if (num > CONFIG_WANTED_MAX_WAPPS)
        num = CONFIG_WANTED_MAX_WAPPS;

    for (int i = 0; i < num; i++) {
        if (strncmp(list[i].name, ref, WAPP_MAX_NAME_LEN) == 0) {
            strncpy(out, list[i].version, len - 1);
            out[len - 1] = '\0';
            return true;
        }
    }
    return false;
}

/* True when the firmware carries a newer supervisor than the installed one a
 * versionless reference would load. A firmware update replaces only the image
 * the app partition holds. */
static bool bundledSupervisorIsNewer(const char *path,
                                     const wantedConfig_t *cfg) {
    char installed[WAPP_MAX_VERSION_LEN];

    if (cfg == NULL || !cfg->supervisorPreferBundled)
        return false;
    if (!supervisorIsRegistryRef(path))
        return false;

    const char *ref = path + sizeof(SUPERVISOR_REGISTRY_PREFIX) - 1;
    if (!installedSupervisorVersion(ref, installed, sizeof(installed)))
        return false;

    return VersionNewer(WANTED_SUPERVISOR_BUNDLED_VERSION, installed);
}

/* Load the supervisor image, falling back to the compiled-in one. */
static int loadSupervisorImage(wapp_t *w, const wantedConfig_t *cfg) {
    const char *path = supervisorImagePath(cfg);

    if (bundledSupervisorIsNewer(path, cfg)) {
        DEBUG_TRACE("firmware supervisor %s is newer than %s; running it",
                    WANTED_SUPERVISOR_BUNDLED_VERSION, path);
        path = SUPERVISOR_IMAGE_PATH;
    }

    int ret = supervisorIsRegistryRef(path)
                  ? loadSupervisorFromRegistry(path, w)
                  : PlatformWappLoad(path, w);

    if (ret < 0 && strcmp(path, SUPERVISOR_IMAGE_PATH) != 0) {
        DEBUG_TRACE("staged supervisor %s failed (%d); using built-in %s", path,
                    ret, SUPERVISOR_IMAGE_PATH);
        path = SUPERVISOR_IMAGE_PATH;
        ret = PlatformWappLoad(path, w);
    }
    supervisorRanBuiltin = (strcmp(path, SUPERVISOR_IMAGE_PATH) == 0);
    /* The compiled-in image has no registry entry; its version is the stamp. */
    if (ret >= 0 && supervisorRanBuiltin && w->version[0] == '\0') {
        strncpy(w->version, WANTED_SUPERVISOR_BUNDLED_VERSION,
                WAPP_MAX_VERSION_LEN - 1);
        w->version[WAPP_MAX_VERSION_LEN - 1] = '\0';
    }

    if (ret < 0) {
        DEBUG_TRACE("failed to load supervisor image from %s: %d", path, ret);
        /* Drop the layer bookkeeping so the struct keeps its invariant: a
         * valid wapp has layer_cnt >= 1. PlatformWappUnload takes a const
         * wapp_t, so a failed reload would otherwise leave layers[0] freed. */
        memset((void *)w->layers, 0, sizeof(w->layers));
        memset(w->layer_lens, 0, sizeof(w->layer_lens));
        w->layer_cnt = 0;
    }

    return ret;
}

/* The host directory a `platform` mount binds — where a supervisor keeps its
 * state, and so where it writes the launch-config overlay. False when the
 * config grants no such mount, which is a supervisor with nowhere to write. */
static bool supervisorStateRoot(const wapp_config_t *cfg, char *out,
                                size_t outLen) {
    for (size_t i = 0; i < cfg->mountsCnt; i++) {
        const wapp_driver_t *m = &cfg->mounts[i];
        char hostPath[CONFIG_WANTED_MAX_PATH_LEN];
        bool readonly;

        if (strcmp(m->name, "platform") != 0)
            continue;
        if (parsePlatformMountOptions(m->options, hostPath, sizeof(hostPath),
                                      &readonly) < 0)
            continue;

        const char *src = (hostPath[0] != '\0') ? hostPath : m->path;
        strncpy(out, src, outLen - 1);
        out[outLen - 1] = '\0';
        return true;
    }
    return false;
}

/* The grants in effect plus any overlay address for a socket they leave unset;
 * false keeps the current grants. Merging from the live grants makes a repeat
 * reload add nothing. */
static bool supervisorGrantsWithOverlay(const wapp_t *w, wapp_config_t *out) {
    char root[CONFIG_WANTED_MAX_PATH_LEN];

    *out = w->cfg;
    if (!supervisorStateRoot(out, root, sizeof(root)))
        return false;
    return WantedMergeConfigOverlay(out, root) == 0;
}

int WantedSupervisorReload(void) {
    supervisorReloadArmed = 1;
    return 0;
}

int WantedSupervisorRollback(void) {
    /* Already on the built-in image — nothing to fall back to. */
    if (supervisorPinBuiltin)
        return -1;

    supervisorPinBuiltin = 1;
    supervisorReloadArmed = 1;
    return 0;
}

/* Consecutive observations a supervisor must be seen running before an exit
 * counts as ordinary. A platform run loop polls at 1 Hz, so this is seconds:
 * clear of a normal startup, far below any real working lifetime. */
#define SUPERVISOR_HEALTHY_TICKS 10

/* True while the running image is a staged one, thus a rollback has somewhere
 * to go. Reads what the last load actually took, since a configured image is
 * not always the one that ran. */
static bool supervisorStaged(void) {
    if (supervisorPinBuiltin)
        return false;
    return !supervisorRanBuiltin;
}

supervisorHealth_t WantedSupervisorObserve(bool running, bool failed,
                                           bool exited) {
    static int healthyTicks;
    static int failures;

    if (running) {
        if (healthyTicks < SUPERVISOR_HEALTHY_TICKS)
            healthyTicks++;
        /* Only a supervisor that ran its full healthy span clears the count.
         * Clearing on any running tick would let an image that dies just short
         * of that span restart forever, each attempt erasing the last. */
        if (healthyTicks >= SUPERVISOR_HEALTHY_TICKS)
            failures = 0;
        return SUPERVISOR_HEALTHY;
    }

    /* A launch that failed outright, or a staged image that reached its entry
     * point and left again at once, which is what an incompatible supervisor
     * looks like. Judged only while a staged image runs; see the docs. */
    bool suspect = failed || (exited && supervisorStaged() &&
                              healthyTicks < SUPERVISOR_HEALTHY_TICKS);
    healthyTicks = 0;

    if (!suspect) {
        failures = 0;
        return SUPERVISOR_RESPAWN;
    }
    if (++failures < MAX_SUPERVISOR_LAUNCH_FAILURES)
        return SUPERVISOR_RESPAWN;

    failures = 0;
    return WantedSupervisorRollback() == 0 ? SUPERVISOR_ROLLED_BACK
                                           : SUPERVISOR_UNRECOVERABLE;
}

/* The supervisor's descriptor once built; read only by WantedIsSupervisor. */
static wapp_t *supervisorDesc;

bool WantedIsSupervisor(const wapp_t *wapp) {
    return wapp != NULL && wapp == supervisorDesc;
}

wapp_t *WantedGetCurrentSupervisor(void) {
    int ret = 0;
    static wapp_t *w = NULL;

    if (NULL != w) {
        /* An armed reload re-reads the image in place. The old mapping is
         * dropped only here, while no supervisor is running. */
        if (supervisorReloadArmed) {
            supervisorReloadArmed = 0;
            /* Re-derive the grants before teardown, so a refused overlay
             * leaves the running instance on the grants it has. */
            /* Heap: a wapp_config_t is tens of kilobytes, far past what a
             * task stack can hold. A failed allocation refuses the overlay,
             * which the running grants already tolerate. */
            wapp_config_t *merged = WantedMalloc(sizeof(*merged));
            bool remerged =
                NULL != merged && supervisorGrantsWithOverlay(w, merged);
            PlatformWappUnload(w);
            if (remerged)
                w->cfg = *merged;
            WantedFree(merged);
            loadSupervisorImage(w, WantedGetConfig());
        }
        return w;
    }

    w = WantedMalloc(sizeof(wapp_t));
    supervisorDesc = w;
    /* The supervisor is loaded directly, so the loader never stamps its image
     * and version fields. Zero them so the control-plane string nodes read
     * empty rather than uninitialised memory. */
    memset(w, 0, sizeof(wapp_t));
    const wantedConfig_t *cfg = WantedGetConfig();

    if (cfg == NULL || !cfg->supervisorCfg.valid) {
        // Load defaults, supervisor config invalid
        const char *def =
#include "default_supervisor_cfg.json.h"
            ;

        DEBUG_TRACE("loading defaults");
        ret =
            WantedParseCtrlActionJson(def, strlen(def), w->name, NULL, &w->cfg);
        if (ret < 0) {
            DEBUG_TRACE("error during loading of defaults: %d", ret);
            return w;
        }
    } else {
        DEBUG_TRACE("using global config");
        w->cfg = cfg->supervisorCfg;
        memcpy(w->name, "supervisor", 11);
    }
    if (ret < 0)
        return w;

    /* Merge a persisted overlay into the first launch too, or a device loses
     * its control-plane grants on every reset after enrolment. */
    wapp_config_t *merged = WantedMalloc(sizeof(*merged));
    if (merged != NULL) {
        if (supervisorGrantsWithOverlay(w, merged))
            w->cfg = *merged;
        WantedFree(merged);
    }

    loadSupervisorImage(w, cfg);

    return w;
}

int WantedStart(const char *cfg, size_t cfgLen) {
    int ret;
    wapp_t *app;

    /* Before anything can log: the origin every line stamp counts from, then
     * the previous boot's ring is adopted and this boot's writes go to the
     * other half. */
    LogStoreUptimeInit();
    LogStorePersistInit(LogStore());
    RegistryInit();
    ensureTeardownLock();
    PlatformThreadCaptureBase();
    WappBurstInit();

    ret = WantedParseConfig(cfg, cfgLen);
    DEBUG_TRACE("WantedParseConfig -> %d", ret);
    if (ret < 0)
        return ret;

    ret = ensureWamrInit();
    DEBUG_TRACE("ensureWamrInit -> %d", ret);
    if (ret < 0)
        return -1;

#ifdef CONFIG_WANTED_VFS_RTC
    /* The board registered its clock devices already; the supervisor reads the
     * clock quality as soon as it runs. */
    bool clockSet = RtcBoot();
    DEBUG_TRACE("RtcBoot -> %d", (int)clockSet);
    (void)clockSet;
#endif
#ifdef CONFIG_WANTED_VFS_BLE
    if (BleBoot() < 0)
        LOG_ERROR("ble: boot failed");
#endif

    app = WantedGetCurrentSupervisor();
    DEBUG_TRACE("WantedGetCurrentSupervisor -> %p", (void *)app);

    if (WappBurstWatchdogStart() < 0)
        LOG_ERROR("the execution watchdog did not start");

    ret = PlatformWappStart(app);
    DEBUG_TRACE("PlatformWappStart -> %d", ret);
    if (ret < 0) {
        WappBurstWatchdogStop();
        return ret;
    }

    PlatformWappLoop();
    DEBUG_TRACE("PlatformWappLoop returned");
    WappBurstWatchdogStop();

    return 0;
}
