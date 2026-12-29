#pragma once
// Forced include ONLY for esp_cam_ctlr_dvp_cam.c on the VoCat S31.
// The DVP driver returns its private aligned frame on STREAMOFF, then needs
// the same allocation immediately on STREAMON. Retain that exact block for
// the same owner task across a recovery so TLS cannot fragment it in between.
// Never cache a normal stop, the control object, or any application buffer.
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static TaskHandle_t vocat_dvp_recovery_owner;
static void *vocat_dvp_backup;
static void *vocat_dvp_held;
static size_t vocat_dvp_bytes;
static uint32_t vocat_dvp_caps;

void vocat_dvp_begin_recovery(void)
{
    vocat_dvp_recovery_owner = xTaskGetCurrentTaskHandle();
}

void vocat_dvp_end_recovery(void)
{
    vocat_dvp_recovery_owner = NULL;
    void *held = vocat_dvp_held;
    vocat_dvp_held = NULL;
    if (held) heap_caps_free(held);
}

static inline void *vocat_dvp_alloc(size_t alignment, size_t bytes, uint32_t caps)
{
    void *p = NULL;
    if (vocat_dvp_held && vocat_dvp_recovery_owner == xTaskGetCurrentTaskHandle() &&
        bytes == vocat_dvp_bytes && caps == vocat_dvp_caps &&
        alignment && ((uintptr_t)vocat_dvp_held % alignment) == 0) {
        p = vocat_dvp_held;
        vocat_dvp_held = NULL;
    } else {
        p = heap_caps_aligned_alloc(alignment, bytes, caps);
    }
    if (p) {
        vocat_dvp_backup = p;
        vocat_dvp_bytes = bytes;
        vocat_dvp_caps = caps;
    }
    return p;
}

static inline void vocat_dvp_release(void *ptr)
{
    if (ptr && ptr == vocat_dvp_backup) {
        vocat_dvp_backup = NULL;
        if (vocat_dvp_recovery_owner && vocat_dvp_recovery_owner == xTaskGetCurrentTaskHandle() &&
            !vocat_dvp_held) {
            vocat_dvp_held = ptr;
            return;
        }
    }
    heap_caps_free(ptr);
}

#define heap_caps_aligned_alloc vocat_dvp_alloc
#define heap_caps_free vocat_dvp_release
