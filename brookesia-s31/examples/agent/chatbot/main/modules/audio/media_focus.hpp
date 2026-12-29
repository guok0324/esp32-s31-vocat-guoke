#pragma once

#include "brookesia/service_helper/media/playback_focus.hpp"

namespace watch_audio {
using esp_brookesia::service::helper::AudioOwner;
using esp_brookesia::service::helper::playback_focus;

// set_owner never waits for HAL callbacks. Only media workers may call sync_focus.
void set_owner(AudioOwner owner, bool active);
bool sync_focus();
void retry_focus();
void decoder_owner(bool active);

inline bool can_start_music() { return !playback_focus.held(); }
inline bool high_priority() { return playback_focus.communication() || playback_focus.alert(); }
} // namespace watch_audio
