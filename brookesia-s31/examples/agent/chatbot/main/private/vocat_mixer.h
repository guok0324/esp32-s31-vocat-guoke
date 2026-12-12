#pragma once

#include "audio_render_mem.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

// Only two mixer inputs and one output use this function. The renderer
// releases them through esp_gmf_oal_free(), which delegates to free().
static inline void *vocat_mixer_alloc(size_t bytes, uint8_t alignment)
{
    const size_t align = alignment < 64 ? 64 : alignment;
    void *buffer = heap_caps_aligned_alloc(align, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buffer) {
        ESP_LOGW("VoCatMixer", "SRAM unavailable for %u bytes, using GMF buffer", (unsigned)bytes);
        return esp_gmf_oal_malloc_align(alignment, bytes);
    }
    ESP_LOGI("VoCatMixer", "PCM scratch: %u bytes in SRAM", (unsigned)bytes);
    return buffer;
}
