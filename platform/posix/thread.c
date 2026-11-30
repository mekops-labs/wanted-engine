/* SPDX-License-Identifier: Apache-2.0 */

/* pthread-backed helper threads for the POSIX platform targets. */

#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <platform.h>
#include <wanted_malloc.h>

struct plat_thread_t {
    pthread_t id;
};

/* Init thread's priority, so helper threads step from the wapp base even when
 * started from the supervisor. -1 until captured. */
static int basePriority = -1;

void PlatformThreadCaptureBase(void) {
    struct sched_param sp;
    int policy;

    if (basePriority < 0 &&
        pthread_getschedparam(pthread_self(), &policy, &sp) == 0)
        basePriority = sp.sched_priority;
}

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
    if (cfg != NULL && cfg->stack != 0) {
        size_t ss = cfg->stack;
#ifdef PTHREAD_STACK_MIN
        if (ss < (size_t)PTHREAD_STACK_MIN)
            ss = (size_t)PTHREAD_STACK_MIN;
#endif
        pthread_attr_setstacksize(&attr, ss);
    }
    if (cfg != NULL && cfg->priority > 0) {
        /* Round-robin, the steps above the wapp base, as wapp workers run. */
        struct sched_param sp;
        int policy;
        int lo = sched_get_priority_min(SCHED_RR);
        int hi = sched_get_priority_max(SCHED_RR);
        int base = basePriority;

        if (base < 0 &&
            pthread_getschedparam(pthread_self(), &policy, &sp) == 0)
            base = sp.sched_priority;
        if (base >= 0) {
            sp.sched_priority = base + cfg->priority;
            if (lo > 0 && sp.sched_priority < lo)
                sp.sched_priority = lo;
            if (hi > 0 && sp.sched_priority > hi)
                sp.sched_priority = hi;
            pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
            pthread_attr_setschedpolicy(&attr, SCHED_RR);
            pthread_attr_setschedparam(&attr, &sp);
        }
    }
    int rc = pthread_create(&t->id, &attr, fn, arg);
    if (rc != 0 && cfg != NULL && cfg->priority > 0) {
        /* No privilege for real-time scheduling: inherit the caller's. */
        pthread_attr_setinheritsched(&attr, PTHREAD_INHERIT_SCHED);
        rc = pthread_create(&t->id, &attr, fn, arg);
    }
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

/* Linux reads a running thread's CPU clock live. NuttX adds to it only when the
 * thread is switched out, so a thread that never yields would read frozen. */
#if defined(__linux__) && defined(_POSIX_THREAD_CPUTIME) &&                    \
    _POSIX_THREAD_CPUTIME >= 0
#define CPU_CLOCK 1
#endif

void PlatformThreadCpuClock(plat_cpu_clock_t *out) {
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
#ifdef CPU_CLOCK
    clockid_t id;

    if (pthread_getcpuclockid(pthread_self(), &id) == 0) {
        out->id = (uintptr_t)id;
        out->valid = true;
    }
#endif
}

int64_t PlatformThreadCpuNs(plat_cpu_clock_t *c) {
#ifdef CPU_CLOCK
    struct timespec ts;

    if (c != NULL && c->valid && clock_gettime((clockid_t)c->id, &ts) == 0)
        return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#else
    (void)c;
#endif
    return -1;
}
