#include "brookesia/expression_emote/packed_animation.hpp"
#include "esp_heap_caps.h"
#include "miniz.h"

namespace esp_brookesia::expression {
namespace {
constexpr size_t HeaderBytes = 8;
constexpr size_t PaletteBytes = 256 * sizeof(uint16_t);
constexpr uint32_t Rgb565Frame = 1u << 31;

uint16_t read16(const uint8_t *p)
{
    return p[0] | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read32(const uint8_t *p)
{
    return read16(p) | (static_cast<uint32_t>(read16(p + 2)) << 16);
}
}

PackedAnimation::~PackedAnimation()
{
    release_workspace();
}

void PackedAnimation::release_workspace()
{
    heap_caps_free(workspace_);
    workspace_ = nullptr;
}

bool PackedAnimation::set_source(std::span<const uint8_t> bytes)
{
    bytes_ = {};
    if (bytes.size() < HeaderBytes) return false;
    const unsigned width = read16(bytes.data());
    const unsigned height = read16(bytes.data() + 2);
    const unsigned frames = read16(bytes.data() + 4);
    const unsigned format = read16(bytes.data() + 6);
    const size_t table_end = HeaderBytes + (frames + 1) * sizeof(uint32_t);
    const size_t data_start = table_end + (format == 1 ? PaletteBytes : 0);
    if (!width || !height || !frames || format > 1 || data_start >= bytes.size()) return false;
    const uint32_t frame_flags = format == 1 ? Rgb565Frame : 0;
    if ((read32(bytes.data() + HeaderBytes) & ~frame_flags) != 0 ||
            read32(bytes.data() + table_end - sizeof(uint32_t)) != bytes.size() - data_start) return false;
    width_ = width;
    height_ = height;
    frames_ = frames;
    indexed_ = format == 1;
    bytes_ = bytes;
    return true;
}

bool PackedAnimation::decode(unsigned frame, std::span<uint16_t> pixels, bool swap16)
{
    if (bytes_.empty() || frame >= frames_ || pixels.size() != static_cast<size_t>(width_) * height_) return false;
    const size_t table_end = HeaderBytes + (frames_ + 1) * sizeof(uint32_t);
    const size_t data_start = table_end + (indexed_ ? PaletteBytes : 0);
    const uint8_t *offset = bytes_.data() + HeaderBytes + frame * sizeof(uint32_t);
    const uint32_t frame_offset = read32(offset);
    const size_t start = frame_offset & ~Rgb565Frame;
    const size_t end = read32(offset + sizeof(uint32_t)) & ~Rgb565Frame;
    if (end <= start || end > bytes_.size() - data_start) return false;

    if (!workspace_) {
        // Use internal SRAM for the temporary ~11 KiB tinfl state ONLY when ample internal heap
        // is free (e.g. boot splash at ~188 KiB free; freed via release_workspace() on finish).
        // Runtime animations like MusicOverlay automatically stay in PSRAM to protect SRAM headroom.
        constexpr size_t kMinInternalLargestForSramWorkspace = 120 * 1024;
        if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= kMinInternalLargestForSramWorkspace) {
            workspace_ = heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (!workspace_) {
            workspace_ = heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
    }
    if (!workspace_) return false;
    auto *inflater = static_cast<tinfl_decompressor *>(workspace_);
    tinfl_init(inflater);
    const bool expand_palette = indexed_ && !(frame_offset & Rgb565Frame);
    auto *dst = reinterpret_cast<uint8_t *>(pixels.data());
    // Place palette indexes in the upper half. Forward expansion can reuse the same frame.
    if (expand_palette) dst += pixels.size();
    const size_t expected = expand_palette ? pixels.size() : pixels.size_bytes();
    size_t output_size = expected;
    size_t input_size = end - start;
    const auto result = tinfl_decompress(inflater, bytes_.data() + data_start + start, &input_size, dst, dst,
                                        &output_size, TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (result != TINFL_STATUS_DONE || output_size != expected || input_size != end - start) return false;
    if (expand_palette) {
        // Convert each palette entry once, not every pixel of a PSRAM frame.
        const auto *encoded = bytes_.data() + table_end;
        uint16_t palette[256];
        for (size_t i = 0; i < 256; ++i) {
            const uint16_t color = read16(encoded + i * sizeof(uint16_t));
            palette[i] = swap16 ? __builtin_bswap16(color) : color;
        }
        for (size_t index = 0; index < pixels.size(); ++index) {
            pixels[index] = palette[dst[index]];
        }
    } else if (swap16) {
        for (auto &pixel : pixels) pixel = __builtin_bswap16(pixel);
    }
    return true;
}

} // namespace esp_brookesia::expression
