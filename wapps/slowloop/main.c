/* SPDX-License-Identifier: Apache-2.0 */

/* slowloop — works for a second, waits briefly, and repeats, so its total run
 * is longer than the execution watchdog's budget while every run between waits
 * is shorter. The watchdog must leave it alone. */

#include <time.h>
#include <unistd.h>

#define ROUNDS 4
#define SPIN_NS 1000000000LL
#define NS_PER_S 1000000000LL
#define WAIT_US 100000

static long long nowNs(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * NS_PER_S + ts.tv_nsec;
}

int main(void) {
    for (int i = 0; i < ROUNDS; i++) {
        long long end = nowNs() + SPIN_NS;

        while (nowNs() < end) {
        }
        usleep(WAIT_US);
    }
    return 0;
}
