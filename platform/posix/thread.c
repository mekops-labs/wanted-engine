/* SPDX-License-Identifier: Apache-2.0 */

/* pthread-backed helper threads for the POSIX platform targets. */

#include <pthread.h>

#include <platform.h>
#include <wanted_malloc.h>

struct plat_thread_t {
    pthread_t id;
};

plat_thread_t *PlatformThreadStart(void *(*fn)(void *), void *arg,
                                   const plat_thread_cfg_t *cfg) {
    pthread_attr_t attr;
    plat_thread_t *t = WantedMalloc(sizeof(*t));

    if (t == NULL)
        return NULL;
    if (pthread_attr_init(&attr) != 0) {
        WantedFree(t);
        return NULL;
    }
    if (cfg != NULL && cfg->stack != 0)
        pthread_attr_setstacksize(&attr, cfg->stack);
    int rc = pthread_create(&t->id, &attr, fn, arg);
    pthread_attr_destroy(&attr);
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
