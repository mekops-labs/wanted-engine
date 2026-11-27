/* SPDX-License-Identifier: Apache-2.0 */

/* One pointer for each thread, kept in a pthread key. */

#include <pthread.h>

#include <platform.h>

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
