/* SPDX-License-Identifier: Apache-2.0 */

/* Helper threads on ESP-IDF pthreads, with a core and a priority the driver
 * asks for. The stack stays in internal RAM. */

#include <pthread.h>

#include <esp_pthread.h>
#include <freertos/FreeRTOS.h>

#include <platform.h>
#include <wanted_malloc.h>

struct plat_thread_t {
    pthread_t id;
};

plat_thread_t *PlatformThreadStart(void *(*fn)(void *), void *arg,
                                   const plat_thread_cfg_t *cfg) {
    esp_pthread_cfg_t c = esp_pthread_get_default_config();
    plat_thread_t *t = WantedMalloc(sizeof(*t));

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
    if (pthread_create(&t->id, NULL, fn, arg) != 0) {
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
