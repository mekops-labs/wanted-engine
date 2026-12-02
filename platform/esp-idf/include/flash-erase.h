/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Holds flash reads off for the length of every erase. Call before the first
 * flash write; a second call does nothing. */
void EspFlashEraseHoldInit(void);
