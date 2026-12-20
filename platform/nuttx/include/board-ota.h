/* SPDX-License-Identifier: Apache-2.0 */

#ifndef BOARD_OTA_H
#define BOARD_OTA_H

#include <stddef.h>

/* Boot a committed image's slot by a reset that names it, which the loader
 * needs to arm a revert. Returns only when nothing is staged, leaving the
 * caller to reset as it would have. */
void BoardOtaBootPending(void);

/* Lowercase hex SHA-256 the seal wrote into the running image; `bufLen` holds
 * FIRMWARE_DIGEST_HEX_LEN + 1. Returns the length written, 0 with no digest,
 * as PlatformFirmwareDigest does. */
int BoardImageDigestRunning(char *buf, size_t bufLen);

#endif /* BOARD_OTA_H */
