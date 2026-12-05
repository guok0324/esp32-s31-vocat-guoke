/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "media_decoder.hpp"

#include <algorithm>
#include <cstring>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "modules/hw_jpeg.hpp"

namespace media_decoder {

namespace {

constexpr int kDecodeTempMax = 360;

/* Center-crop and downsample an RGB565 source image (src_w x src_h) cleanly
 * into a square `dst_size x dst_size` thumbnail using 2x2 area-averaged sampling
 * when downscaling so thumbnails stay sharp with zero stair-stepping. */
void crop_resize_square_rgb565(const uint16_t *src, int src_w, int src_h,
                               uint16_t *dst, int dst_size)
{
    const int crop = std::min(src_w, src_h);
    const int x0 = (src_w - crop) / 2;
    const int y0 = (src_h - crop) / 2;

    for (int dy = 0; dy < dst_size; ++dy) {
        const int sy = y0 + (dy * crop) / dst_size;
        const int sy2 = std::min(src_h - 1, sy + 1);
        const uint16_t *row0 = src + sy * src_w;
        const uint16_t *row1 = src + sy2 * src_w;
        uint16_t *out = dst + dy * dst_size;

        for (int dx = 0; dx < dst_size; ++dx) {
            const int sx = x0 + (dx * crop) / dst_size;
            const int sx2 = std::min(src_w - 1, sx + 1);
            const uint16_t p00 = row0[sx];
            const uint16_t p01 = row0[sx2];
            const uint16_t p10 = row1[sx];
            const uint16_t p11 = row1[sx2];

            const uint32_t r = ((p00 >> 11) & 0x1F) + ((p01 >> 11) & 0x1F) +
                               ((p10 >> 11) & 0x1F) + ((p11 >> 11) & 0x1F);
            const uint32_t g = ((p00 >> 5) & 0x3F) + ((p01 >> 5) & 0x3F) +
                               ((p10 >> 5) & 0x3F) + ((p11 >> 5) & 0x3F);
            const uint32_t b = (p00 & 0x1F) + (p01 & 0x1F) + (p10 & 0x1F) + (p11 & 0x1F);
            out[dx] = static_cast<uint16_t>(((r >> 2) << 11) | ((g >> 2) << 5) | (b >> 2));
        }
    }
}

inline uint16_t hex_to_rgb565(uint32_t hex)
{
    const uint16_t r = static_cast<uint16_t>((hex >> 19) & 0x1F);
    const uint16_t g = static_cast<uint16_t>((hex >> 10) & 0x3F);
    const uint16_t b = static_cast<uint16_t>((hex >> 3) & 0x1F);
    return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

/* Bake clean rounded corners directly into the decoded RGB565 thumbnail bitmap so
 * Album grid tiles need ZERO LVGL clip_corner offscreen ARGB layers (60 FPS scroll!). */
void round_corners_rgb565(uint16_t *img, int size, int rad, uint16_t bg565)
{
    if (rad <= 0 || rad * 2 >= size) return;
    const int r2 = rad * rad;
    for (int y = 0; y < rad; ++y) {
        const int dy = rad - y;
        const int dy2 = dy * dy;
        uint16_t *top = img + y * size;
        uint16_t *bot = img + (size - 1 - y) * size;
        for (int x = 0; x < rad; ++x) {
            const int dx = rad - x;
            if (dx * dx + dy2 > r2) {
                top[x] = bg565;
                top[size - 1 - x] = bg565;
                bot[x] = bg565;
                bot[size - 1 - x] = bg565;
            }
        }
    }
}

/* Read the first SOI..EOI JPEG frame from an open FILE into caller buffer. */
size_t read_first_jpeg_frame(FILE *f, uint8_t *out, size_t max_bytes)
{
    uint8_t buf[4096];
    size_t bpos = 0, blen = 0;
    size_t size = 0;

    auto next = [&]() -> int {
        if (size >= max_bytes) return EOF;
        if (bpos == blen) {
            blen = fread(buf, 1, sizeof(buf), f);
            bpos = 0;
            if (blen == 0) return EOF;
        }
        const int c = buf[bpos++];
        out[size++] = static_cast<uint8_t>(c);
        return c;
    };

    if (next() != 0xFF || next() != 0xD8) return 0;

    bool entropy = false;
    for (;;) {
        int marker = next();
        if (marker == EOF) return 0;
        if (marker != 0xFF) {
            if (!entropy) return 0;
            continue;
        }
        do {
            marker = next();
        } while (marker == 0xFF);
        if (marker == EOF || marker == 0xD8) return 0;
        if (marker == 0xD9) return size;
        if (entropy && (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7))) continue;
        const int hi = next();
        const int lo = next();
        if (hi == EOF || lo == EOF) return 0;
        const int length = (hi << 8) | lo;
        if (length < 2) return 0;
        for (int i = 2; i < length; ++i) {
            if (next() == EOF) return 0;
        }
        entropy = (marker == 0xDA);
    }
}

} // namespace

MjpgStream::MjpgStream(std::string filename) : path(std::move(filename)) {}

MjpgStream::~MjpgStream()
{
    if (file) {
        fclose(file);
        file = nullptr;
    }
    heap_caps_free(jpeg);
    jpeg = nullptr;
    for (auto *&pixels : frames) {
        heap_caps_free(pixels);
        pixels = nullptr;
    }
}

bool MjpgStream::open()
{
    if (path.starts_with("/sdcard/")) {
        sd = storage::SdAccess();
        if (!sd) return false;
    }
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) {
        file_size = static_cast<size_t>(st.st_size);
    }
    file = fopen(path.c_str(), "rb");
    if (!file) return false;
    jpeg = static_cast<uint8_t *>(heap_caps_malloc(kMaxJpegFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    frames[0] = static_cast<uint16_t *>(heap_caps_aligned_alloc(16, 360 * 360 * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
    frames[1] = static_cast<uint16_t *>(heap_caps_aligned_alloc(16, 360 * 360 * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
    if (!jpeg || !frames[0] || !frames[1]) {
        return false;
    }
    return true;
}

bool MjpgStream::rewind()
{
    if (!file) return false;
    if (fseek(file, 0, SEEK_SET) != 0) return false;
    read_pos = read_size = 0;
    current_offset = 0;
    frame_index = 0;
    return true;
}

int MjpgStream::read_byte()
{
    if (read_pos == read_size) {
        read_size = fread(block.data(), 1, block.size(), file);
        read_pos = 0;
        if (read_size == 0) return EOF;
    }
    ++current_offset;
    return block[read_pos++];
}

size_t MjpgStream::read_frame(bool loop)
{
    if (!file || !jpeg) return 0;
    size_t size = 0;
    auto next = [&]() -> int {
        if (size == kMaxJpegFrameBytes) return EOF;
        const int c = read_byte();
        if (c != EOF) jpeg[size++] = static_cast<uint8_t>(c);
        return c;
    };

    int first = next();
    if (first == EOF && loop && have_frame && !ferror(file) && rewind()) {
        size = 0;
        first = next();
    }
    if (first != 0xFF || next() != 0xD8) return 0;

    bool entropy = false;
    for (;;) {
        int marker = next();
        if (marker == EOF) return 0;
        if (marker != 0xFF) {
            if (!entropy) return 0;
            continue;
        }
        do {
            marker = next();
        } while (marker == 0xFF);
        if (marker == EOF || marker == 0xD8) return 0;
        if (marker == 0xD9) {
            have_frame = true;
            ++frame_index;
            if (estimated_frames == 0 && size > 0 && file_size > 0) {
                estimated_frames = std::max<uint32_t>(1, static_cast<uint32_t>(file_size / size));
            }
            return size;
        }
        if (entropy && (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7))) continue;
        const int hi = next();
        const int lo = next();
        if (hi == EOF || lo == EOF) return 0;
        const int length = (hi << 8) | lo;
        if (length < 2) return 0;
        for (int i = 2; i < length; ++i) {
            if (next() == EOF) return 0;
        }
        entropy = (marker == 0xDA);
    }
}

bool decode_square_thumbnail_rgb565(const char *path, bool is_video,
                                    uint16_t *dst_square, int thumb_size,
                                    int *est_duration_sec,
                                    uint32_t corner_bg_hex)
{
    const bool on_sd = path && std::string_view(path).starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    if (on_sd && !sd) return false;
    if (!path || !dst_square || thumb_size <= 0) return false;

    auto *tmp = static_cast<uint16_t *>(heap_caps_aligned_alloc(
        16, static_cast<size_t>(kDecodeTempMax) * kDecodeTempMax * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
    if (!tmp) return false;

    int w = 0, h = 0;
    bool ok = false;

    if (!is_video) {
        ok = hw_jpeg::decode_file_to_rgb565(path, 2 * 1024 * 1024, tmp, kDecodeTempMax, kDecodeTempMax, &w, &h);
    } else {
        struct stat st{};
        size_t fsz = 0;
        if (stat(path, &st) == 0 && st.st_size > 0) {
            fsz = static_cast<size_t>(st.st_size);
        }
        FILE *f = fopen(path, "rb");
        if (f) {
            auto *jbuf = static_cast<uint8_t *>(heap_caps_malloc(kMaxJpegFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (jbuf) {
                const size_t jlen = read_first_jpeg_frame(f, jbuf, kMaxJpegFrameBytes);
                if (jlen > 0) {
                    ok = hw_jpeg::decode_to_rgb565(jbuf, jlen, tmp, kDecodeTempMax, kDecodeTempMax, &w, &h);
                    if (est_duration_sec) {
                        const int frames = (fsz > 0 && jlen > 0) ? std::max(1, static_cast<int>(fsz / jlen)) : 1;
                        *est_duration_sec = std::max(1, (frames + 5) / 10); // Recorded at ~10 fps
                    }
                }
                heap_caps_free(jbuf);
            }
            fclose(f);
        }
    }

    if (ok && w > 0 && h > 0) {
        crop_resize_square_rgb565(tmp, w, h, dst_square, thumb_size);
        round_corners_rgb565(dst_square, thumb_size, 14, hex_to_rgb565(corner_bg_hex));
    }
    heap_caps_free(tmp);
    return ok && w > 0 && h > 0;
}

} // namespace media_decoder
