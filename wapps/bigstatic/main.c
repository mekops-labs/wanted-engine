/* SPDX-License-Identifier: Apache-2.0 */

/* bigstatic — declares four initial linear-memory pages of static data and
 * never grows its memory, so the runtime may shrink it at load. The page cap
 * must still count the four pages. It logs "bigstatic-loaded" when it runs. */

#include <string.h>
#include <unistd.h>

static char big[160 * 1024];

int main(void) {
    for (size_t i = 0; i < sizeof(big); i += 4096)
        big[i] = (char)i;
    static const char m[] = "bigstatic-loaded\n";
    if (big[4096] == 0)
        write(STDOUT_FILENO, m, strlen(m)); /* -> log console */
    return 0;
}
