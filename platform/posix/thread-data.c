/* SPDX-License-Identifier: Apache-2.0 */

/* One pointer for each thread, in a pthread key where supported, or a small
 * table keyed by pthread_self() on NuttX builds without TLS slots. */

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __NuttX__
#include <nuttx/config.h>
#endif
#ifdef ESP_PLATFORM
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#include <platform.h>
#include <wanted-autoconf.h>

#ifdef ESP_PLATFORM
/* pthread_self() aborts on a task that is not a pthread, such as app_main. */
uintptr_t PlatformThreadSelf(void) {
    return (uintptr_t)xTaskGetCurrentTaskHandle();
}
#else
uintptr_t PlatformThreadSelf(void) { return (uintptr_t)pthread_self(); }
#endif

#if defined(__NuttX__) && (!defined(CONFIG_TLS_NELEM) || CONFIG_TLS_NELEM == 0)

#define THREAD_DATA_SLOTS (CONFIG_WANTED_MAX_WAPPS + 4)

typedef struct {
    pthread_t tid;
    void *data;
    bool used;
} thread_slot_t;

static pthread_mutex_t slotMtx = PTHREAD_MUTEX_INITIALIZER;
static thread_slot_t slots[THREAD_DATA_SLOTS];

void PlatformThreadSetData(void *data) {
    pthread_t self = pthread_self();
    int freeIdx = -1;

    pthread_mutex_lock(&slotMtx);
    for (int i = 0; i < THREAD_DATA_SLOTS; i++) {
        if (slots[i].used && pthread_equal(slots[i].tid, self)) {
            if (data == NULL) {
                slots[i].used = false;
                slots[i].data = NULL;
            } else {
                slots[i].data = data;
            }
            pthread_mutex_unlock(&slotMtx);
            return;
        }
        if (!slots[i].used && freeIdx < 0)
            freeIdx = i;
    }
    if (data != NULL && freeIdx >= 0) {
        slots[freeIdx].tid = self;
        slots[freeIdx].data = data;
        slots[freeIdx].used = true;
    }
    pthread_mutex_unlock(&slotMtx);
}

void *PlatformThreadGetData(void) {
    pthread_t self = pthread_self();
    void *data = NULL;

    pthread_mutex_lock(&slotMtx);
    for (int i = 0; i < THREAD_DATA_SLOTS; i++) {
        if (slots[i].used && pthread_equal(slots[i].tid, self)) {
            data = slots[i].data;
            break;
        }
    }
    pthread_mutex_unlock(&slotMtx);
    return data;
}

#else

static pthread_key_t key;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void makeKey(void) { pthread_key_create(&key, NULL); }

void PlatformThreadSetData(void *data) {
    pthread_once(&once, makeKey);
    pthread_setspecific(key, data);
}

void *PlatformThreadGetData(void) {
    pthread_once(&once, makeKey);
    return pthread_getspecific(key);
}

#endif
