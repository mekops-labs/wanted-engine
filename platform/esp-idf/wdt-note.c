/* SPDX-License-Identifier: Apache-2.0 */

/* The task on each core when the task watchdog fired, in memory that a reset
 * keeps, for the log of the next boot. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <esp_attr.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <platform.h>
#include <sdkconfig.h>

#ifdef CONFIG_WANTED_ESP_WDT_NOTE

#include <esp_task_wdt.h>

#define NOTE_MAGIC 0x57444e31U
#define US_PER_S 1000000

static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t uptimeS;
    char task[CONFIG_FREERTOS_NUMBER_OF_CORES][configMAX_TASK_NAME_LEN];
} note;

/* ESP-IDF calls this from the watchdog interrupt, before the panic. */
void esp_task_wdt_isr_user_handler(void) {
    for (int core = 0; core < CONFIG_FREERTOS_NUMBER_OF_CORES; core++) {
        const char *name =
            pcTaskGetName(xTaskGetCurrentTaskHandleForCore(core));

        strncpy(note.task[core], name, configMAX_TASK_NAME_LEN - 1);
        note.task[core][configMAX_TASK_NAME_LEN - 1] = '\0';
    }
    note.uptimeS = (uint32_t)(esp_timer_get_time() / US_PER_S);
    note.magic = NOTE_MAGIC;
}

size_t PlatformResetDetail(char *buf, size_t len) {
    size_t used = 0;

    if (buf == NULL || len == 0)
        return 0;
    buf[0] = '\0';
    if (esp_reset_reason() != ESP_RST_TASK_WDT || note.magic != NOTE_MAGIC)
        return 0;
    note.magic = 0;
    int n = snprintf(buf, len, "the watchdog fired after %lu s",
                     (unsigned long)note.uptimeS);

    for (int core = 0; n > 0 && core < CONFIG_FREERTOS_NUMBER_OF_CORES;
         core++) {
        used += (size_t)n;
        if (used >= len)
            return len - 1;
        n = snprintf(buf + used, len - used, ", core %d ran %s", core,
                     note.task[core]);
    }
    used += n > 0 ? (size_t)n : 0;
    return used < len ? used : len - 1;
}

#else

size_t PlatformResetDetail(char *buf, size_t len) {
    if (buf != NULL && len > 0)
        buf[0] = '\0';
    return 0;
}

#endif
