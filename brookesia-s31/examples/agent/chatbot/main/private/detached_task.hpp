#pragma once

#include <mutex>
#include <new>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace watch_tasks {

// IDF allocates a temporary internal-stack task for vTaskDeleteWithCaps(nullptr)
// and aborts if that allocation fails. Reserve one shared worker before starting
// any detached job. A failed start leaves the argument with its caller.
inline BaseType_t start_detached(TaskFunction_t fn, const char *name, configSTACK_DEPTH_TYPE stack,
                                void *arg, UBaseType_t priority, BaseType_t core)
{
    constexpr auto caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    static std::mutex init_lock;
    static QueueHandle_t completed = nullptr;
    {
        std::lock_guard lock(init_lock);
        if (!completed) {
            auto queue = xQueueCreate(8, sizeof(TaskHandle_t));
            if (!queue) return pdFAIL;
            auto reap = [](void *arg) {
                auto queue = static_cast<QueueHandle_t>(arg);
                for (;;) {
                    TaskHandle_t task = nullptr;
                    if (xQueueReceive(queue, &task, portMAX_DELAY) != pdTRUE) continue;
                    while (eTaskGetState(task) != eSuspended) vTaskDelay(1);
                    vTaskDeleteWithCaps(task);
                }
            };
            if (xTaskCreatePinnedToCoreWithCaps(reap, "task_reap", 3072, queue, 4, nullptr, 0, caps) != pdPASS) {
                vQueueDelete(queue);
                return pdFAIL;
            }
            completed = queue;
        }
    }
    struct Job { TaskFunction_t fn; void *arg; };
    auto *job = new (std::nothrow) Job{fn, arg};
    if (!job) return pdFAIL;
    auto run = [](void *opaque) {
        auto *ptr = static_cast<Job *>(opaque);
        const Job job = *ptr;
        delete ptr;
        job.fn(job.arg);
        auto task = xTaskGetCurrentTaskHandle();
        // Queue backpressure only delays a finished worker, never the UI.
        while (xQueueSend(completed, &task, portMAX_DELAY) != pdTRUE) {}
        vTaskSuspend(nullptr);
    };
    const auto result = xTaskCreatePinnedToCoreWithCaps(run, name, stack, job, priority, nullptr, core, caps);
    if (result != pdPASS) delete job;
    return result;
}

} // namespace watch_tasks
