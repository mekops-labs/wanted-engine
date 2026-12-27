/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Seeds the generator behind PlatfromGetRandom. Call once, before anything uses
 * the ADC, Wi-Fi or Bluetooth. Returns 0 or a negative errno. */
int EspRandomSeed(void);
