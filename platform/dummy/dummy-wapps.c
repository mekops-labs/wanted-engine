/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <platform.h>
#include <registry.h>

#include "dummy-fs.h"

/* In-memory wapp runtime state backing PlatformWappGetState, mutated by
 * PlatformWappStart/Stop so a control-plane round-trip is testable without a
 * WASM runtime. Tests seed and clear it through DummyWappState*. */

#define DUMMY_WAPP_MAX_ENTRIES CONFIG_WANTED_MAX_WAPPS

static wapp_state_t g_state[DUMMY_WAPP_MAX_ENTRIES];
static int g_used[DUMMY_WAPP_MAX_ENTRIES];

static int state_find(const char *name) {
    for (int i = 0; i < DUMMY_WAPP_MAX_ENTRIES; i++) {
        if (g_used[i] && strncmp(g_state[i].name, name, WAPP_MAX_NAME_LEN) == 0)
            return i;
    }
    return -1;
}

static int state_alloc(void) {
    for (int i = 0; i < DUMMY_WAPP_MAX_ENTRIES; i++) {
        if (!g_used[i])
            return i;
    }
    return -1;
}

/* ── Test control ───────────────────────────────────────────────────────── */

void DummyWappStateReset(void) {
    memset(g_state, 0, sizeof(g_state));
    memset(g_used, 0, sizeof(g_used));
}

int DummyWappStateSeed(const wapp_state_t *states, size_t count) {
    if (!states)
        return -EINVAL;

    int stored = 0;
    for (size_t i = 0; i < count; i++) {
        int idx = state_find(states[i].name);
        if (idx < 0) {
            idx = state_alloc();
            if (idx < 0)
                return -ENOSPC;
            g_used[idx] = 1;
        }
        g_state[idx] = states[i];
        stored++;
    }
    return stored;
}

/* ── Platform wapp API ──────────────────────────────────────────────────── */

int PlatformWappLoad(const char *name, wapp_t *wapp) {
    (void)name;
    (void)wapp;
    return 0;
}

int PlatformWappUnload(const wapp_t *wapp) {
    RegistryUnload(wapp);
    return 0;
}

size_t PlatformWorkerStackSize(void) {
    return CONFIG_WANTED_WASM_WORKER_STACK_SIZE;
}

static void (*onStart)(wapp_t *wapp);

void DummyWappStartHook(void (*hook)(wapp_t *wapp)) { onStart = hook; }

/* Signature fixed by the platform.h PlatformWappStart contract. */
/* cppcheck-suppress constParameterPointer */
int PlatformWappStart(wapp_t *app) {
    if (!app)
        return -EINVAL;
    if (onStart != NULL)
        onStart(app);

    int idx = state_find(app->name);
    if (idx < 0) {
        idx = state_alloc();
        if (idx < 0)
            return -ENOSPC;
        memset(&g_state[idx], 0, sizeof(g_state[idx]));
        strncpy(g_state[idx].name, app->name, WAPP_MAX_NAME_LEN - 1);
        g_state[idx].name[WAPP_MAX_NAME_LEN - 1] = '\0';
        g_state[idx].id = (uint8_t)(idx + 1);
        g_used[idx] = 1;
    }
    strncpy(g_state[idx].image, app->image, WAPP_MAX_NAME_LEN - 1);
    g_state[idx].image[WAPP_MAX_NAME_LEN - 1] = '\0';
    strncpy(g_state[idx].version, app->version, WAPP_MAX_VERSION_LEN - 1);
    g_state[idx].version[WAPP_MAX_VERSION_LEN - 1] = '\0';
    g_state[idx].status = RUNNING;
    g_state[idx].exit_code = WAPP_EXIT_CODE_NONE;
    return 0;
}

static int endWapp(const char *name, status_t status) {
    if (!name)
        return -EINVAL;

    int idx = state_find(name);
    if (idx < 0)
        return -ENOENT;
    g_state[idx].status = status;
    return 0;
}

int PlatformWappStop(const char *name) { return endWapp(name, EXITED); }

int PlatformWappAbort(const char *name) { return endWapp(name, FAILURE); }

int PlatformWappRelease(const char *name) {
    if (!name)
        return -EINVAL;

    int idx = state_find(name);
    if (idx < 0)
        return -ENOENT;

    /* Only a terminal slot can be released; a running/starting wapp must be
     * stopped first. */
    if (g_state[idx].status != EXITED && g_state[idx].status != FAILURE)
        return -EBUSY;

    g_used[idx] = 0;
    memset(&g_state[idx], 0, sizeof(g_state[idx]));
    return 0;
}

void PlatformWappLoop(void) {}

void PlatformSetProcessArgs(int argc, char **argv) {
    (void)argc;
    (void)argv;
}

void PlatformRequestShutdown(void) {}

void PlatformRequestReboot(void) {}

int PlatformWappGetState(wapp_state_t *apps, size_t appsLen) {
    int n = 0;
    for (int i = 0; i < DUMMY_WAPP_MAX_ENTRIES; i++) {
        if (!g_used[i])
            continue;
        if (apps != NULL && (size_t)n < appsLen)
            apps[n] = g_state[i];
        n++;
    }
    return n;
}
