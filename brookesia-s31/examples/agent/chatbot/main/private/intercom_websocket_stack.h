#pragma once

#include <string.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

#define VOCAT_INTERCOM_WEBSOCKET_TASK "vocat_call_ws"

extern TaskHandle_t vocat_intercom_websocket_task;

static inline BaseType_t vocat_websocket_task_create(TaskFunction_t entry, const char *name,
        configSTACK_DEPTH_TYPE depth, void *arg, UBaseType_t priority, TaskHandle_t *task,
        BaseType_t core)
{
    if (!name || strcmp(name, VOCAT_INTERCOM_WEBSOCKET_TASK) != 0) {
        return xTaskCreatePinnedToCore(entry, name, depth, arg, priority, task, core);
    }
    BaseType_t result = xTaskCreatePinnedToCoreWithCaps(entry, name, depth, arg, priority, task,
                                                       core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (result == pdPASS) vocat_intercom_websocket_task = *task;
    return result;
}

static inline void vocat_websocket_task_delete(TaskHandle_t task)
{
    // The owner joins this task after the client's STOPPED bit, avoiding an internal cleanup task.
    if (!task && strcmp(pcTaskGetName(NULL), VOCAT_INTERCOM_WEBSOCKET_TASK) == 0) {
        vTaskSuspend(NULL);
    }
    vTaskDelete(task);
}

#define xTaskCreatePinnedToCore vocat_websocket_task_create
#define vTaskDelete vocat_websocket_task_delete
