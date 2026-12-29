/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace hw_jpeg {

/**
 * @brief Encode an RGB565 (little-endian) image to JPEG using ESP32-S31's
 *        hardware JPEG codec, falling back to software if hardware fails.
 *
 * @param rgb565      Input RGB565 pixel buffer (width * height * 2 bytes).
 * @param width       Image width in pixels.
 * @param height      Image height in pixels.
 * @param quality     JPEG quality (1..100).
 * @param out_buf     Output buffer (allocated with heap_caps_malloc in PSRAM,
 *                    caller must free with heap_caps_free).
 * @param out_size    Encoded JPEG size in bytes.
 * @return true on success.
 */
bool encode_rgb565(const uint16_t *rgb565, int width, int height, int quality,
                   uint8_t **out_buf, size_t *out_size);

/**
 * @brief Allocate a DMA/cache-aligned PSRAM output buffer suitable for repeated
 *        encode_rgb565_into() calls (free with heap_caps_free()).
 */
uint8_t *alloc_encoder_output(size_t min_bytes, size_t *actual_bytes);

/**
 * @brief Zero-allocation streaming RGB565 -> JPEG hardware encode into a
 *        caller-owned buffer (allocated via alloc_encoder_output()).
 */
bool encode_rgb565_into(const uint16_t *rgb565, int width, int height, int quality,
                        uint8_t *out_buf, size_t out_cap, size_t *out_size,
                        bool quiet = true);

/**
 * @brief Decode a JPEG bitstream into a target RGB565 (little-endian) buffer
 *        of at most max_w x max_h using ESP32-S31's hardware JPEG decoder
 *        (with automatic center-fit downscaling for HD JPEGs and software
 *        fallback for non-baseline streams).
 */
bool decode_to_rgb565(const uint8_t *jpeg_data, size_t jpeg_size,
                      uint16_t *dst_rgb565, int max_w, int max_h,
                      int *out_w, int *out_h);

bool decode_to_rgb565_ex(const uint8_t *jpeg_data, size_t jpeg_size,
                         uint16_t *dst_rgb565, int max_w, int max_h,
                         int *out_w, int *out_h, bool quiet, bool photo_view = false);

// photo_view enables area integration for still-image viewers only.
bool decode_file_to_rgb565(const char *path, size_t max_bytes, uint16_t *dst_rgb565,
                           int max_w, int max_h, int *out_w, int *out_h, bool photo_view = false);

} // namespace hw_jpeg
