#pragma once

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define VOCAT_INTERCOM_WEBSOCKET_TASK "vocat_call_ws"

BaseType_t vocat_start_intercom_websocket(TaskFunction_t entry, configSTACK_DEPTH_TYPE depth,
        void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core);
BaseType_t vocat_is_intercom_websocket_task(void);

static inline BaseType_t vocat_websocket_task_create(TaskFunction_t entry, const char *name,
        configSTACK_DEPTH_TYPE depth, void *arg, UBaseType_t priority, TaskHandle_t *task,
        BaseType_t core)
{
    if (!name || strcmp(name, VOCAT_INTERCOM_WEBSOCKET_TASK) != 0) {
        return xTaskCreatePinnedToCore(entry, name, depth, arg, priority, task, core);
    }
    return vocat_start_intercom_websocket(entry, depth, arg, priority, task, core);
}

static inline void vocat_websocket_task_delete(TaskHandle_t task)
{
    // The component's task entry returns to the reusable worker after STOPPED.
    if (!task && vocat_is_intercom_websocket_task()) return;
    vTaskDelete(task);
}

#define xTaskCreatePinnedToCore vocat_websocket_task_create
#define vTaskDelete vocat_websocket_task_delete
