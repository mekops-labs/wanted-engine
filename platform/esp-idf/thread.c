/* SPDX-License-Identifier: Apache-2.0 */

/* Helper threads on ESP-IDF pthreads, with a core and a priority the driver
 * asks for. The stack stays in internal RAM. The caller's pthread config is
 * put back, so its later threads do not inherit this one's. */

#include <pthread.h>
#include <stdbool.h>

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

/* FreeRTOS adds to a task's run time only when it is switched out, so a task
 * that never yields would read frozen: a thread here has no CPU clock. */
void PlatformThreadCpuClock(plat_cpu_clock_t *out) {
    if (out != NULL)
        out->valid = false;
}

int64_t PlatformThreadCpuNs(const plat_cpu_clock_t *c) {
    (void)c;
    return -1;
}
