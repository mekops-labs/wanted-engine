/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Splits the text after `connect` into an SSID and a passphrase, in place.
 * The SSID is a bare word or quoted text with `\"` and `\\` as escapes.
 * Returns -EINVAL for an empty SSID or a malformed quoted one. */
static inline int WifiCtlSplitConnect(char *args, char **ssid, char **pass) {
    char *p = args;
    while (*p == ' ')
        p++;
    if (*p == '\0')
        return -EINVAL;

    if (*p != '"') {
        *ssid = p;
        while (*p != '\0' && *p != ' ')
            p++;
        if (*p == ' ')
            *p++ = '\0';
        *pass = p;
        return 0;
    }

    char *out = ++p;
    *ssid = out;
    for (;; p++) {
        if (*p == '\0')
            return -EINVAL;
        if (*p == '"')
            break;
        if (*p == '\\') {
            p++;
            if (*p != '"' && *p != '\\')
                return -EINVAL;
        }
        *out++ = *p;
    }
    if (out == *ssid)
        return -EINVAL;
    p++;
    if (*p != '\0' && *p != ' ')
        return -EINVAL;
    *out = '\0';
    *pass = (*p == ' ') ? p + 1 : p;
    return 0;
}

#define WIFI_CTL_SECURITY_OPEN "open"
#define WIFI_CTL_SECURITY_SECURED "secured"

/* Renders one scan line: "<ssid> <bssid> <rssi>", plus " <security>" when
 * `security` is not NULL, and a newline. Returns snprintf's result. */
static inline int WifiCtlFormatNetwork(char *out, size_t len, const char *ssid,
                                       const uint8_t bssid[6], int rssi,
                                       const char *security) {
    return snprintf(out, len, "%s %02x:%02x:%02x:%02x:%02x:%02x %d%s%s\n", ssid,
                    bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5],
                    rssi, security != NULL ? " " : "",
                    security != NULL ? security : "");
}

/* Copies `networks` text from `*off` into `out` as `scan` text: each line
 * without its last field, the security word. Advances `*off` over the
 * `networks` text and returns the bytes written, 0 at its end. */
static inline size_t WifiCtlScanFromNetworks(const char *nets, size_t len,
                                             size_t *off, char *out,
                                             size_t cap) {
    size_t w = 0;
    size_t p = *off;
    while (w < cap && p < len) {
        if (nets[p] == ' ') {
            const char *nl = (const char *)memchr(nets + p, '\n', len - p);
            size_t end = nl != NULL ? (size_t)(nl - nets) : len;
            if (memchr(nets + p + 1, ' ', end - p - 1) == NULL) {
                p = end; /* the space before the security word */
                continue;
            }
        }
        out[w++] = nets[p++];
    }
    *off = p;
    return w;
}
