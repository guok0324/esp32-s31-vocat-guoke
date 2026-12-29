#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "audio_render_mem.h"
#include "esp_gmf_ringbuffer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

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

static inline void vocat_mixer_apply_ramp(uint8_t *buf, uint32_t valid_bytes,
                                          int bits_per_sample, int channels, bool fade_in)
{
    if (!buf || valid_bytes == 0 || channels <= 0) {
        return;
    }
    const uint32_t sample_bytes = (uint32_t)(bits_per_sample / 8);
    const uint32_t frame_bytes = sample_bytes * (uint32_t)channels;
    if (frame_bytes == 0 || valid_bytes < frame_bytes) {
        return;
    }
    const uint32_t total_frames = valid_bytes / frame_bytes;
    const uint32_t ramp_frames = total_frames < 64u ? total_frames : 64u;
    if (ramp_frames == 0) {
        return;
    }
    const uint32_t start_frame = fade_in ? 0u : (total_frames - ramp_frames);
    if (bits_per_sample == 32) {
        int32_t *samples = (int32_t *)buf;
        for (uint32_t f = 0; f < ramp_frames; ++f) {
            const uint32_t num = fade_in ? f : (ramp_frames - 1u - f);
            const uint32_t base = (start_frame + f) * (uint32_t)channels;
            for (int c = 0; c < channels; ++c) {
                samples[base + (uint32_t)c] = (int32_t)(((int64_t)samples[base + (uint32_t)c] * (int64_t)num) /
                                                        (int64_t)ramp_frames);
            }
        }
    } else if (bits_per_sample == 16) {
        int16_t *samples = (int16_t *)buf;
        for (uint32_t f = 0; f < ramp_frames; ++f) {
            const uint32_t num = fade_in ? f : (ramp_frames - 1u - f);
            const uint32_t base = (start_frame + f) * (uint32_t)channels;
            for (int c = 0; c < channels; ++c) {
                samples[base + (uint32_t)c] = (int16_t)(((int32_t)samples[base + (uint32_t)c] * (int32_t)num) /
                                                        (int32_t)ramp_frames);
            }
        }
    }
}

// Atomic frame-aligned ringbuffer write: waits until an entire stereo PCM chunk
// fits so esp_gmf_rb_release_write never times out mid-frame and drops tail bytes
// (which would shift 32-bit PCM alignment and produce sudden harsh static noise).
static inline int vocat_mixer_write_rb(esp_gmf_rb_handle_t rb, atomic_ushort *state,
                                       const bool *running, uint8_t *data, uint32_t size,
                                       uint32_t block_size, uint32_t frame_bytes)
{
    if (!rb || !data || size == 0) {
        return 0;
    }
    if (frame_bytes > 1) {
        size -= size % frame_bytes;
        if (size == 0) {
            return 0;
        }
    }
    uint32_t chunk_cap = block_size;
    if (frame_bytes > 1) {
        chunk_cap -= chunk_cap % frame_bytes;
    }
    if (chunk_cap == 0) {
        chunk_cap = size;
    }
    uint32_t offset = 0;
    while (offset < size) {
        uint32_t chunk = size - offset;
        if (chunk > chunk_cap) {
            chunk = chunk_cap;
        }
        uint32_t avail = 0;
        uint32_t waited_ms = 0;
        while (true) {
            if (running && !(*running)) {
                return 0;
            }
            if (state) {
                const unsigned short st = atomic_load(state);
                /* Exit promptly if not RUNNING (bit 0), EXITING (bit 2), or PAUSE (bit 4). */
                if (!(st & (1u << 0)) || (st & (1u << 2)) || (st & (1u << 4))) {
                    return 0;
                }
            }
            esp_gmf_rb_bytes_available(rb, &avail);
            if (avail >= chunk) {
                break;
            }
            if (waited_ms >= 200) {
                ESP_LOGW("VoCatMixer", "Ringbuffer full timeout (avail=%lu < chunk=%lu)",
                         (unsigned long)avail, (unsigned long)chunk);
                return 0;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            waited_ms += 5;
        }
        esp_gmf_data_bus_block_t blk = {
            .buf = data + offset,
            .buf_length = chunk,
            .valid_size = chunk,
        };
        esp_gmf_err_io_t ret = esp_gmf_rb_acquire_write(rb, &blk, chunk, pdMS_TO_TICKS(40));
        if (ret != ESP_GMF_IO_OK) {
            return ret;
        }
        ret = esp_gmf_rb_release_write(rb, &blk, pdMS_TO_TICKS(100));
        if (ret != ESP_GMF_IO_OK) {
            return ret == ESP_GMF_IO_TIMEOUT ? 0 : ret;
        }
        offset += chunk;
    }
    return 0;
}

// Frame-aligned mixer consumer with bounded wait on transient decoder hiccups
// and 64-sample (~1.33 ms @ 48 kHz) micro-ramps on true underrun edges so I2S
// never receives a hard step discontinuity ("pop").
static inline bool vocat_mixer_read_stream(esp_gmf_rb_handle_t rb, uint8_t *mixed_in_buf,
                                           uint32_t block_size, uint32_t process_period_ms,
                                           int bits_per_sample, int channels,
                                           bool *consume_fast, bool *waited_this_cycle,
                                           bool *mixer_empty, bool *fade_in_needed)
{
    esp_gmf_data_bus_block_t blk = {
        .buf = mixed_in_buf,
        .buf_length = block_size,
    };
    const uint32_t frame_bytes = (uint32_t)((bits_per_sample / 8) * channels);
    uint32_t available = 0;
    esp_gmf_rb_bytes_filled(rb, &available);

    if (available >= block_size) {
        esp_gmf_rb_acquire_read(rb, &blk, block_size, 0);
        esp_gmf_rb_release_read(rb, &blk, 0);
    } else if (!(*waited_this_cycle) && (*consume_fast || available > 0 || !(*mixer_empty))) {
        esp_gmf_rb_acquire_read(rb, &blk, block_size, AUDIO_RENDER_TIME_TO_TICKS(process_period_ms));
        esp_gmf_rb_release_read(rb, &blk, 0);
        *waited_this_cycle = true;
        *consume_fast = false;
    } else if (frame_bytes > 0 && available >= frame_bytes) {
        uint32_t to_read = available > block_size ? block_size : available;
        if (frame_bytes > 1) {
            to_read -= to_read % frame_bytes;
        }
        if (to_read > 0) {
            esp_gmf_rb_acquire_read(rb, &blk, to_read, 0);
            esp_gmf_rb_release_read(rb, &blk, 0);
        }
    }

    uint32_t valid_bytes = (uint32_t)blk.valid_size;
    if (frame_bytes > 1) {
        valid_bytes -= valid_bytes % frame_bytes;
    }
    if (valid_bytes > 0) {
        if (*fade_in_needed) {
            vocat_mixer_apply_ramp(mixed_in_buf, valid_bytes, bits_per_sample, channels, true);
            *fade_in_needed = false;
        }
        if (valid_bytes < block_size) {
            vocat_mixer_apply_ramp(mixed_in_buf, valid_bytes, bits_per_sample, channels, false);
            memset(mixed_in_buf + valid_bytes, 0, block_size - valid_bytes);
            *fade_in_needed = true;
        }
        *mixer_empty = false;
        return true;
    }
    if (!(*mixer_empty)) {
        *fade_in_needed = true;
        memset(mixed_in_buf, 0, block_size);
        *mixer_empty = true;
    }
    return false;
}
