/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include "modules/storage/storage_manager.hpp"

namespace media_decoder {

constexpr size_t kMaxJpegFrameBytes = 128 * 1024;

/*
 * Lightweight streaming MJPEG reader shared by Unified Gallery (ScreenAlbum)
 * and File Manager (ScreenFiles). Reads sequential SOI (FF D8) .. EOI (FF D9)
 * JPEG frames from an SD card `.mjpg` recording with automatic looping and
 * double-buffered RGB565 decode targets in PSRAM.
 */
struct MjpgStream {
    explicit MjpgStream(std::string filename);
    ~MjpgStream();

    bool open();
    /* Reads the next JPEG frame into `jpeg`. Returns frame size in bytes (0 on EOF/error). */
    size_t read_frame(bool loop = true);
    /* Seek back to frame 0 (beginning of file). */
    bool rewind();

    std::string path;
    FILE *file = nullptr;
    storage::SdAccess sd{false};
    uint8_t *jpeg = nullptr;
    std::array<uint16_t *, 2> frames{};
    std::array<uint8_t, 8192> block{};
    size_t read_pos = 0;
    size_t read_size = 0;
    size_t file_size = 0;
    size_t current_offset = 0;
    uint32_t frame_index = 0;
    uint32_t estimated_frames = 0;
    bool have_frame = false;
    unsigned display_index = 1;
    std::atomic<bool> pending{false};
    std::atomic<bool> canceled{false};

private:
    int read_byte();
};

/*
 * Decode a photo (.jpg/.jpeg) OR the first frame of a video (.mjpg) into a
 * crisp center-cropped square RGB565 thumbnail (`thumb_size x thumb_size`).
 * Runs hardware JPEG decode + box/bilinear center crop; safe on background tasks.
 * If `is_video` is true and `est_duration_sec` is non-null, estimates recording
 * duration in seconds (at 10 fps) from file_size / first_frame_size.
 */
bool decode_square_thumbnail_rgb565(const char *path, bool is_video,
                                    uint16_t *dst_square, int thumb_size,
                                    int *est_duration_sec = nullptr,
                                    uint32_t corner_bg_hex = 0x181C21);

} // namespace media_decoder
