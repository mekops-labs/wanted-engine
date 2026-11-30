/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <platform.h>

#define CPU_SAMPLE_COUNTER_NS 1000LL

/* An ended slice is charged less what its still-counter intervals already
 * charged; a still counter charges the interval only when the thread was on a
 * core at both samples. `counter` is in microseconds and wraps at 32 bits. */
static inline int64_t PlatformCpuSample(plat_cpu_clock_t *c, int64_t wallNs,
                                        uint32_t counter, bool running) {
    int64_t wall = wallNs - c->wallNs;
    int64_t ended =
        (int64_t)(uint32_t)(counter - c->counter) * CPU_SAMPLE_COUNTER_NS;

    if (ended > 0) {
        if (ended > c->pendingNs)
            c->cpuNs += ended - c->pendingNs;
        c->pendingNs = 0;
    } else if (running && c->running && wall > 0) {
        c->cpuNs += wall;
        c->pendingNs += wall;
    }
    c->wallNs = wallNs;
    c->counter = counter;
    c->running = running;
    return c->cpuNs;
}
