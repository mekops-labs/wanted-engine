/* SPDX-License-Identifier: Apache-2.0 */

/* Flash reads from the other core keep an auto-suspended erase from finishing.
 * While a sector erases, the other core waits in a loop and this core's
 * scheduler is held; only interrupts with handlers in flash still read it. */

#include <stdbool.h>
#include <stdint.h>

#include "esp_flash.h"
#include "esp_private/esp_ipc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "spi_flash_chip_driver.h"

#include <flash-erase.h>

#if CONFIG_SPI_FLASH_AUTO_SUSPEND && !CONFIG_FREERTOS_UNICORE &&               \
    !CONFIG_FREERTOS_SMP
#define ERASE_HOLD 1
#endif

#ifdef ERASE_HOLD

static spi_flash_chip_t g_drv;
static const spi_flash_chip_t *g_orig;
/* The OS functions the app runs with; a panic swaps in others. */
static const esp_flash_os_functions_t *g_appOs;
/* An erase runs unheld when the other core is not parked within this. */
#define HOLD_WAIT_US 10000

static volatile bool g_hold;
/* Each hold's number, so a park request that arrives late is ignored. */
static volatile uint32_t g_gen;
static volatile uint32_t g_parkedGen;

/* Runs on the other core as an IPC call. */
static void parkOtherCore(void *arg) {
    uint32_t gen = (uint32_t)(uintptr_t)arg;

    vTaskSuspendAll();
    if (g_hold && g_gen == gen) {
        g_parkedGen = gen;
        while (g_hold && g_gen == gen) {
        }
        g_parkedGen = 0;
    }
    xTaskResumeAll();
}

static void holdEnd(void) {
    g_hold = false;
    while (g_parkedGen != 0) {
    }
    xTaskResumeAll();
}

static bool holdBegin(esp_flash_t *chip) {
    if (chip->os_func != g_appOs || xPortInIsrContext() ||
        xTaskGetSchedulerState() != taskSCHEDULER_RUNNING)
        return false;
    uint32_t gen = g_gen + 1 == 0 ? 1 : g_gen + 1;
    int64_t deadline = esp_timer_get_time() + HOLD_WAIT_US;
    g_gen = gen;
    g_hold = true;
    for (;;) {
        vTaskSuspendAll();
        uint32_t other = xPortGetCoreID() == 0 ? 1 : 0;
        esp_err_t err = esp_ipc_call_nonblocking(other, parkOtherCore,
                                                 (void *)(uintptr_t)gen);
        if (err == ESP_OK)
            break;
        if (err != ESP_FAIL || esp_timer_get_time() > deadline) {
            holdEnd();
            return false;
        }
        xTaskResumeAll();
    }
    while (g_parkedGen != gen) {
        if (esp_timer_get_time() > deadline) {
            holdEnd();
            return false;
        }
    }
    return true;
}

static esp_err_t eraseSector(esp_flash_t *chip, uint32_t addr) {
    bool held = holdBegin(chip);
    esp_err_t err = g_orig->erase_sector(chip, addr);
    if (held)
        holdEnd();
    return err;
}

void EspFlashEraseHoldInit(void) {
    esp_flash_t *chip = esp_flash_default_chip;

    if (chip == NULL || chip->chip_drv == NULL || chip->os_func == NULL ||
        chip->chip_drv == &g_drv)
        return;
    g_orig = chip->chip_drv;
    g_appOs = chip->os_func;
    g_drv = *g_orig;
    if (g_orig->erase_sector == NULL)
        return;
    g_drv.erase_sector = eraseSector;
    /* No block erases: a range erases sector by sector, yielding between. */
    g_drv.block_erase_size = 0;
    chip->chip_drv = &g_drv;
}

#else

void EspFlashEraseHoldInit(void) {}

#endif
