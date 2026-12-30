/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <wanted-api.h>
#include <wanted-autoconf.h>

/* How long a wapp runs between blocking waits, and the thread that ends a run
 * over CONFIG_WANTED_WAPP_BURST_MS. The supervisor is not watched. */

#ifdef CONFIG_WANTED_EXEC_WATCHDOG

/* The range of a launch config's burstMs: 0 for the default, or from the
 * minimum to the ceiling, which is never below the default budget. */
#define WAPP_BURST_MIN_MS 100
#define WAPP_BURST_CEILING_MS                                                  \
    (CONFIG_WANTED_WAPP_BURST_MAX_MS > CONFIG_WANTED_WAPP_BURST_MS             \
         ? CONFIG_WANTED_WAPP_BURST_MAX_MS                                     \
         : CONFIG_WANTED_WAPP_BURST_MS)

/* The watchdog scans every quarter of the shortest budget, sleeping in slices
 * of at most WAPP_BURST_SLICE_MS, so it ends a run at most this long after
 * its budget. */
#define WAPP_BURST_SCAN_DIVISOR 4
#define WAPP_BURST_SLICE_MS 50
#define WAPP_BURST_END_LATENCY_MS                                              \
    (CONFIG_WANTED_WAPP_BURST_MS / WAPP_BURST_SCAN_DIVISOR +                   \
     WAPP_BURST_SLICE_MS)

/* Create the table lock. Call once, before any wapp runs. */
void WappBurstInit(void);

/* On the wapp's own thread: start watching it, and stop. The supervisor is
 * bound as `supervisor` and is left alone. */
void WappBurstBind(wapp_data_t *ctx, bool supervisor);
void WappBurstUnbind(const wapp_data_t *ctx);

/* Around a blocking call on a wapp thread; other threads are ignored. */
void WappBurstWaitBegin(void);
void WappBurstWaitEnd(void);

/* At a system call: the supervisor's thread waits for a tick when it has run
 * for CONFIG_WANTED_SUPERVISOR_RUN_MS without a wait. True when it did. */
bool WappBurstPause(void);

/* Call `end`, outside the lock, for each watched wapp over its budget (its
 * burstMs, else `budgetNs`) since its last wait; a run is CPU time where the
 * thread has a CPU clock. Returns how many. */
unsigned WappBurstScan(int64_t nowNs, int64_t budgetNs,
                       void (*end)(wapp_data_t *ctx, const char *name,
                                   int64_t ranNs));

/* The shortest budget of a watched wapp, or `budgetNs` when none is shorter. */
int64_t WappBurstShortestNs(int64_t budgetNs);

/* The clock the accounting reads, nanoseconds; a test clock also stands in for
 * the threads' CPU clocks. NULL restores the monotonic and CPU clocks. */
void WappBurstSetClock(int64_t (*clock)(void));

/* How many runs the watchdog has ended for slot `id`. */
unsigned WappBurstEnded(uint8_t id);

/* Start and stop the watchdog thread. Start returns 0 or a negative errno. */
int WappBurstWatchdogStart(void);
void WappBurstWatchdogStop(void);

#else

static inline void WappBurstInit(void) {}
static inline void WappBurstBind(wapp_data_t *ctx, bool supervisor) {
    (void)ctx;
    (void)supervisor;
}
static inline void WappBurstUnbind(const wapp_data_t *ctx) { (void)ctx; }
static inline void WappBurstWaitBegin(void) {}
static inline void WappBurstWaitEnd(void) {}
static inline bool WappBurstPause(void) { return false; }
static inline int WappBurstWatchdogStart(void) { return 0; }
static inline void WappBurstWatchdogStop(void) {}

#endif
