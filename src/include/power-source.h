/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <vfs.h>

typedef enum power_supply_t {
    POWER_SUPPLY_UNKNOWN = 0,
    POWER_SUPPLY_GRID,
    POWER_SUPPLY_BATTERY,
} power_supply_t;

typedef enum power_charge_t {
    POWER_CHARGE_UNKNOWN = 0,
    POWER_CHARGE_NO,
    POWER_CHARGE_YES,
} power_charge_t;

#define POWER_LEVEL_UNKNOWN (-1)

typedef struct power_reading_t {
    power_supply_t supply;
    int levelPct; /* 0 to 100, or POWER_LEVEL_UNKNOWN */
    power_charge_t charging;
} power_reading_t;

/* Fills `out` with the state now; negative when there is none to report. Runs
 * on the reading wapp's thread, and more than one may call it at once. */
typedef int (*power_source_fn_t)(void *ctx, power_reading_t *out);

/* Set the board's own source for /proc/power, in place of its `battery`
 * driver. Call it from board start-up, before any wapp runs. NULL clears it. */
void PowerSourceSet(power_source_fn_t fn, void *ctx);

/* Read the state from the `main` device of a `battery` driver. */
void PowerReadBattery(const vfs_driver_t *drv, power_reading_t *out);
