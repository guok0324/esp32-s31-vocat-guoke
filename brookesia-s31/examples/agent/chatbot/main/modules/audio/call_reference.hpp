#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace watch_audio {

// One producer (accepted 16 kHz downlink), one consumer (microphone).
// All cursors count samples, not packets. Jitter in task scheduling must not
// make the reference jump back and forth once the two clocks have locked.
class CallReference {
public:
    static constexpr int N = 320;
    using Frame = std::array<int16_t, N>;

    void accepted(const Frame &pcm, int64_t us)
    {
        if (busy_.test_and_set(std::memory_order_acquire)) return;
        if (!end_ || us < written_ || us - written_ > 36000) {
            start_ = end_;
        }
        for (int16_t x : pcm) {
            ring_[end_++ % capacity] = static_cast<int16_t>(int(x) * 3 / 4);
        }
        written_ = us;
        busy_.clear(std::memory_order_release);
    }

    // Called after reading the mic. Leave a few ms of causal filter headroom.
    // No locks during correlation, no history shared across calls or underruns.
    bool align(const Frame &mic, int64_t us, Frame &reference)
    {
        reference.fill(0);
        mixed_ = false;
        if (busy_.test_and_set(std::memory_order_acquire)) return false;
        const auto end = end_;
        const auto epoch = start_;
        const auto start = std::max(epoch, end - capacity);
        const auto age = us - written_;
        const int length = int(end - start);
        const int first = std::min(length, capacity - int(start % capacity));
        std::copy_n(ring_.data() + start % capacity, first, scratch_.data());
        std::copy_n(ring_.data(), length - first, scratch_.data() + first);
        busy_.clear(std::memory_order_release);
        if (length < N || age < -20000 || age > 135000) {
            locked_ = false;
            return false;
        }
        const int64_t predicted = cursor_ + N;
        const int64_t nominal = end + age * 16 / 1000 - N;
        if (epoch_ != epoch || std::abs(nominal - predicted) > N ||
            us < read_ || us - read_ > 40000) {
            locked_ = false;
            gain_ = 0;
        }
        epoch_ = epoch;
        read_ = us;
        cursor_ = locked_ ? predicted : nominal;
        const int base = int(cursor_ - start);
        // Reacquire periodically. Use decimated block sums in the coarse pass,
        // then exact sample offsets. Normalization is invariant to PA gain.
        const bool scan = !locked_ || (++ticks_ % 8 == 0);
        const int left = std::max(0, base - 6 * N);
        const int right = std::min(length - N, base + N / 2);
        float best = 0.0f, best_gain = 0.0f;
        int pick = left;
        auto score = [&](int pos, int stride, int n) {
            float xy = 0, xx = 1, yy = 1;
            for (int i = 0; i < N; i += stride) {
                int x = 0, y = 0;
                for (int j = 0; j < n; ++j) {
                    x += mic[i+j];
                    y += scratch_[pos+i+j];
                }
                xy += float(x) * y;
                xx += float(x) * x;
                yy += float(y) * y;
            }
            if (yy < (N / stride) * 80.0f * 80 * n || xx < (N / stride) * 40.0f * 40 * n) return;
            const float r2 = xy * xy / (xx * yy);
            if (r2 > best) {
                best = r2;
                pick = pos;
                best_gain = std::abs(xy) / yy;
            }
        };
        if (scan && left <= right) {
            for (int i = left; i <= right; i += 4) score(i, 8, 4);
            int center = pick;
            best = 0;
            for (int i = std::max(left, center - 5); i <= std::min(right, center + 5); ++i)
                score(i, 1, 1);
            if (best > 0.20f && (!locked_ || std::abs(base - pick - lag_) > 64)) {
                lag_ = base - pick;
                locked_ = true;
            }
        }
        const int pos = base - lag_;
        if (!locked_ || pos < 0 || pos + N > length) return false;
        best = 0;
        score(pos, 1, 1);
        if (best > 0.35f) {
            gain_ = gain_ == 0 ? best_gain : gain_ * 0.9f + best_gain * 0.1f;
        }
        float xx = 0, yy = 0;
        for (int i = 0; i < N; ++i) {
            const float x = mic[i], y = scratch_[pos+i];
            xx += x*x;
            yy += y*y;
        }
        mixed_ = gain_ > 0 && best < 0.15f && xx > N * 450.0f * 450 &&
                 xx > 3.0f * gain_ * gain_ * yy;
        const int ahead = std::min(64, length - N - pos);
        std::copy_n(scratch_.data() + pos + ahead, N, reference.data());
        return true;
    }

    int lag_samples() const { return locked_ ? lag_ : -1; }
    bool double_talk() const { return mixed_; }

private:
    static constexpr int capacity = 9 * N;
    std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
    std::array<int16_t, capacity> ring_{}, scratch_{};
    int64_t start_ = 0, end_ = 0, written_ = 0;
    int64_t epoch_ = -1, read_ = 0, cursor_ = 0;
    unsigned ticks_ = 0;
    int lag_ = 0;
    float gain_ = 0;
    bool locked_ = false, mixed_ = false;
};

} // namespace watch_audio
