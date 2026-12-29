#pragma once

#include <atomic>
#include <cstdint>

namespace esp_brookesia::service::helper {

// One writer per source. Repeated start/stop notifications are idempotent.
// A session is resumable only if the service paused it and its intent is unchanged.
enum class AudioOwner : uint32_t {
    Camera = 1, Bell = 2, Monitor = 4, Call = 8, Voice = 16,
    Recording = 32, Alarm = 64, Timer = 128, Decoder = 256,
};

class PlaybackFocus {
public:
    bool set(AudioOwner owner, bool enabled)
    {
        const auto bit = static_cast<uint32_t>(owner);
        const auto old = enabled ? owners_.fetch_or(bit) : owners_.fetch_and(~bit);
        return ((old & bit) != 0) != enabled;
    }
    bool has(AudioOwner owner) const { return mask() & static_cast<uint32_t>(owner); }
    uint32_t mask() const { return owners_.load(); }
    bool held() const { return mask() != 0; }
    bool communication() const
    {
        return mask() & (static_cast<uint32_t>(AudioOwner::Monitor) | static_cast<uint32_t>(AudioOwner::Call));
    }
    bool alert() const
    {
        return mask() & (static_cast<uint32_t>(AudioOwner::Alarm) | static_cast<uint32_t>(AudioOwner::Timer));
    }
    bool video_blocked() const { return communication() || alert() || has(AudioOwner::Recording); }
    int output_volume(int system) const
    {
        return has(AudioOwner::Bell) && system < 70 ? 70 : system;
    }
    uint32_t intent() const { return intent_.load(); }
    void cancel_resume() { intent_.fetch_add(1); }

private:
    std::atomic<uint32_t> owners_{0};
    std::atomic<uint32_t> intent_{1};
};
inline PlaybackFocus playback_focus;

// Access only from the serialized audio service (or the BT reconciliation worker).
class FocusTicket {
public:
    void remember(uint32_t id, uint32_t intent) { id_ = id; intent_ = intent; active_ = true; }
    bool active() const { return active_; }
    void clear() { active_ = false; }
    bool matches(uint32_t id, const PlaybackFocus &focus) const
    {
        return active_ && id_ == id && intent_ == focus.intent();
    }
private:
    uint32_t id_ = 0, intent_ = 0;
    bool active_ = false;
};

} // namespace esp_brookesia::service::helper
