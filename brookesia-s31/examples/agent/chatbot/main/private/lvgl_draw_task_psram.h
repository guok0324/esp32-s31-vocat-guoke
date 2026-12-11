#pragma once

#include <string.h>
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

/* Place LVGL software draw worker stack in PSRAM (zero Flash/NVS access).
   Keep the SW draw worker strictly on Core 1 (prio 9) alongside LVGL so Core 0
   Wi-Fi/BT/Audio/SD/Flash init never stalls strip completion and cross-core
   draw_task races are eliminated. */
static inline BaseType_t vocat_lvgl_draw_task_create(
    TaskFunction_t entry, const char *name, configSTACK_DEPTH_TYPE depth,
    void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    BaseType_t target_core = core;
    UBaseType_t target_prio = priority;
#if CONFIG_IDF_TARGET_ESP32S31
    if (name != NULL && strcmp(name, "swdraw") == 0) {
        target_core = 1;
        target_prio = tskIDLE_PRIORITY + 9;
    }
#endif
    BaseType_t ret = xTaskCreatePinnedToCoreWithCaps(
        entry, name, depth, arg, target_prio, task, target_core,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ret != pdPASS) {
        ret = xTaskCreatePinnedToCore(entry, name, depth, arg, target_prio, task, target_core);
    }
    return ret;
}

static inline BaseType_t vocat_lvgl_draw_task_create_unpinned(
    TaskFunction_t entry, const char *name, configSTACK_DEPTH_TYPE depth,
    void *arg, UBaseType_t priority, TaskHandle_t *task)
{
    return vocat_lvgl_draw_task_create(entry, name, depth, arg, priority, task, tskNO_AFFINITY);
}

static inline void vocat_lvgl_draw_task_delete(TaskHandle_t task)
{
    if (task != NULL) {
        uint8_t *stack = xTaskGetStackStart(task);
        if (stack != NULL && !esp_ptr_internal(stack)) {
            vTaskDeleteWithCaps(task);
            return;
        }
    }
    vTaskDelete(task);
}

#define xTaskCreatePinnedToCore vocat_lvgl_draw_task_create
#define xTaskCreate vocat_lvgl_draw_task_create_unpinned
#define vTaskDelete vocat_lvgl_draw_task_delete
