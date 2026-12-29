#pragma once

#include <cstdint>

namespace status_led {

enum class Source : uint8_t {
    Intercom = 0,        // P1: Voice call / remote monitor active (breathing 30%-100%)
    CameraCountdown = 1, // P2: 3-2-1 pulse flash (timed pulse)
    CameraRecording = 2, // P3: Camera recording (slow blink 0.5 Hz)
    VoiceListening = 3,  // P4: XiaoZhi listening / voice search / memo / camera voice shutter (solid 80%)
    VoiceSpeaking = 4,   // P5: XiaoZhi speaking (gentle breathing 18%-72%)
    AlarmRinging = 5,    // P6: Alarm / countdown ringing (fast blink 3 Hz)
    SystemUpdating = 6,  // P7: OTA / wake-word download or install (gentle double-blink every 2.5s)
    Count
};

/** Initialize GPIO11 (LED_G, active-LOW) via LEDC Timer 1 / Channel 1. Safe to call once at boot. */
void init();

/** Master enable switch (persisted in watch_config::Config::status_led_enabled). */
void set_enabled(bool enabled);
bool is_enabled();

/** Assert or release a priority-arbitrated indicator source. Thread-safe. */
void set(Source source, bool active);

/** Trigger a bright timed pulse (e.g. 180 ms on each 3-2-1 camera countdown tick). Thread-safe. */
void pulse(uint32_t duration_ms = 180);

/** Immediately extinguish all camera/voice LED sources so shutter/video captures have zero green cast. */
void clear_camera_lights();

} // namespace status_led
