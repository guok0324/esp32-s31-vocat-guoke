/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "modules/hw_jpeg.hpp"
#include "modules/media_resample.hpp"
#include "modules/storage/storage_manager.hpp"
#include <string_view>

#include <cstring>
#include <cstdio>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "driver/jpeg_encode.h"
#include "driver/jpeg_decode.h"
#include "esp_jpeg_enc.h"
#include "esp_jpeg_dec.h"

namespace hw_jpeg {
namespace {

constexpr const char *TAG = "HwJpeg";

jpeg_encoder_handle_t s_enc = nullptr;
jpeg_decoder_handle_t s_dec = nullptr;

SemaphoreHandle_t codec_lock()
{
    static StaticSemaphore_t storage;
    static const auto lock = xSemaphoreCreateMutexStatic(&storage);
    return lock;
}

bool is_direct_dma_input(const void *data)
{
#ifdef CONFIG_SECURE_FLASH_ENC_ENABLED
    (void)data;
    return false;
#else
    return esp_ptr_external_ram(data) && (reinterpret_cast<uintptr_t>(data) & 15u) == 0;
#endif
}

bool is_direct_dma_output(const void *data)
{
#ifdef CONFIG_SECURE_FLASH_ENC_ENABLED
    (void)data;
    return false;
#else
    return esp_ptr_external_ram(data) && (reinterpret_cast<uintptr_t>(data) & 63u) == 0;
#endif
}

bool ensure_encoder()
{
    if (s_enc != nullptr) {
        return true;
    }
    jpeg_encode_engine_cfg_t cfg = {};
    cfg.intr_priority = 0;
    cfg.timeout_ms = 200;
    esp_err_t err = jpeg_new_encoder_engine(&cfg, &s_enc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HW JPEG encoder init failed: %s", esp_err_to_name(err));
        s_enc = nullptr;
        return false;
    }
    ESP_LOGI(TAG, "ESP32-S31 HW JPEG encoder initialized");
    return true;
}

bool ensure_decoder()
{
    if (s_dec != nullptr) {
        return true;
    }
    jpeg_decode_engine_cfg_t cfg = {};
    cfg.intr_priority = 0;
    cfg.timeout_ms = 200;
    esp_err_t err = jpeg_new_decoder_engine(&cfg, &s_dec);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HW JPEG decoder init failed: %s", esp_err_to_name(err));
        s_dec = nullptr;
        return false;
    }
    ESP_LOGI(TAG, "ESP32-S31 HW JPEG decoder initialized");
    return true;
}

inline int align_up(int v, int a)
{
    return (v + a - 1) & ~(a - 1);
}

void copy_or_scale_rgb565(const uint16_t *src, int src_w, int src_h, int src_stride_px,
                          uint16_t *dst, int max_w, int max_h, int *out_w, int *out_h, bool photo_view)
{
    if (src_w <= max_w && src_h <= max_h) {
        for (int y = 0; y < src_h; ++y) {
            memcpy(dst + static_cast<size_t>(y) * src_w,
                   src + static_cast<size_t>(y) * src_stride_px,
                   static_cast<size_t>(src_w) * sizeof(uint16_t));
        }
        *out_w = src_w;
        *out_h = src_h;
        return;
    }

    const auto [dw, dh] = media_resample::fit(src_w, src_h, max_w, max_h);
    if (photo_view) {
        media_resample::photo(src, src_w, src_h, src_stride_px, dst, dw, dh);
        *out_w = dw;
        *out_h = dh;
        return;
    }

    /* Fast path: exact 2x downscale (e.g. 720x720 -> 360x360) with zero division. */
    if (src_w == dw * 2 && src_h == dh * 2) {
        for (int y = 0; y < dh; ++y) {
            const uint16_t *srow = src + static_cast<size_t>(y * 2) * src_stride_px;
            uint16_t *drow = dst + static_cast<size_t>(y) * dw;
            for (int x = 0; x < dw; ++x) {
                drow[x] = srow[x * 2];
            }
        }
        *out_w = dw;
        *out_h = dh;
        return;
    }

    /* Precompute X sample LUT to avoid dw*dh integer divisions per photo. */
    uint16_t sx_lut[360];
    const int lut_w = (dw <= 360) ? dw : 360;
    for (int x = 0; x < lut_w; ++x) {
        int sx = (x * src_w) / dw;
        if (sx >= src_w) sx = src_w - 1;
        sx_lut[x] = static_cast<uint16_t>(sx);
    }

    for (int y = 0; y < dh; ++y) {
        int sy = (y * src_h) / dh;
        if (sy >= src_h) sy = src_h - 1;
        const uint16_t *srow = src + static_cast<size_t>(sy) * src_stride_px;
        uint16_t *drow = dst + static_cast<size_t>(y) * dw;
        for (int x = 0; x < lut_w; ++x) {
            drow[x] = srow[sx_lut[x]];
        }
        for (int x = lut_w; x < dw; ++x) {
            int sx = (x * src_w) / dw;
            if (sx >= src_w) sx = src_w - 1;
            drow[x] = srow[sx];
        }
    }
    *out_w = dw;
    *out_h = dh;
}

bool sw_encode_fallback(const uint16_t *rgb565, int width, int height, int quality,
                        uint8_t **out_buf, size_t *out_size)
{
    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = width;
    cfg.height = height;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = quality;
    cfg.task_enable = false;

    const int cap = width * height * 2;
    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(cap, MALLOC_CAP_SPIRAM));
    if (buf == nullptr) {
        return false;
    }
    jpeg_enc_handle_t enc = nullptr;
    int sz = 0;
    bool ok = false;
    if (jpeg_enc_open(&cfg, &enc) == JPEG_ERR_OK) {
        if (jpeg_enc_process(enc, reinterpret_cast<const uint8_t *>(rgb565),
                             width * height * 2, buf, cap, &sz) == JPEG_ERR_OK && sz > 0) {
            ok = true;
        }
        jpeg_enc_close(enc);
    }
    if (!ok) {
        heap_caps_free(buf);
        return false;
    }
    *out_buf = buf;
    *out_size = static_cast<size_t>(sz);
    return true;
}

bool sw_decode_fallback(const uint8_t *jpeg_data, size_t jpeg_size,
                        uint16_t *dst_rgb565, int max_w, int max_h,
                        int *out_w, int *out_h, bool photo_view)
{
    jpeg_dec_config_t cfg = {};
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.rotate = JPEG_ROTATE_0D;
    cfg.block_enable = false;
    jpeg_dec_handle_t dec = nullptr;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK) {
        return false;
    }

    jpeg_dec_io_t io = {};
    jpeg_dec_header_info_t info = {};
    io.inbuf = const_cast<uint8_t *>(jpeg_data);
    io.inbuf_len = static_cast<int>(jpeg_size);
    io.inbuf_remain = static_cast<int>(jpeg_size);

    bool ok = false;
    if (jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK &&
        info.width > 0 && info.height > 0 && info.width <= 2560 && info.height <= 1920) {
        const int w = static_cast<int>(info.width);
        const int h = static_cast<int>(info.height);
        if (w <= max_w && h <= max_h) {
            io.outbuf = reinterpret_cast<uint8_t *>(dst_rgb565);
            io.out_size = max_w * max_h * 2;
            if (jpeg_dec_process(dec, &io) == JPEG_ERR_OK) {
                *out_w = w;
                *out_h = h;
                ok = true;
            }
        } else {
            uint16_t *tmp = static_cast<uint16_t *>(heap_caps_malloc(static_cast<size_t>(w) * h * 2, MALLOC_CAP_SPIRAM));
            if (tmp != nullptr) {
                io.outbuf = reinterpret_cast<uint8_t *>(tmp);
                io.out_size = w * h * 2;
                if (jpeg_dec_process(dec, &io) == JPEG_ERR_OK) {
                    copy_or_scale_rgb565(tmp, w, h, w, dst_rgb565, max_w, max_h, out_w, out_h, photo_view);
                    ok = true;
                }
                heap_caps_free(tmp);
            }
        }
    }
    jpeg_dec_close(dec);
    return ok;
}

} // namespace

bool encode_rgb565(const uint16_t *rgb565, int width, int height, int quality,
                   uint8_t **out_buf, size_t *out_size)
{
    if (rgb565 == nullptr || out_buf == nullptr || out_size == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    *out_buf = nullptr;
    *out_size = 0;

    const auto lock = codec_lock();
    if (xSemaphoreTake(lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return sw_encode_fallback(rgb565, width, height, quality, out_buf, out_size);
    }

    bool hw_ok = false;
    if (ensure_encoder()) {
        const int64_t t0 = esp_timer_get_time();
        const size_t in_bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);
        jpeg_encode_memory_alloc_cfg_t out_mem_cfg = {
            .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
        };
        size_t in_alloc = 0;
        size_t out_alloc = 0;
        /* Zero-copy input when caller's buffer is already 16B-aligned in PSRAM
           (saves 1.84 MB PSRAM peak + 15 ms memcpy on 1280x720 HD photos). */
        const bool can_zero_copy = is_direct_dma_input(rgb565);
        uint8_t *hw_in_owned = nullptr;
        const uint8_t *hw_in = nullptr;
        if (can_zero_copy) {
            hw_in = reinterpret_cast<const uint8_t *>(rgb565);
        } else {
            jpeg_encode_memory_alloc_cfg_t in_mem_cfg = {
                .buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER,
            };
            hw_in_owned = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(in_bytes, &in_mem_cfg, &in_alloc));
            if (hw_in_owned != nullptr) {
                memcpy(hw_in_owned, rgb565, in_bytes);
                hw_in = hw_in_owned;
            }
        }
        const size_t full_out_req = in_bytes / 2 + 65536;
        const size_t out_req = std::min<size_t>(full_out_req, 512 * 1024);
        uint8_t *hw_out = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(out_req, &out_mem_cfg, &out_alloc));
        if (hw_out == nullptr && out_req > 384 * 1024) {
            hw_out = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(384 * 1024, &out_mem_cfg, &out_alloc));
        }

        if (hw_in != nullptr && hw_out != nullptr) {
            jpeg_encode_cfg_t cfg = {};
            cfg.width = static_cast<uint32_t>(width);
            cfg.height = static_cast<uint32_t>(height);
            cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
            /* Use YUV420 when dimensions are 16-aligned (e.g. 720x720, 1280x720),
               otherwise YUV444 (8x8 MCU, exact for 360x360 with zero padding). */
            cfg.sub_sample = ((width % 16 == 0) && (height % 16 == 0))
                             ? JPEG_DOWN_SAMPLING_YUV420
                             : JPEG_DOWN_SAMPLING_YUV444;
            cfg.image_quality = static_cast<uint32_t>(quality);
            cfg.pixel_reverse = false;

            uint32_t encoded_len = 0;
            esp_err_t err = jpeg_encoder_process(s_enc, &cfg, hw_in, static_cast<uint32_t>(in_bytes),
                                                 hw_out, static_cast<uint32_t>(out_alloc), &encoded_len);
            if (err == ESP_OK && encoded_len > 0 && encoded_len <= out_alloc) {
                *out_buf = hw_out;
                *out_size = encoded_len;
                hw_out = nullptr;
                hw_ok = true;
                ESP_LOGI(TAG, "HW JPEG encode %dx%d -> %u bytes in %lld us (%s input)",
                         width, height, (unsigned)encoded_len, (long long)(esp_timer_get_time() - t0),
                         can_zero_copy ? "direct" : "copy");
            } else {
                ESP_LOGW(TAG, "HW JPEG encode failed (%s), falling back to SW", esp_err_to_name(err));
            }
        }
        if (hw_in_owned != nullptr) {
            heap_caps_free(hw_in_owned);
        }
        if (hw_out != nullptr) {
            heap_caps_free(hw_out);
        }
    }

    xSemaphoreGive(lock);
    if (hw_ok) {
        return true;
    }
    return sw_encode_fallback(rgb565, width, height, quality, out_buf, out_size);
}

uint8_t *alloc_encoder_output(size_t min_bytes, size_t *actual_bytes)
{
    jpeg_encode_memory_alloc_cfg_t out_mem_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    size_t alloc_sz = 0;
    uint8_t *buf = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(min_bytes, &out_mem_cfg, &alloc_sz));
    if (actual_bytes != nullptr) {
        *actual_bytes = (buf != nullptr) ? alloc_sz : 0;
    }
    return buf;
}

bool encode_rgb565_into(const uint16_t *rgb565, int width, int height, int quality,
                        uint8_t *out_buf, size_t out_cap, size_t *out_size, bool quiet)
{
    if (rgb565 == nullptr || out_buf == nullptr || out_cap == 0 || out_size == nullptr ||
        width <= 0 || height <= 0) {
        return false;
    }
    *out_size = 0;

    const auto lock = codec_lock();
    if (xSemaphoreTake(lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return false;
    }

    bool hw_ok = false;
    if (ensure_encoder() && is_direct_dma_output(out_buf) && ((out_cap & 63u) == 0)) {
        const int64_t t0 = esp_timer_get_time();
        const size_t in_bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);
        const bool can_zero_copy = is_direct_dma_input(rgb565);
        uint8_t *hw_in_owned = nullptr;
        const uint8_t *hw_in = nullptr;
        if (can_zero_copy) {
            hw_in = reinterpret_cast<const uint8_t *>(rgb565);
        } else {
            jpeg_encode_memory_alloc_cfg_t in_mem_cfg = {
                .buffer_direction = JPEG_ENC_ALLOC_INPUT_BUFFER,
            };
            size_t in_alloc = 0;
            hw_in_owned = static_cast<uint8_t *>(jpeg_alloc_encoder_mem(in_bytes, &in_mem_cfg, &in_alloc));
            if (hw_in_owned != nullptr) {
                memcpy(hw_in_owned, rgb565, in_bytes);
                hw_in = hw_in_owned;
            }
        }
        if (hw_in != nullptr) {
            jpeg_encode_cfg_t cfg = {};
            cfg.width = static_cast<uint32_t>(width);
            cfg.height = static_cast<uint32_t>(height);
            cfg.src_type = JPEG_ENCODE_IN_FORMAT_RGB565;
            cfg.sub_sample = ((width % 16 == 0) && (height % 16 == 0))
                             ? JPEG_DOWN_SAMPLING_YUV420
                             : JPEG_DOWN_SAMPLING_YUV444;
            cfg.image_quality = static_cast<uint32_t>(quality);
            cfg.pixel_reverse = false;

            uint32_t encoded_len = 0;
            esp_err_t err = jpeg_encoder_process(s_enc, &cfg, hw_in, static_cast<uint32_t>(in_bytes),
                                                 out_buf, static_cast<uint32_t>(out_cap), &encoded_len);
            if (err == ESP_OK && encoded_len > 0 && encoded_len <= out_cap) {
                *out_size = encoded_len;
                hw_ok = true;
                if (!quiet) {
                    ESP_LOGI(TAG, "HW JPEG encode %dx%d -> %u bytes in %lld us (%s input)",
                             width, height, (unsigned)encoded_len, (long long)(esp_timer_get_time() - t0),
                             can_zero_copy ? "direct" : "copy");
                }
            } else {
                ESP_LOGW(TAG, "HW JPEG stream encode failed (%s), falling back to SW", esp_err_to_name(err));
            }
        }
        if (hw_in_owned != nullptr) {
            heap_caps_free(hw_in_owned);
        }
    }
    xSemaphoreGive(lock);
    if (hw_ok) {
        return true;
    }

    uint8_t *tmp = nullptr;
    size_t tmp_sz = 0;
    if (!sw_encode_fallback(rgb565, width, height, quality, &tmp, &tmp_sz) || !tmp) {
        return false;
    }
    const bool fits = tmp_sz > 0 && tmp_sz <= out_cap;
    if (fits) {
        memcpy(out_buf, tmp, tmp_sz);
        *out_size = tmp_sz;
    }
    heap_caps_free(tmp);
    return fits;
}

bool decode_to_rgb565(const uint8_t *jpeg_data, size_t jpeg_size,
                      uint16_t *dst_rgb565, int max_w, int max_h,
                      int *out_w, int *out_h)
{
    return decode_to_rgb565_ex(jpeg_data, jpeg_size, dst_rgb565, max_w, max_h, out_w, out_h, false);
}

bool decode_to_rgb565_ex(const uint8_t *jpeg_data, size_t jpeg_size,
                         uint16_t *dst_rgb565, int max_w, int max_h,
                         int *out_w, int *out_h, bool quiet, bool photo_view)
{
    if (jpeg_data == nullptr || jpeg_size == 0 || dst_rgb565 == nullptr ||
        out_w == nullptr || out_h == nullptr || max_w <= 0 || max_h <= 0) {
        return false;
    }

    const auto lock = codec_lock();
    if (xSemaphoreTake(lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return sw_decode_fallback(jpeg_data, jpeg_size, dst_rgb565, max_w, max_h, out_w, out_h, photo_view);
    }

    bool hw_ok = false;
    bool released = false;
    if (ensure_decoder()) {
        const int64_t t0 = esp_timer_get_time();
        jpeg_decode_picture_info_t info = {};
        if (jpeg_decoder_get_info(jpeg_data, static_cast<uint32_t>(jpeg_size), &info) == ESP_OK &&
            info.width > 0 && info.height > 0 && info.width <= 1280 && info.height <= 960) {
            const int w = static_cast<int>(info.width);
            const int h = static_cast<int>(info.height);
            const int mcu_w = (info.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                               info.sample_method == JPEG_DOWN_SAMPLING_YUV422) ? 16 : 8;
            const int mcu_h = (info.sample_method == JPEG_DOWN_SAMPLING_YUV420) ? 16 : 8;
            const int pad_w = align_up(w, mcu_w);
            const int pad_h = align_up(h, mcu_h);

            jpeg_decode_memory_alloc_cfg_t in_mem_cfg = {
                .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
            };
            jpeg_decode_memory_alloc_cfg_t out_mem_cfg = {
                .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
            };
            size_t in_alloc = 0;
            size_t out_alloc = 0;
            const auto out_bytes = static_cast<size_t>(pad_w) * pad_h * sizeof(uint16_t);
            const bool direct_input = is_direct_dma_input(jpeg_data);
            const uint8_t *hw_in = jpeg_data;
            uint8_t *hw_in_owned = nullptr;
            if (!direct_input) {
                hw_in_owned = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(jpeg_size, &in_mem_cfg, &in_alloc));
                if (hw_in_owned != nullptr) {
                    memcpy(hw_in_owned, jpeg_data, jpeg_size);
                }
                hw_in = hw_in_owned;
            }
            const bool direct_output = (w <= max_w && h <= max_h && w == pad_w && h == pad_h &&
                                        is_direct_dma_output(dst_rgb565) && ((out_bytes & 63u) == 0));
            uint8_t *hw_out_owned = nullptr;
            uint8_t *hw_out = nullptr;
            if (direct_output) {
                hw_out = reinterpret_cast<uint8_t *>(dst_rgb565);
                out_alloc = out_bytes;
            } else {
                hw_out_owned = static_cast<uint8_t *>(jpeg_alloc_decoder_mem(out_bytes, &out_mem_cfg, &out_alloc));
                hw_out = hw_out_owned;
            }

            if (hw_in != nullptr && hw_out != nullptr) {
                jpeg_decode_cfg_t cfg = {};
                cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
                cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR; /* little-endian RGB565 for LVGL */
                cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;

                uint32_t decoded_bytes = 0;
                esp_err_t err = jpeg_decoder_process(s_dec, &cfg, hw_in, static_cast<uint32_t>(jpeg_size),
                                                     hw_out, static_cast<uint32_t>(out_alloc), &decoded_bytes);
                if (err == ESP_OK && decoded_bytes == out_bytes) {
                    if (direct_output) {
                        *out_w = w;
                        *out_h = h;
                    } else {
                        xSemaphoreGive(lock);
                        released = true;
                        copy_or_scale_rgb565(reinterpret_cast<const uint16_t *>(hw_out),
                                             w, h, pad_w, dst_rgb565, max_w, max_h, out_w, out_h, photo_view);
                    }
                    hw_ok = true;
                    if (!quiet) {
                        ESP_LOGI(TAG, "HW JPEG decode %dx%d (pad %dx%d) -> %dx%d in %lld us (%s in/%s out)",
                                 w, h, pad_w, pad_h, *out_w, *out_h, (long long)(esp_timer_get_time() - t0),
                                 direct_input ? "direct" : "copy", direct_output ? "direct" : "copy");
                    }
                } else {
                    ESP_LOGW(TAG, "HW JPEG decode failed (%s), falling back to SW", esp_err_to_name(err));
                }
            }
            heap_caps_free(hw_in_owned);
            heap_caps_free(hw_out_owned);
        }
    }

    if (!released) xSemaphoreGive(lock);
    if (hw_ok) {
        return true;
    }
    return sw_decode_fallback(jpeg_data, jpeg_size, dst_rgb565, max_w, max_h, out_w, out_h, photo_view);
}

bool decode_file_to_rgb565(const char *path, size_t max_bytes, uint16_t *dst_rgb565,
                           int max_w, int max_h, int *out_w, int *out_h, bool photo_view)
{
    const bool on_sd = path && std::string_view(path).starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    if (on_sd && !sd) return false;
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return false;
    const long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (length <= 0 || static_cast<size_t>(length) > max_bytes || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }
    const auto size = static_cast<size_t>(length);
    auto *data = static_cast<uint8_t *>(heap_caps_aligned_alloc(64, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const bool complete = data != nullptr && fread(data, 1, size, file) == size;
    fclose(file);
    sd.reset(); // PSRAM now owns the input, let storage clients proceed during resampling.
    const bool decoded = complete && decode_to_rgb565_ex(data, size, dst_rgb565, max_w, max_h, out_w, out_h,
                                                         false, photo_view);
    heap_caps_free(data);
    return decoded;
}

} // namespace hw_jpeg
