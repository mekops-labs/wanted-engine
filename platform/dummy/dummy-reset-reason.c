/* SPDX-License-Identifier: Apache-2.0 */

/* A settable reset reason, so the suite can drive the paths a board reaches
 * only by crashing. Empty by default, which is a platform that cannot tell. */

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "dummy-fs.h"
#include <platform.h>

static char reason[24];
static char detail[64];

static void set(char *dst, size_t cap, const char *text) {
    snprintf(dst, cap, "%s", text != NULL ? text : "");
}

static size_t get(const char *src, char *buf, size_t len) {
    size_t n = strlen(src);

    if (buf == NULL || len == 0) {
        return 0;
    }
    if (n == 0 || n + 1 > len) {
        buf[0] = '\0';
        return 0;
    }
    memcpy(buf, src, n + 1);
    return n;
}

void DummyResetReasonSet(const char *token) {
    set(reason, sizeof(reason), token);
}

void DummyResetDetailSet(const char *text) {
    set(detail, sizeof(detail), text);
}

size_t PlatformResetReason(char *buf, size_t len) {
    return get(reason, buf, len);
}

size_t PlatformResetDetail(char *buf, size_t len) {
    return get(detail, buf, len);
}
