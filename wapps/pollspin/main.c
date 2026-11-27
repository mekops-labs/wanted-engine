/* SPDX-License-Identifier: Apache-2.0 */

/* pollspin — polls with a zero timeout in a loop. Each call returns at once,
 * so the wapp never leaves the CPU and the execution watchdog must end it. */

#include <poll.h>

int main(void) {
    for (;;) {
        poll(0, 0, 0);
    }
    return 0;
}
