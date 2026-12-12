#pragma once

#include <cstdint>
#include <span>

namespace esp_brookesia::expression {

class PackedAnimation {
public:
    PackedAnimation() = default;
    ~PackedAnimation();
    PackedAnimation(const PackedAnimation &) = delete;
    PackedAnimation &operator=(const PackedAnimation &) = delete;

    bool set_source(std::span<const uint8_t> bytes);
    bool decode(unsigned frame, std::span<uint16_t> pixels, bool swap16 = false);
    void release_workspace();
    unsigned width() const { return width_; }
    unsigned height() const { return height_; }
    unsigned frame_count() const { return frames_; }

private:
    std::span<const uint8_t> bytes_;
    unsigned width_ = 0;
    unsigned height_ = 0;
    unsigned frames_ = 0;
    bool indexed_ = false;
    void *workspace_ = nullptr;
};

} // namespace esp_brookesia::expression
