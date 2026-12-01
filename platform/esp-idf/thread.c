/* SPDX-License-Identifier: Apache-2.0 */

/* Helper threads on ESP-IDF pthreads, with a core and a priority the driver
 * asks for. The stack stays in internal RAM. The caller's pthread config is
 * put back, so its later threads do not inherit this one's. */

#include <pthread.h>
#include <stdbool.h>
#include <string.h>

#include <esp_pthread.h>
#include <freertos/FreeRTOS.h>

#include <platform.h>
#include <wanted_malloc.h>

struct plat_thread_t {
    pthread_t id;
};

/* esp_pthread_get_default_config already holds the wapp base priority. */
void PlatformThreadCaptureBase(void) {}

plat_thread_t *PlatformThreadStart(void *(*fn)(void *), void *arg,
                                   const plat_thread_cfg_t *cfg) {
    esp_pthread_cfg_t c = esp_pthread_get_default_config();
    esp_pthread_cfg_t prev;
    bool hadPrev = esp_pthread_get_cfg(&prev) == ESP_OK;
    plat_thread_t *t = WantedMalloc(sizeof(*t));
    int rc;

    if (t == NULL)
        return NULL;
    if (cfg != NULL) {
        c.thread_name = cfg->name;
        c.pin_to_core = cfg->core >= 0 ? cfg->core : tskNO_AFFINITY;
        if (cfg->stack != 0)
            c.stack_size = cfg->stack;
        if (cfg->priority > 0)
            c.prio += (size_t)cfg->priority;
    }
    esp_pthread_set_cfg(&c);
    rc = pthread_create(&t->id, NULL, fn, arg);
    if (!hadPrev)
        prev = esp_pthread_get_default_config();
    esp_pthread_set_cfg(&prev);
    if (rc != 0) {
        WantedFree(t);
        return NULL;
    }
    return t;
}

void PlatformThreadJoin(plat_thread_t *t) {
    if (t == NULL)
        return;
    pthread_join(t->id, NULL);
    WantedFree(t);
}

#if CONFIG_WANTED_ESP_CPU_STATS
#if !CONFIG_FREERTOS_USE_TRACE_FACILITY ||                                     \
    !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS ||                                \
    !CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
#error CONFIG_WANTED_ESP_CPU_STATS needs the ESP timer as the run-time clock
#endif

#include <esp_timer.h>
#include <freertos/task.h>

#include <cpu-sample.h>

/* FreeRTOS adds to a task's run time only when it is switched out, so the
 * clock is sampled: see PlatformCpuSample. */
static int64_t wallNowNs(void) { return esp_timer_get_time() * 1000LL; }

static int64_t sampleTask(plat_cpu_clock_t *c) {
    TaskStatus_t st;

    vTaskGetInfo((TaskHandle_t)c->id, &st, pdFALSE, eInvalid);
    return PlatformCpuSample(c, wallNowNs(), (uint32_t)st.ulRunTimeCounter,
                             st.eCurrentState == eRunning);
}

void PlatformThreadCpuClock(plat_cpu_clock_t *out) {
    TaskStatus_t st;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    out->id = (uintptr_t)xTaskGetCurrentTaskHandle();
    vTaskGetInfo((TaskHandle_t)out->id, &st, pdFALSE, eInvalid);
    out->counter = (uint32_t)st.ulRunTimeCounter;
    out->wallNs = wallNowNs();
    out->running = true;
    out->valid = true;
}

int64_t PlatformThreadCpuNs(plat_cpu_clock_t *c) {
    return c != NULL && c->valid ? sampleTask(c) : -1;
}

#else

void PlatformThreadCpuClock(plat_cpu_clock_t *out) {
    if (out != NULL)
        memset(out, 0, sizeof(*out));
}

int64_t PlatformThreadCpuNs(plat_cpu_clock_t *c) {
    (void)c;
    return -1;
}

#endif
