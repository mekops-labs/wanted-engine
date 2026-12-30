/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <wanted_log.h>

#include <platform.h>
#include <wanted-api.h>
#include <wanted-autoconf.h>
#include <wapp-burst.h>

#ifdef CONFIG_WANTED_EXEC_WATCHDOG

#define NS_PER_MS 1000000LL
#define YIELD_MIN_NS NS_PER_MS
#define SCAN_MIN_MS 10
#define SUPERVISOR_RUN_NS (CONFIG_WANTED_SUPERVISOR_RUN_MS * NS_PER_MS)
#define WATCHDOG_STACK 4096
#define NAME_LEN sizeof(((wapp_t *)0)->name)

typedef struct burst_t {
    wapp_data_t *ctx;
    int64_t startNs;
    /* The run's start on the thread's CPU clock; -1 without one. */
    int64_t startCpu;
    plat_cpu_clock_t cpu;
    int64_t budgetNs;
    int64_t waitNs;
    unsigned depth;
    unsigned ended;
    bool bound;
    bool supervisor;
} burst_t;

/* A run over budget, ended after the lock is released. */
typedef struct over_t {
    wapp_data_t *ctx;
    char name[NAME_LEN];
    int64_t ranNs;
} over_t;

static burst_t table[CONFIG_WANTED_MAX_WAPPS];
/* The supervisor's run, outside the table, so no scan ends it. */
static burst_t supervisorRun;
static platform_mutex_t *lock;
static plat_thread_t *thread;
static bool stopping;

static bool isStopping(void) {
    bool stop;

    PlatformMutexLock(lock);
    stop = stopping;
    PlatformMutexUnlock(lock);
    return stop;
}

static int64_t monotonicNs(void) {
    plat_timestamp_t t = 0;

    PlatformClockGetTime(PLAT_CLOCKID_MONOTONIC, &t);
    return (int64_t)t;
}

static int64_t (*clockFn)(void) = monotonicNs;
/* A test clock replaces the CPU clocks too, so a run is its wall time. */
static bool useCpu = true;

static int64_t nowNs(void) { return clockFn(); }

void WappBurstSetClock(int64_t (*clock)(void)) {
    clockFn = clock != NULL ? clock : monotonicNs;
    useCpu = clock == NULL;
}

static int64_t cpuNow(burst_t *b) {
    return useCpu ? PlatformThreadCpuNs(&b->cpu) : -1;
}

void WappBurstInit(void) {
    if (lock == NULL)
        lock = PlatformMutexNew();
}

void WappBurstBind(wapp_data_t *ctx, bool supervisor) {
    if (lock == NULL || ctx == NULL)
        return;
    if (supervisor) {
        memset(&supervisorRun, 0, sizeof(supervisorRun));
        supervisorRun.ctx = ctx;
        supervisorRun.supervisor = true;
        supervisorRun.startCpu = -1;
        supervisorRun.startNs = nowNs();
        PlatformThreadSetData(&supervisorRun);
        return;
    }
    if (ctx->id >= CONFIG_WANTED_MAX_WAPPS)
        return;
    burst_t *b = &table[ctx->id];
    plat_cpu_clock_t cpu;

    PlatformThreadCpuClock(&cpu);
    PlatformMutexLock(lock);
    uint32_t ms = ctx->wapp != NULL ? ctx->wapp->cfg.burstMs : 0;

    if (ms > WAPP_BURST_CEILING_MS)
        ms = WAPP_BURST_CEILING_MS;
    b->ctx = ctx;
    b->cpu = cpu;
    b->budgetNs = (int64_t)ms * NS_PER_MS;
    b->startNs = nowNs();
    b->startCpu = cpuNow(b);
    b->depth = 0;
    b->bound = true;
    PlatformMutexUnlock(lock);
    PlatformThreadSetData(b);
}

void WappBurstUnbind(const wapp_data_t *ctx) {
    if (lock == NULL || ctx == NULL || ctx->id >= CONFIG_WANTED_MAX_WAPPS)
        return;
    burst_t *b = &table[ctx->id];

    PlatformMutexLock(lock);
    if (b->ctx == ctx) {
        b->bound = false;
        b->ctx = NULL;
    }
    PlatformMutexUnlock(lock);
    PlatformThreadSetData(NULL);
}

void WappBurstWaitBegin(void) {
    burst_t *b = PlatformThreadGetData();

    if (b == NULL)
        return;
    PlatformMutexLock(lock);
    if (b->depth == 0)
        b->waitNs = nowNs();
    b->depth++;
    PlatformMutexUnlock(lock);
}

void WappBurstWaitEnd(void) {
    burst_t *b = PlatformThreadGetData();

    if (b == NULL)
        return;
    PlatformMutexLock(lock);
    bool outermost = false;

    if (b->depth > 0) {
        b->depth--;
        outermost = b->depth == 0;
    }
    if (outermost) {
        int64_t now = nowNs();

        if (now - b->waitNs >= YIELD_MIN_NS) {
            b->startNs = now;
            b->startCpu = b->supervisor ? -1 : cpuNow(b);
        }
    }
    PlatformMutexUnlock(lock);
}

bool WappBurstPause(void) {
    burst_t *b = PlatformThreadGetData();

    if (b == NULL || !b->supervisor || nowNs() - b->startNs < SUPERVISOR_RUN_NS)
        return false;
    /* A platform sleeps a whole tick at the least. */
    PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC, NS_PER_MS, 0);
    b->startNs = nowNs();
    return true;
}

/* How long the run has gone: CPU time where the thread has a CPU clock, so
 * time preempted is not charged; wall time otherwise. */
static int64_t ranNs(burst_t *b, int64_t now) {
    int64_t cpu = b->startCpu >= 0 ? cpuNow(b) : -1;
    int64_t ran = cpu >= 0 ? cpu - b->startCpu : now - b->startNs;

    return ran > 0 ? ran : 0;
}

unsigned WappBurstScan(int64_t now, int64_t budgetNs,
                       void (*end)(wapp_data_t *ctx, const char *name,
                                   int64_t ranNs)) {
    over_t over[CONFIG_WANTED_MAX_WAPPS];
    unsigned n = 0;

    if (lock == NULL)
        return 0;
    PlatformMutexLock(lock);
    for (int i = 0; i < CONFIG_WANTED_MAX_WAPPS; i++) {
        burst_t *b = &table[i];

        if (!b->bound)
            continue;
        /* Only a wait that has already blocked a millisecond exempts the wapp;
         * a tight loop of instant waits cannot dodge scans. */
        if (b->depth > 0 && now - b->waitNs >= YIELD_MIN_NS)
            continue;
        int64_t limit = b->budgetNs != 0 ? b->budgetNs : budgetNs;
        int64_t at = b->depth > 0 ? b->waitNs : now;
        int64_t ran = ranNs(b, at);

        if (ran <= limit)
            continue;
        b->startNs = now;
        b->startCpu = cpuNow(b);
        b->ended++;
        over[n].ctx = b->ctx;
        over[n].ranNs = ran;
        strncpy(over[n].name, b->ctx->wapp != NULL ? b->ctx->wapp->name : "?",
                NAME_LEN - 1);
        over[n].name[NAME_LEN - 1] = '\0';
        n++;
    }
    PlatformMutexUnlock(lock);
    /* Logging and stopping take other locks: never under this one, which
     * every wapp's waits take. */
    for (unsigned k = 0; k < n; k++)
        end(over[k].ctx, over[k].name, over[k].ranNs);
    return n;
}

int64_t WappBurstShortestNs(int64_t budgetNs) {
    int64_t shortest = budgetNs;

    if (lock == NULL)
        return shortest;
    PlatformMutexLock(lock);
    for (int i = 0; i < CONFIG_WANTED_MAX_WAPPS; i++) {
        if (table[i].bound && table[i].budgetNs != 0 &&
            table[i].budgetNs < shortest)
            shortest = table[i].budgetNs;
    }
    PlatformMutexUnlock(lock);
    return shortest;
}

unsigned WappBurstEnded(uint8_t id) {
    if (lock == NULL || id >= CONFIG_WANTED_MAX_WAPPS)
        return 0;
    PlatformMutexLock(lock);
    unsigned ended = table[id].ended;
    PlatformMutexUnlock(lock);
    return ended;
}

/* Ended as a fault, which also breaks a blocked host call. */
static void endRun(wapp_data_t *ctx, const char *name, int64_t ranNs) {
    (void)ctx;
    LOG_ERROR("wapp '%s' ran %ld ms without waiting; ending it", name,
              (long)(ranNs / NS_PER_MS));
    PlatformWappAbort(name);
}

static int64_t scanPeriodMs(int64_t budgetNs) {
    int64_t periodMs =
        WappBurstShortestNs(budgetNs) / NS_PER_MS / WAPP_BURST_SCAN_DIVISOR;

    return periodMs < SCAN_MIN_MS ? SCAN_MIN_MS : periodMs;
}

static void *watchdogMain(void *arg) {
    int64_t budgetNs = (int64_t)CONFIG_WANTED_WAPP_BURST_MS * NS_PER_MS;

    (void)arg;
    while (!isStopping()) {
        /* Re-check the shortest bound budget each slice, so a newly started
         * short-budget wapp is not held behind an older period. */
        int64_t waited = 0;

        for (;;) {
            int64_t periodMs = scanPeriodMs(budgetNs);

            if (isStopping() || waited >= periodMs)
                break;
            int64_t rem = periodMs - waited;
            int64_t step =
                rem < WAPP_BURST_SLICE_MS ? rem : WAPP_BURST_SLICE_MS;

            PlatformClockNanoSleep(PLAT_CLOCKID_MONOTONIC,
                                   (plat_timestamp_t)step * NS_PER_MS, 0);
            waited += step;
        }
        if (!isStopping())
            WappBurstScan(nowNs(), budgetNs, endRun);
    }
    return NULL;
}

int WappBurstWatchdogStart(void) {
    /* One step above the wapp threads. */
    plat_thread_cfg_t cfg = {"exec-wdog", -1, 1, WATCHDOG_STACK};

    if (thread != NULL)
        return 0;
    WappBurstInit();
    PlatformMutexLock(lock);
    stopping = false;
    PlatformMutexUnlock(lock);
    thread = PlatformThreadStart(watchdogMain, NULL, &cfg);
    return thread != NULL ? 0 : -ENOMEM;
}

void WappBurstWatchdogStop(void) {
    if (lock != NULL) {
        PlatformMutexLock(lock);
        stopping = true;
        PlatformMutexUnlock(lock);
    }
    PlatformThreadJoin(thread);
    thread = NULL;
}

#endif
