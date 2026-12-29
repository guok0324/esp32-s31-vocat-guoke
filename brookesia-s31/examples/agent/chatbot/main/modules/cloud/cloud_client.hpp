#pragma once

#include <cstdint>
#include <string>

namespace watch_cloud {

constexpr const char *kCloudHost = "vocat.yqreal.top";
constexpr int kCloudPort = 443;
constexpr const char *kAuthorName = "guok0324";
constexpr const char *kGithubShort = "github.com/guok0324/esp32-s31-vocat-guoke";

enum class OtaStage {
    Idle = 0,
    Checking,
    UpToDate,
    NoRelease,
    Available,
    Downloading,
    Verifying,
    ReadyReboot,
    Installing,
    Installed,
    Error,
};

struct CloudSnapshot {
    bool connected = false;
    bool bound = false;
    bool binding_verified = false;
    bool internet_offline = false;
    bool internet_checking = false;
    bool unbind_pending = false;
    int32_t binding_generation = -1;
    std::string owner;
    std::string ota_channel = "stable";
    std::string last_error;
    std::string reclaim_code;  // transient, only shown locally in Cloud settings

    OtaStage ota_stage = OtaStage::Idle;
    std::string latest_version;
    std::string changelog;
    std::string ota_status;
    std::string ota_transfer_version;
    int ota_progress = 0;
    size_t ota_total_bytes = 0;
    size_t ota_downloaded_bytes = 0;
    bool ota_has_update = false;
    bool ota_ready_to_install = false;
    bool ota_notice = false;
    std::string ota_requested_version;
    std::string xiaozhi_state = "unknown";
    std::string xiaozhi_code;
    int xiaozhi_ttl = 0;
    bool xiaozhi_checking = false;
};

enum class OtaStartResult { Accepted, Busy, Failed };

class CloudClient {
public:
    static CloudClient &get_instance();

    /** Start PSRAM-stack WSS client to wss://vocat.yqreal.top/ws/device. Safe to call repeatedly. */
    void start();

    /** Gracefully stop the cloud client (e.g., on Wi-Fi disconnect). */
    void stop();

    /** Wake loop to reconnect immediately (e.g., user tapped retry in Settings -> Cloud). */
    void reconnect_now();
    /** Trigger immediate internet reachability & reconnect check when offline. */
    void probe_internet_now();
    void note_internet_available();
    bool viewing() const;
    bool viewing_live() const;
    bool wake_word_busy() const;
    bool monitoring_allowed() const;
    bool set_monitoring_allowed(bool allowed);
    uint32_t viewing_epoch() const;
    void end_viewing(const char *reason = "stopped", uint32_t expected_epoch = 0);
    void stop_call_camera();

    /** Thread-safe snapshot for Watch About / Settings UI. */
    CloudSnapshot snapshot() const;

    /** Trigger physical-watch local unbind (sends local_unbind to cloud & clears bound state). */
    void request_local_unbind(int32_t expected_generation);

    /** Check latest firmware on https://vocat.yqreal.top/api/ota/latest asynchronously. */
    void check_ota_async(bool download = false);
    void ignore_ota_notice();
    void show_requested_ota();
    void confirm_requested_ota(uint32_t revision);
    void set_xiaozhi_binding(const std::string &code, bool activated);
    void clear_xiaozhi_binding();
    void refresh_xiaozhi_binding(bool immediate = false);

    /** Push fresh telemetry (e.g. after AI updates Spin Wheel or game finishes). */
    void push_telemetry_now();

    /** Bidirectional Doodle Mail over persistent Cloud WSS. */
    bool send_doodle_b64(uint64_t local_id, const std::string &b64);
    bool retry_doodle(uint64_t local_id);
    void send_doodle_read(uint64_t id);
    void send_doodle_delete(uint64_t id);

    /** Download & stage latest (or specified) OTA firmware to /sdcard/.ota/update.bin (continues in background). */
    OtaStartResult start_ota_async(const std::string &version = "", const std::string &url = "",
                         const std::string &sha256 = "", size_t expected_size = 0,
                         bool auto_reboot = false);

    /** Switch boot partition to Recovery Loader and reboot to install the already-verified staged OTA image. */
    bool confirm_and_install_ota();

private:
    CloudClient() = default;
    ~CloudClient() = default;
    CloudClient(const CloudClient &) = delete;
    CloudClient &operator=(const CloudClient &) = delete;
};

/** Build HMAC-signed cloud audio proxy URL (stream or buffered download), or "" to use direct URL. */
std::string build_music_proxy_url(const std::string &upstream_url, bool for_download = false);

/** Build HMAC-signed URL for bound-device cloud APIs (e.g. NetEase), or "" if unbound / unsynced. */
std::string build_signed_device_url(const std::string &path,
                                    const std::string &extra_query = "",
                                    const std::string &sign_payload = "");

} // namespace watch_cloud
