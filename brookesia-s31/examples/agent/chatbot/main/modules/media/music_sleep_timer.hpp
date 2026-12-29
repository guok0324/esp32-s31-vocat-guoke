#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace media::detail {

// Access under the MusicSession mutex. Changing songs does not reset the
// deadline. Once expired, a deferred stop belongs to one playback epoch only.
class MusicSleepTimer {
public:
    void set(unsigned minutes, int64_t now_us)
    {
        const auto limit = std::numeric_limits<unsigned>::max() / 60;
        deadline_us_ = minutes ? now_us + std::min(minutes, limit) * 60000000LL : 0;
        pending_epoch_ = 0;
    }

    unsigned remaining(int64_t now_us) const
    {
        return deadline_us_ > now_us ? static_cast<unsigned>((deadline_us_ - now_us + 999999) / 1000000) : 0;
    }

    bool due(int64_t now_us) const { return deadline_us_ && now_us >= deadline_us_; }
    bool armed() const { return deadline_us_ != 0; }
    uint32_t generation() const { return generation_; }
    bool pending(uint32_t epoch) const { return pending_epoch_ && pending_epoch_ == epoch; }

    void expire(int64_t now_us, uint32_t epoch)
    {
        if (!due(now_us)) return;
        deadline_us_ = 0;
        pending_epoch_ = epoch;
        ++generation_;
    }

private:
    int64_t deadline_us_ = 0;
    uint32_t generation_ = 0;
    uint32_t pending_epoch_ = 0;
};

} // namespace media::detail
