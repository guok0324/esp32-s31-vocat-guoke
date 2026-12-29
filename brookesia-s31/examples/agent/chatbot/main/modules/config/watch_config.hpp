#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace watch_config {

enum class MusicApp : uint8_t { Unset, Music, Netease };

struct Config {
    std::string music_api_url = "https://jkapi.com/api/music";
    std::string music_api_key;      // Empty => fall back to compile-time WATCH_MUSIC_API_KEY
    std::string music_platform = "wy";
    MusicApp default_music_app = MusicApp::Unset;
    bool netease_high_quality = false;
    std::string last_music_url;     // Last played local track URL (restored on Music reopen/reboot)
    std::string caiyun_api_token;   // Empty => fall back to compile-time WATCH_CAIYUN_API_TOKEN
    int cam_quality = 65;           // 35..92
    int cam_stream_fps = 15;        // 2..25
    int cam_orientation = 1;        // 0=none, 1=mirror_x, 2=mirror_y, 3=180
    bool monitor_auto_open = true;
    bool remote_monitor_allowed = false;
    bool cam_fullscreen = false;
    bool camera_voice_shutter = false; // Show voice shutter button in Camera (default OFF)
    bool music_voice_wake = true;      // Allow voice wake-up on NetEase/Music screens (default ON)
    bool shell_music_wake = true;      // Double-tap top shell during music to pause & wake XiaoZhi (default ON)
    int wake_sensitivity = 0;          // WakeNet sensitivity: 0=standard(0.63, default), 1=high(0.58), 2=ultra(0.55)
    bool speaker_anti_clip = true;     // 180 Hz Butterworth HPF + soft peak limiter on speaker DAC (default ON)
    bool status_led_enabled = true;    // Top green status LED (GPIO11) master switch
    int screen_timeout_sec = 180;      // Auto screen-off timeout: 0(off), 30, 60, 180, 300
    bool screen_on_charging = true;    // Keep screen awake while USB/dock charging (default ON)
    bool web_stream_enabled = true; // Controls LAN Port 81 /stream availability
    bool power_saver = false;
    bool cc_batt_ring = false;      // Show outer 356px battery orbital ring in Control Center
    bool bt_enabled = true;         // Remember last Bluetooth speaker on/off state across reboot
    std::string bt_name = "ESP-VoCat-S31"; // Custom ASCII Bluetooth device name (1..31 chars)
    uint32_t woodfish_count = 0;    // Persisted Electronic Wooden Fish merit counter
    bool woodfish_muted = false;    // Mute wooden fish knock sound
    int ui_theme = 0;               // 0=Obsidian, 1=Nocturne, 2=Swiss
    std::string wheel_title = "今天吃什么";
    std::string wheel_options = "火锅|烧烤|拉面|麻辣烫|汉堡|轻食|川菜|奶茶";
    std::string cloud_secret;       // 32-hex NVS auth secret for vocat.yqreal.top
    std::string ota_channel = "stable"; // "stable" or "beta"
    std::string ignored_ota_release;
    int32_t pending_unbind_generation = -1;
    bool cloud_guide_seen = false;  // First-boot optional cloud bind wizard dismissed/done
    uint32_t revision = 0;
};

/** Hardware Device ID burned in ESP32-S31 eFuse MAC (e.g. "VC-XXXX-XXXX-XXXX"). */
std::string permanent_device_id();
bool ensure_cloud_secret();

/** Semantic firmware version injected via CMake PROJECT_VER (e.g. "3.2.0"). */
std::string firmware_version();

/** Load persisted config from NVS (safe to call from internal-SRAM task at startup). */
void init();

/** Get a thread-safe snapshot of the current runtime configuration. */
Config get();
bool power_saver();
bool remote_monitor_allowed();
const char *music_app_label(MusicApp app);

/** Normalize Spin Wheel title (<=24 UTF-8 bytes) and options (2..8 pipe-separated items). */
std::string sanitize_wheel_title(const std::string &raw);
std::string sanitize_wheel_options(const std::string &raw);

/** Returns runtime music_api_key if non-empty, otherwise compile-time WATCH_MUSIC_API_KEY. */
std::string effective_music_api_key();

/** True if either runtime or compile-time music API key is configured. */
bool has_music_api_key();

/** Returns true if a runtime NVS override key is set (as opposed to compile-time default). */
bool has_custom_music_api_key();

/** Returns runtime caiyun_api_token if non-empty, otherwise compile-time WATCH_CAIYUN_API_TOKEN. */
std::string effective_caiyun_token();
bool has_caiyun_token();
bool has_custom_caiyun_token();

/**
 * @brief Atomically mutate the runtime config, clamp valid ranges, apply live
 *        camera settings, and persist to NVS via the internal-RAM BackendWorker
 *        (safe to invoke from PSRAM-stack HTTP tasks!).
 */
bool update_and_save(const std::function<void(Config &)> &mutator);
enum class SaveResult { Saved, Conflict, Failed };
SaveResult update_and_save_at_revision(const std::function<void(Config &)> &mutator,
                                       std::optional<uint32_t> expected_revision);

/** Run a flash/NVS closure on an internal-SRAM stack (safe to call from PSRAM-stack tasks). */
bool run_on_internal_stack(const std::function<bool()> &fn);

} // namespace watch_config
