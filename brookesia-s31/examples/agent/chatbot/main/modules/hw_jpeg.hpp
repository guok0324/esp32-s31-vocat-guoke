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
 * @brief Decode a JPEG bitstream into a target RGB565 (little-endian) buffer
 *        of at most max_w x max_h using ESP32-S31's hardware JPEG decoder
 *        (with automatic center-fit downscaling for HD JPEGs and software
 *        fallback for non-baseline streams).
 *
 * @param jpeg_data   Input JPEG bitstream.
 * @param jpeg_size   Size of JPEG bitstream in bytes.
 * @param dst_rgb565  Caller-supplied RGB565 buffer (at least max_w * max_h pixels).
 * @param max_w       Maximum output width (e.g. 360).
 * @param max_h       Maximum output height (e.g. 360).
 * @param out_w       Actual written width (<= max_w).
 * @param out_h       Actual written height (<= max_h).
 * @return true on success.
 */
bool decode_to_rgb565(const uint8_t *jpeg_data, size_t jpeg_size,
                      uint16_t *dst_rgb565, int max_w, int max_h,
                      int *out_w, int *out_h);

bool decode_file_to_rgb565(const char *path, size_t max_bytes, uint16_t *dst_rgb565,
                           int max_w, int max_h, int *out_w, int *out_h);

} // namespace hw_jpeg
