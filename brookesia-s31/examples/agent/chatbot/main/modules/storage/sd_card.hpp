#pragma once

#include <cstdint>

namespace storage {
class SdCard {
public:
    static SdCard &get_instance();

    bool mount();
    bool is_mounted() const { return mounted_; }
    const char *mount_point() const { return mount_point_; }
    uint64_t capacity_mb() const { return capacity_mb_; }
    bool unmount();

private:
    SdCard() = default;
    bool mounted_ = false;
    uint64_t capacity_mb_ = 0;
    const char *mount_point_ = "/sdcard";
};
}  // namespace storage
