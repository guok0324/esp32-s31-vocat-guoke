/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace camera_preview {

/* Starts the camera -> video encoder -> video decoder -> display pipeline (live preview). */
bool begin(std::string &error_message);

/* Stops the pipeline and releases the camera. */
void end();

/* True while the preview pipeline is running. */
bool is_running();

/* Reads the newest encoded (MJPEG) preview frame into |dst|. Returns true when
 * a new frame was copied; |size| is the JPEG byte count. */
bool read_frame(uint8_t *dst, size_t capacity, size_t &size);

} // namespace camera_preview
