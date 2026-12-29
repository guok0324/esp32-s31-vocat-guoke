// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <mutex>

namespace esp_brookesia::agent {

// One XiaoZhi service instance, one active TTS stream. MQTT STOP and UDP audio arrive
// on different tasks. The wire protocol has no per-packet "last sample" marker.
class ReplyFence {
public:
    struct Check {
        int wait_ms = -1; // -1 = superseded or already handled, 0 = claim completion
        bool stopped = false;
        unsigned packets = 0;
        unsigned errors = 0;
        unsigned idle_ms = 0;
    };

    uint32_t start(int64_t now)
    {
        std::lock_guard lock(mu_);
        reset_locked();
        last_ms_ = tail_ms_ = now;
        active_ = true;
        return token_;
    }

    void cancel()
    {
        std::lock_guard lock(mu_);
        reset_locked();
    }

    uint32_t current()
    {
        std::lock_guard lock(mu_);
        return active_ ? token_ : 0;
    }

    void sentence(int64_t now)
    {
        std::lock_guard lock(mu_);
        if (active_ && !stopped_) last_ms_ = now;
    }

    bool matches(uint32_t token)
    {
        std::lock_guard lock(mu_);
        return token && token_ == token;
    }

    uint32_t stop(int64_t now)
    {
        std::lock_guard lock(mu_);
        if (!active_) return 0;
        if (!stopped_) stop_ms_ = now;
        stopped_ = true;
        return token_;
    }

    uint32_t enter_packet(int64_t now)
    {
        std::lock_guard lock(mu_);
        if (!active_) return 0;
        ++writing_;
        last_ms_ = now;
        return token_;
    }

    void leave_packet(uint32_t token, int64_t now, bool accepted, unsigned frame_ms)
    {
        std::lock_guard lock(mu_);
        if (!token || !active_ || token != token_ || !writing_) return;
        --writing_;
        last_ms_ = now;
        if (!accepted) {
            ++errors_;
            return;
        }
        ++packets_;
        // Budget the configured frame duration for each callback, including bursts.
        // This is a conservative playout horizon, not a measured speaker/DMA EOF.
        tail_ms_ = std::max(now, tail_ms_) + frame_ms;
    }

    Check check(uint32_t token, int64_t now)
    {
        std::lock_guard lock(mu_);
        if (!token || !active_ || token != token_) return {};
        if (writing_) return {20};
        // Normal path: actual STOP plus any outstanding packet budget and output
        // buffers (3x20 ms mixer + 4x240 frames at 48 kHz). Lost STOP is a fault:
        // do not act on a pause in live audio, or silence while awaiting a tool.
        const auto tail = packets_ ? tail_ms_ + 80 : last_ms_;
        // Two ordinary Opus frames of reordering allowance for the independent
        // UDP path. Duplicate control packets must not restart this interval.
        const auto due = stopped_ ? std::max(tail, stop_ms_ + 120) :
                         std::max(tail, last_ms_ + (packets_ ? 4000 : 10000));
        if (now < due) return {static_cast<int>(std::min<int64_t>(due - now, 4000))};
        active_ = false;
        return {0, stopped_, packets_, errors_, static_cast<unsigned>(now - last_ms_)};
    }

private:
    void reset_locked()
    {
        if (++token_ == 0) ++token_;
        active_ = stopped_ = false;
        packets_ = writing_ = errors_ = 0;
    }
    std::mutex mu_;
    uint32_t token_ = 0;
    unsigned packets_ = 0, writing_ = 0, errors_ = 0;
    bool active_ = false, stopped_ = false;
    int64_t last_ms_ = 0, tail_ms_ = 0, stop_ms_ = 0;
};

} // namespace esp_brookesia::agent
