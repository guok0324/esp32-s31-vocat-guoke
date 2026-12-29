#include "modules/audio/media_focus.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/doodle/doodle_store.hpp"
#include "modules/game/game_stats.hpp"
#include "modules/power/clock_sync.hpp"
#include "modules/wifi_provisioning.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <lwip/inet.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <lwip/tcp.h>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <strings.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "mbedtls/base64.h"
#include "mbedtls/ssl_ciphersuites.h"
#include "psa/crypto.h"

#include "brookesia/service_helper.hpp"
#include "brookesia/hal_adaptor/audio/device.hpp"
#include "modules/ai_agents.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/audio/wake_word_model.hpp"
#include "modules/camera_capture.hpp"
#include "modules/diag/netease_trace.hpp"
#include "modules/cloud/monitor_history.hpp"
#include "modules/cloud/ota_transfer.hpp"
#include "modules/cloud/intercom.hpp"

void ai_agents_set_conversation_enabled(bool enabled);
#include "modules/display/ui/media_sort.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/hardware/status_led.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/media_decoder.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media/music_downloader.hpp"
#include "modules/media/music_session.hpp"
#include "modules/power/battery.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/storage/ota_layout.hpp"
#include "modules/weather/weather_service.hpp"
#include "modules/web/web_console.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern bool ai_agents_is_any_music_playing();

namespace watch_cloud {
namespace {

constexpr const char *TAG = "WatchCloud";
constexpr const char *kOtaDir = "/sdcard/.ota";
constexpr const char *kOtaBinPath = "/sdcard/.ota/update.bin";
constexpr const char *kOtaFlagPath = "/sdcard/.ota/pending.flag";
constexpr const char *kOtaAppliedPath = "/sdcard/.ota/applied.flag";
constexpr const char *kOtaResumePath = "/sdcard/.ota/downloading.flag";
std::atomic<bool> s_ota_boot_confirmed{false};

std::mutex s_mu;
CloudSnapshot s_snap;
std::string s_ota_url;
std::string s_ota_sha256;
size_t s_ota_size = 0;
uint32_t s_verified_sd_generation = 0; // guarded by s_mu, only valid when ready to install
std::string s_verified_ota_flag;
struct OtaJobArgs {
    std::string version;
    std::string url;
    std::string sha256;
    size_t size = 0;
    bool auto_reboot = false;
};
OtaJobArgs s_requested_ota;
int64_t s_requested_ota_expires_us = 0;
std::atomic<int64_t> s_ota_completed_us{0};
std::atomic<bool> s_ota_installing{false};

struct WakeWordJobArgs {
    std::string from_label;
    std::string to_label;
    std::string url;
    std::string sha256;
    size_t size = 0;
};
WakeWordJobArgs s_requested_ww;
int64_t s_requested_ww_expires_us = 0;
std::atomic<bool> s_ww_busy{false};

std::deque<std::string> s_tx_queue;
// A binding reply belongs to this connection only. Never enqueue it for
// delivery after reconnect or send unrelated queued traffic during pairing.
std::string s_bind_pending_id;
std::string s_bind_reply;
std::atomic<bool> s_running{false};
std::atomic<bool> s_force_reconnect{false};
std::atomic<bool> s_probe_requested{false};
std::atomic<int64_t> s_user_probe_us{0};
std::atomic<int> s_consec_offline_probes{0};
std::atomic<int64_t> s_last_internet_ok_us{0};
int64_t s_last_wifi_kick_us = 0;
std::atomic<bool> s_ota_busy{false};
std::mutex s_ota_worker_mu;
TaskHandle_t s_ota_task = nullptr;
TaskFunction_t s_ota_pending = nullptr;
void *s_ota_pending_arg = nullptr;
std::atomic<int64_t> s_next_ota_check_us{0};
int64_t s_xiaozhi_expires_us = 0;
int64_t s_xiaozhi_last_query_us = -15 * 1000000LL;
uint32_t s_xiaozhi_binding_revision = 0;
std::string s_last_ota_alert;
std::atomic<bool> s_guide_shown_boot{false};
std::atomic<bool> s_auth_rejected{false};
std::atomic<int32_t> s_binding_generation{-1};
std::atomic<int32_t> s_pending_unbind{-1};
std::mutex s_unbind_mu;

std::atomic<bool> s_session_welcomed{false};
std::atomic<bool> s_binding_verified{false};
std::atomic<bool> s_telemetry_requested{false};
uint32_t s_ota_request_rev = 0;
uint32_t s_ww_request_rev = 0;

bool owner_session_locked()
{
    return s_session_welcomed.load() && s_snap.connected && s_snap.bound &&
           s_binding_verified.load() && s_pending_unbind.load() < 0 && s_binding_generation.load() >= 0;
}

void invalidate_owner_work_locked()
{
    s_tx_queue.clear();
    s_telemetry_requested.store(false);
    s_requested_ota = {};
    s_requested_ota_expires_us = 0;
    ++s_ota_request_rev;
    s_requested_ww = {};
    s_requested_ww_expires_us = 0;
    ++s_ww_request_rev;
}

// The owner, generation and unbind state must become visible in a single
// snapshot. Keep NVS, mailbox I/O and UI callbacks out of the snapshot lock.
void reconcile_unbind(bool bound, int32_t generation, const char *owner = nullptr, bool welcome = false)
{
    bool refresh = false;
    {
        std::lock_guard lock(s_unbind_mu);
        const auto pending = s_pending_unbind.load();
        const bool release = pending >= 0 && (!bound || generation != pending) &&
            watch_config::update_and_save([](watch_config::Config &cfg) { cfg.pending_unbind_generation = -1; });
        const std::string next_owner = bound && owner ? owner : "";
        bool active;
        {
            std::lock_guard state(s_mu);
            if (!bound || s_binding_generation.load() != generation || s_snap.owner != next_owner)
                invalidate_owner_work_locked();
            if (release) s_pending_unbind.store(-1);
            s_binding_generation.store(generation);
            s_snap.bound = bound;
            s_snap.owner = next_owner;
            s_binding_verified.store(true);
            if (welcome) {
                s_snap.connected = true;
                s_session_welcomed.store(true);
            }
            active = bound && s_pending_unbind.load() < 0;
            s_telemetry_requested.store(active);
        }
        watch_game::set_global_best_binding(active, generation, owner);
        refresh = watch_doodle::reconcile_binding(active ? generation : -1);
    }
    if (refresh) Display::get_instance().on_doodle_list_changed();
}
std::mutex s_wss_mu;
TaskHandle_t s_wss_task = nullptr;

/* Cloud live camera streaming (owner-only remote monitor) */
std::string s_view_id; // Protected by s_cam_mu
std::string s_paused_view_id; // Protected by s_cam_mu
std::atomic<bool> s_remote_view{false};
std::atomic<bool> s_cam_streaming{false};
std::atomic<uint32_t> s_cam_generation{0};
std::atomic<bool> s_monitor_blocked{false};
std::atomic<uint32_t> s_monitor_epoch{0};
std::atomic<int64_t> s_cam_frame_sent_us{0};
std::atomic<int> s_cam_fps{10};
std::atomic<int> s_cam_quality{60};
constexpr size_t kCloudCamMaxFrameBytes = 90000;
constexpr int64_t kCloudCamVideoBitsPerSecond = 4000000;

/* Chunked cloud SD file upload state (active only during an upload, cleaned up on end/disconnect) */
struct CloudUploadSession {
    storage::SdAccess sd{false};
    int fd = -1;
    uint8_t *stage_buf = nullptr;
    size_t stage_cap = 0;
    size_t stage_len = 0;
    std::string dir;
    std::string name;
    std::string target;
    std::string part;
    std::string id;
    size_t written = 0;
    size_t expected = 0;
    int64_t started_us = 0;
    int64_t last_progress_us = 0;
};
CloudUploadSession s_upload;

/* Cached open file handle for sequential cloud fs_read_chunk transfers */
struct CloudReadCache {
    storage::SdAccess sd{false};
    int fd = -1;
    std::string path;
    std::string name;
    size_t total = 0;
    size_t offset = 0;
    int64_t started_us = 0;
    int64_t last_used_us = 0;
};
CloudReadCache s_read_cache;
int64_t s_cloud_boost_until_us = 0;

void touch_cloud_transfer_boost(int64_t hold_us = 3500000LL)
{
    s_cloud_boost_until_us = esp_timer_get_time() + hold_us;
    media::MusicDownloader::get_instance().set_cloud_transfer_boost(true);
}

void close_cloud_read_cache()
{
    if (s_read_cache.fd >= 0) {
        close(s_read_cache.fd);
        s_read_cache.fd = -1;
        watch_alarm::AlarmManager::get_instance().finish_activity("cloud_dl");
    }
    s_read_cache.sd.reset();
    s_read_cache.path.clear();
    s_read_cache.name.clear();
    s_read_cache.total = 0;
    s_read_cache.offset = 0;
    s_read_cache.started_us = 0;
    s_read_cache.last_used_us = 0;
}

void maybe_idle_release_cloud_io()
{
    const int64_t now = esp_timer_get_time();
    if (s_read_cache.fd >= 0 && now - s_read_cache.last_used_us >= 4000000LL) {
        close_cloud_read_cache();
    }
    if (s_cloud_boost_until_us > 0 && s_upload.fd < 0 && now >= s_cloud_boost_until_us) {
        s_cloud_boost_until_us = 0;
        media::MusicDownloader::get_instance().set_cloud_transfer_boost(false);
    }
}

bool flush_cloud_upload_stage()
{
    if (s_upload.fd < 0 || s_upload.stage_len == 0) return true;
    const ssize_t w = write(s_upload.fd, s_upload.stage_buf, s_upload.stage_len);
    const bool ok = (w == static_cast<ssize_t>(s_upload.stage_len));
    s_upload.stage_len = 0;
    return ok;
}

void abort_cloud_upload()
{
    const bool had_upload = (s_upload.fd >= 0);
    const std::string failed_name = s_upload.name;
    if (s_upload.fd >= 0) {
        close(s_upload.fd);
        s_upload.fd = -1;
    }
    if (s_upload.stage_buf) {
        heap_caps_free(s_upload.stage_buf);
        s_upload.stage_buf = nullptr;
    }
    if (s_upload.sd && storage::sd_ready() && !s_upload.part.empty()) {
        unlink(s_upload.part.c_str());
    }
    s_upload = {};
    if (s_read_cache.fd < 0) {
        s_cloud_boost_until_us = 0;
        media::MusicDownloader::get_instance().set_cloud_transfer_boost(false);
    }
    if (had_upload) {
        watch_alarm::AlarmManager::get_instance().finish_activity("cloud_up");
        if (!failed_name.empty()) {
            watch_alarm::AlarmManager::get_instance().push_notification("云端上传中断", failed_name, "云端传输");
        }
    }
}

bool normalize_sd_path(const std::string &raw, std::string &out)
{
    return storage::normalize_user_sd_path(raw.empty() ? "/sdcard" : raw, out);
}

bool is_safe_filename(const std::string &name)
{
    if (name.empty() || name.size() > 120) return false;
    std::string path;
    if (!storage::normalize_user_sd_path("/sdcard/" + name, path)) return false;
    for (unsigned char c : name) {
        if (c == '/' || c == '\\' || c < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

bool has_ext_ci(const std::string &name, const char *ext)
{
    const size_t el = std::strlen(ext);
    return name.size() > el && strcasecmp(name.c_str() + name.size() - el, ext) == 0;
}

std::string b64_encode_bytes(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return {};
    const size_t cap = ((len + 2) / 3) * 4 + 4;
    std::string out(cap, '\0');
    size_t olen = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(out.data()), cap, &olen, data, len) != 0) {
        return {};
    }
    out.resize(olen);
    return out;
}

bool b64_decode_bytes(const std::string &b64, std::vector<uint8_t> &out)
{
    if (b64.empty()) {
        out.clear();
        return true;
    }
    size_t olen = 0;
    out.resize((b64.size() * 3) / 4 + 4);
    if (mbedtls_base64_decode(out.data(), out.size(), &olen,
                              reinterpret_cast<const unsigned char *>(b64.data()), b64.size()) != 0) {
        out.clear();
        return false;
    }
    out.resize(olen);
    return true;
}

bool make_album_thumb_jpeg(const std::string &path, std::vector<uint8_t> &out_jpg)
{
    out_jpg.clear();
    constexpr int kTW = 120;
    constexpr int kTH = 120;
    uint16_t *rgb = static_cast<uint16_t *>(heap_caps_malloc(kTW * kTH * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!rgb) return false;

    int ow = 0, oh = 0;
    bool decoded = false;
    if (media_decoder::is_supported_video_file(path.c_str())) {
        decoded = media_decoder::decode_video_first_frame_rgb565(path.c_str(), rgb, kTW, kTH, &ow, &oh);
    } else {
        decoded = hw_jpeg::decode_file_to_rgb565(path.c_str(), 1024 * 1024, rgb, kTW, kTH, &ow, &oh);
    }

    bool ok = false;
    if (decoded && ow > 0 && oh > 0) {
        uint8_t *enc = nullptr;
        size_t enc_sz = 0;
        if (hw_jpeg::encode_rgb565(rgb, ow, oh, 48, &enc, &enc_sz) && enc && enc_sz > 0) {
            out_jpg.assign(enc, enc + enc_sz);
            heap_caps_free(enc);
            ok = true;
        }
    }
    heap_caps_free(rgb);
    return ok;
}
std::atomic<int64_t> s_cam_last_ka_us{0};
std::mutex s_cam_mu;
std::vector<uint8_t> s_cam_pending_jpeg;
TaskHandle_t s_cam_task = nullptr;
uint8_t *s_ws_mask_buf = nullptr;
size_t s_ws_mask_cap = 0;

/* LVGL overlays (always mutated strictly on Display thread) */
lv_obj_t *s_bind_overlay = nullptr;
lv_obj_t *s_bind_cd_lbl = nullptr;
lv_timer_t *s_bind_timer = nullptr;
bool s_bind_was_emote = false;
std::string s_bind_req_id;
int s_bind_remaining = 0;

lv_obj_t *s_guide_overlay = nullptr;
bool s_guide_was_emote = false;

lv_obj_t *s_ota_ready_overlay = nullptr;
bool s_ota_ready_was_emote = false;

lv_obj_t *s_ww_overlay = nullptr;
lv_obj_t *s_ww_status_lbl = nullptr;
lv_obj_t *s_ww_bar = nullptr;
bool s_ww_was_emote = false;
bool s_ww_in_progress_ui = false;

/* Map full-width punctuation absent from embedded font_ui_14/20 to crisp supported glyphs */
std::string sanitize_watch_text(std::string s)
{
    struct Rep { const char *from; const char *to; };
    static constexpr Rep kReps[] = {
        {"，", ", "}, {"。", "."}, {"：", ": "}, {"；", "; "},
        {"（", "("}, {"）", ")"}, {"「", "["}, {"」", "]"},
        {"【", "["}, {"】", "]"}, {"！", "!"}, {"？", "?"},
        {"、", "/"}, {"“", "\""}, {"”", "\""}, {"‘", "'"}, {"’", "'"},
    };
    for (const auto &r : kReps) {
        size_t pos = 0;
        const size_t flen = std::strlen(r.from);
        const size_t tlen = std::strlen(r.to);
        while ((pos = s.find(r.from, pos)) != std::string::npos) {
            s.replace(pos, flen, r.to);
            pos += tlen;
        }
    }
    return s;
}

// Absent (empty), present (bytes), and failed/oversized (nullopt) are distinct.
std::optional<std::string> read_ota_marker(const char *path)
{
    auto *fp = fopen(path, "rb");
    if (!fp) return errno == ENOENT ? std::optional<std::string>{std::string{}} : std::nullopt;
    char data[160];
    const size_t n = fread(data, 1, sizeof(data), fp);
    const bool valid = !ferror(fp) && n > 0 && n < sizeof(data) && feof(fp);
    const bool closed = fclose(fp) == 0;
    if (!valid || !closed) return std::nullopt;
    return std::string(data, n);
}

bool write_ota_marker(const char *path, const std::string &data)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    const bool saved = write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()) && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    // Only unlink the file this call created on the pinned mount.
    if ((!saved || !closed) && storage::sd_ready()) unlink(path);
    return saved && closed;
}

void cleanup_stale_ota_files()
{
    std::lock_guard lock(s_ota_worker_mu);
    if (s_ota_busy.load() || s_ota_installing.load() || s_ww_busy.load()) return;
    storage::SdAccess sd;
    if (!sd) return;
    FILE *applied = fopen(kOtaAppliedPath, "rb");
    if (applied) {
        char digest[65]{};
        const size_t read = fread(digest, 1, sizeof(digest) - 1, applied);
        fclose(applied);
        FILE *flag = fopen(kOtaFlagPath, "rb");
        if (flag) {
            char line[96]{};
            const bool correct_version = fgets(line, sizeof(line), flag) &&
                                         std::string(line) == "version=" + watch_config::firmware_version() + "\n";
            const bool matching_digest = read == 64 && fgets(line, sizeof(line), flag) &&
                                         std::string(line) == "sha256=" + std::string(digest) + "\n";
            fclose(flag);
            esp_app_desc_t staged_app{};
            FILE *package = fopen(kOtaBinPath, "rb");
            const bool matching_build = package &&
                fseek(package, sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), SEEK_SET) == 0 &&
                fread(&staged_app, sizeof(staged_app), 1, package) == 1 &&
                staged_app.magic_word == ESP_APP_DESC_MAGIC_WORD &&
                std::memcmp(staged_app.app_elf_sha256, esp_app_get_description()->app_elf_sha256,
                            sizeof(staged_app.app_elf_sha256)) == 0;
            if (package) fclose(package);
            if (correct_version && matching_digest && matching_build) {
                s_ota_boot_confirmed.store(true);
                s_ota_completed_us.store(esp_timer_get_time());
                watch_alarm::AlarmManager::get_instance().push_notification("升级成功",
                    "VoCat OS v" + watch_config::firmware_version(), "系统更新");
                const auto pending = read_ota_marker(kOtaFlagPath);
                const auto resume = read_ota_marker(kOtaResumePath);
                if (remove(kOtaFlagPath) == 0) {
                    if (pending && resume && *pending == *resume) remove(kOtaResumePath);
                    remove(kOtaAppliedPath);
                    remove(kOtaBinPath);
                    rmdir(kOtaDir);
                }
            }
        }
    }
    // Other completed or partial downloads may still be reusable. Do not purge by filename.
}

void enqueue_tx(const std::string &json)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (!owner_session_locked()) return;
    if (s_tx_queue.size() < 24) {
        s_tx_queue.push_back(json);
    } else {
        ESP_LOGW(TAG, "Cloud event queue full, dropping event");
    }
}

std::string json_to_string_free(cJSON *obj)
{
    if (!obj) return "{}";
    char *raw = cJSON_PrintUnformatted(obj);
    std::string out = raw ? std::string(raw) : "{}";
    if (raw) cJSON_free(raw);
    cJSON_Delete(obj);
    return out;
}

cJSON *build_telemetry_json(bool include_details, bool handshake = false)
{
    cJSON *t = cJSON_CreateObject();
    const auto cfg = watch_config::get();
    const auto batt = battery::get();
    const auto dev_id = watch_config::permanent_device_id();
    const auto fw_ver = watch_config::firmware_version();

    cJSON_AddStringToObject(t, "device_id", dev_id.c_str());
    cJSON_AddStringToObject(t, "fw_version", fw_ver.c_str());
    static const std::string boot_id = [] {
        char hex[17];
        snprintf(hex, sizeof(hex), "%08lx%08lx", static_cast<unsigned long>(esp_random()),
                 static_cast<unsigned long>(esp_random()));
        return std::string(hex);
    }();
    static const std::string build_id = [] {
        const auto *app = esp_app_get_description();
        char hex[17]{};
        if (app) {
            for (size_t i = 0; i < 8; ++i) snprintf(hex + i * 2, 3, "%02x", app->app_elf_sha256[i]);
        }
        return std::string(hex);
    }();
    cJSON_AddStringToObject(t, "boot_id", boot_id.c_str());
    cJSON_AddStringToObject(t, "build_id", build_id.c_str());
    cJSON_AddNumberToObject(t, "reset_reason", esp_reset_reason());
    cJSON_AddBoolToObject(t, "ota_applied", s_ota_boot_confirmed.load());
    cJSON_AddStringToObject(t, "ota_layout", watch_ota::has_expanded_layout() ? "s31-expanded-v1" : "s31-legacy-v1");
    cJSON_AddBoolToObject(t, "doodle_mail", true);
    if (handshake) return t; // Only capabilities/boot facts until the server confirms ownership.
    cJSON_AddBoolToObject(t, "monitor_auto_open", cfg.monitor_auto_open);
    cJSON_AddBoolToObject(t, "remote_monitor_allowed", cfg.remote_monitor_allowed && !s_monitor_blocked.load());
    cJSON_AddNumberToObject(t, "default_music_app", static_cast<uint8_t>(cfg.default_music_app));
    cJSON_AddBoolToObject(t, "netease_high_quality", cfg.netease_high_quality);
    cJSON_AddNumberToObject(t, "ui_theme", cfg.ui_theme);
    cJSON_AddStringToObject(t, "wheel_title", cfg.wheel_title.c_str());
    cJSON_AddStringToObject(t, "wheel_options", cfg.wheel_options.c_str());
    cJSON_AddItemToObject(t, "game_stats", watch_game::to_json());
    cJSON_AddNumberToObject(t, "config_revision", cfg.revision);
    cJSON_AddStringToObject(t, "ota_channel", cfg.ota_channel.c_str());
    cJSON_AddNumberToObject(t, "battery_pct", batt.valid ? batt.percent : -1);
    cJSON_AddBoolToObject(t, "charging", batt.valid && batt.charging);

    const uint32_t psram_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    const uint32_t sram_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024;
    cJSON_AddNumberToObject(t, "psram_free_kb", psram_kb);
    cJSON_AddNumberToObject(t, "sram_free_kb", sram_kb);

    const bool sd_ok = storage::sd_ready();
    const auto sd_d = storage::sd_diag();
    cJSON_AddBoolToObject(t, "sd_ready", sd_ok);
    cJSON_AddNumberToObject(t, "sd_free_mb", sd_ok ? (storage::free_kb() / 1024) : 0);
    cJSON_AddNumberToObject(t, "sd_total_mb", sd_ok ? (storage::total_kb() / 1024) : 0);
    cJSON_AddStringToObject(t, "sd_state", sd_d.state);
    cJSON_AddNumberToObject(t, "sd_err", sd_d.last_err);
    cJSON_AddStringToObject(t, "sd_err_name", sd_d.last_err_name);
    cJSON_AddNumberToObject(t, "sd_freq_khz", sd_d.freq_khz);
    cJSON_AddNumberToObject(t, "sd_mount_fails", sd_d.mount_fails);
    cJSON_AddNumberToObject(t, "sd_disconnects", sd_d.disconnects);

    const auto &crash = netease_trace::boot_crash_summary();
    if (crash.valid) {
        cJSON *cr = cJSON_AddObjectToObject(t, "last_crash");
        if (cr) {
            cJSON_AddNumberToObject(cr, "reason", crash.reset_reason);
            if (crash.prev_build[0]) cJSON_AddStringToObject(cr, "prev_build", crash.prev_build);
            if (crash.has_panic) {
                char hex[20];
                cJSON_AddNumberToObject(cr, "core", crash.core);
                cJSON_AddNumberToObject(cr, "exc", crash.exception);
                snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(crash.pc));
                cJSON_AddStringToObject(cr, "pc", hex);
                snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(crash.ra));
                cJSON_AddStringToObject(cr, "ra", hex);
                snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(crash.sp));
                cJSON_AddStringToObject(cr, "sp", hex);
                snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(crash.cause));
                cJSON_AddStringToObject(cr, "cause", hex);
                snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(crash.value));
                cJSON_AddStringToObject(cr, "val", hex);
                if (crash.task[0]) cJSON_AddStringToObject(cr, "task", crash.task);
                if (crash.cause == 5 || crash.cause == 7 || crash.l1_fail || crash.l2_fail) {
                    char mf[96];
                    snprintf(mf, sizeof(mf), "to=%08lx l1=%08lx d=%08lx l2=%08lx/%08lx",
                             static_cast<unsigned long>(crash.core_timeout),
                             static_cast<unsigned long>(crash.l1_fail),
                             static_cast<unsigned long>(crash.l1_data_addr),
                             static_cast<unsigned long>(crash.l2_fail),
                             static_cast<unsigned long>(crash.l2_addr));
                    cJSON_AddStringToObject(cr, "mem_fault", mf);
                }
                if (crash.stack_pc_count > 0) {
                    cJSON *pcs = cJSON_AddArrayToObject(cr, "stack_pc");
                    for (size_t i = 0; i < crash.stack_pc_count; ++i) {
                        snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(crash.stack_pc[i]));
                        cJSON_AddItemToArray(pcs, cJSON_CreateString(hex));
                    }
                }
            }
            if (crash.recent_steps[0]) cJSON_AddStringToObject(cr, "steps", crash.recent_steps);
        }
    }

    const std::string ip = web::WebConsole::current_ip();
    cJSON_AddStringToObject(t, "ip", ip.c_str());

    wifi_ap_record_t ap{};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddStringToObject(t, "ssid", reinterpret_cast<const char *>(ap.ssid));
    } else {
        cJSON_AddStringToObject(t, "ssid", "");
    }

    cJSON_AddNumberToObject(t, "volume", GeneralServices::get_instance().user_volume(60));
    cJSON_AddBoolToObject(t, "muted", GeneralServices::get_instance().is_muted());

    const auto ww = watch_audio::wake_model::cached_info();
    cJSON_AddBoolToObject(t, "wake_word_ota", true);
    cJSON_AddBoolToObject(t, "wake_word_valid", ww.valid);
    cJSON *ww_models = cJSON_AddArrayToObject(t, "wake_word_models");
    for (const auto &m : ww.models) cJSON_AddItemToArray(ww_models, cJSON_CreateString(m.c_str()));
    cJSON *ww_words = cJSON_AddArrayToObject(t, "wake_words");
    for (const auto &w : ww.words) cJSON_AddItemToArray(ww_words, cJSON_CreateString(w.c_str()));

    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    cJSON_AddStringToObject(t, "music_title", msnap.title.c_str());
    const char *mstate = "idle";
    if (msnap.state == media::PlayStatus::Playing) mstate = "playing";
    else if (msnap.state == media::PlayStatus::Paused) mstate = "paused";
    else if (msnap.state == media::PlayStatus::Buffering) mstate = "buffering";
    cJSON_AddStringToObject(t, "music_state", mstate);

    if (include_details) {
        auto &ws = watch_weather::WeatherService::get_instance();
        const auto cities = ws.cities();
        cJSON *arr = cJSON_AddArrayToObject(t, "weather_cities");
        for (const auto &c : cities) {
            cJSON *co = cJSON_CreateObject();
            cJSON_AddStringToObject(co, "name", c.name.c_str());
            cJSON_AddNumberToObject(co, "lon", c.lon);
            cJSON_AddNumberToObject(co, "lat", c.lat);
            if (c.has_cache) {
                cJSON_AddNumberToObject(co, "temp", c.cached_temp);
            }
            cJSON_AddItemToArray(arr, co);
        }
        cJSON_AddNumberToObject(t, "weather_active_idx", ws.active_city_index());
        cJSON_AddBoolToObject(t, "has_caiyun_token", watch_config::has_caiyun_token());
        cJSON_AddBoolToObject(t, "has_music_key", watch_config::has_music_api_key());
    }
    return t;
}

/* ================= LVGL OVERLAYS (embedded-screen-ui compliant) ================= */
void hide_guide_overlay_on_ui()
{
    if (s_guide_overlay) {
        lv_obj_delete(s_guide_overlay);
        s_guide_overlay = nullptr;
    }
    if (s_guide_was_emote) {
        s_guide_was_emote = false;
        if (!s_bind_overlay && !s_ota_ready_overlay && !s_ww_overlay) {
            Display::get_instance().force_lvgl_overlay(false);
        }
    }
}

void hide_ota_ready_overlay_on_ui()
{
    if (s_ota_ready_overlay) {
        lv_obj_delete(s_ota_ready_overlay);
        s_ota_ready_overlay = nullptr;
    }
    if (s_ota_ready_was_emote) {
        s_ota_ready_was_emote = false;
        if (!s_bind_overlay && !s_guide_overlay && !s_ww_overlay) {
            Display::get_instance().force_lvgl_overlay(false);
        }
    }
}

void hide_ww_overlay_on_ui()
{
    if (s_ww_overlay) {
        lv_obj_delete(s_ww_overlay);
        s_ww_overlay = nullptr;
        s_ww_status_lbl = nullptr;
        s_ww_bar = nullptr;
    }
    s_ww_in_progress_ui = false;
    if (s_ww_was_emote) {
        s_ww_was_emote = false;
        if (!s_bind_overlay && !s_guide_overlay && !s_ota_ready_overlay) {
            Display::get_instance().force_lvgl_overlay(false);
        }
    }
}

void hide_bind_overlay_on_ui()
{
    if (s_bind_timer) {
        lv_timer_delete(s_bind_timer);
        s_bind_timer = nullptr;
    }
    if (s_bind_overlay) {
        lv_obj_delete(s_bind_overlay);
        s_bind_overlay = nullptr;
        s_bind_cd_lbl = nullptr;
    }
    s_bind_req_id.clear();
    if (s_bind_was_emote) {
        s_bind_was_emote = false;
        if (!s_guide_overlay && !s_ota_ready_overlay && !s_ww_overlay) {
            Display::get_instance().force_lvgl_overlay(false);
        }
    }
}

void emit_wake_word_progress(const char *stage, int pct, const std::string &msg,
                             const std::string &from_label = {}, const std::string &to_label = {})
{
    const bool busy = stage && (std::strcmp(stage, "downloading") == 0 ||
                                std::strcmp(stage, "verifying") == 0 ||
                                std::strcmp(stage, "flashing") == 0 ||
                                std::strcmp(stage, "rebooting") == 0);
    status_led::set(status_led::Source::SystemUpdating, busy);
    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "type", "wake_word_progress");
    cJSON_AddStringToObject(ev, "stage", stage);
    cJSON_AddNumberToObject(ev, "pct", pct);
    cJSON_AddStringToObject(ev, "msg", msg.c_str());
    if (!from_label.empty()) cJSON_AddStringToObject(ev, "from_label", from_label.c_str());
    if (!to_label.empty()) cJSON_AddStringToObject(ev, "to_label", to_label.c_str());
    enqueue_tx(json_to_string_free(ev));
}

std::string sanitize_wake_display(std::string s)
{
    s = sanitize_watch_text(std::move(s));
    struct Rep { const char *from; const char *to; };
    static constexpr Rep kMissing[] = {
        {"嗨，", "Hi "}, {"嗨", "Hi "}, {"鑫", "Xin"}, {"珈", "Jia"}, {"こんにちは", "Konnichiwa"},
    };
    for (const auto &r : kMissing) {
        size_t pos = 0;
        const size_t flen = std::strlen(r.from);
        const size_t tlen = std::strlen(r.to);
        while ((pos = s.find(r.from, pos)) != std::string::npos) {
            s.replace(pos, flen, r.to);
            pos += tlen;
        }
    }
    return s;
}

void confirm_requested_wake_word(uint32_t revision);
void cancel_requested_wake_word(uint32_t revision);

void show_wake_word_progress_ui(const std::string &to_label, const std::string &status, int pct)
{
    Display::get_instance().wake_screen("wake_word_ui");
    const std::string safe_to = sanitize_wake_display(to_label);
    const std::string safe_st = sanitize_wake_display(status);
    Display::get_instance().send_display_task([safe_to, safe_st, pct]() {
        if (!s_ww_overlay || !s_ww_in_progress_ui) {
            hide_guide_overlay_on_ui();
            hide_ota_ready_overlay_on_ui();
            hide_ww_overlay_on_ui();
            const bool on_emote = (Display::get_instance().current_screen_name() ==
                                   BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
            s_ww_was_emote = on_emote;
            if (on_emote) Display::get_instance().force_lvgl_overlay(true);
            lv_obj_t *top = lv_layer_top();
            if (!top) return;
            const auto &t = watch_ui::theme();
            s_ww_overlay = lv_obj_create(top);
            lv_obj_remove_style_all(s_ww_overlay);
            lv_obj_set_size(s_ww_overlay, 360, 360);
            lv_obj_set_pos(s_ww_overlay, 0, 0);
            watch_ui::apply_screen_bg(s_ww_overlay);
            lv_obj_add_flag(s_ww_overlay, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(s_ww_overlay, LV_OBJ_FLAG_SCROLLABLE);
            s_ww_in_progress_ui = true;

            lv_obj_t *pill = lv_obj_create(s_ww_overlay);
            lv_obj_remove_style_all(pill);
            lv_obj_set_size(pill, 148, 30);
            lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(pill, lv_color_hex(t.accent), 0);
            lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
            lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 44);
            lv_obj_t *pl = lv_label_create(pill);
            lv_obj_set_style_text_font(pl, &font_ui_14, 0);
            lv_obj_set_style_text_color(pl, lv_color_hex(t.accent_fg), 0);
            lv_label_set_text(pl, "正在更换唤醒词");
            lv_obj_center(pl);

            lv_obj_t *to_lbl = lv_label_create(s_ww_overlay);
            lv_obj_set_width(to_lbl, 250);
            lv_label_set_long_mode(to_lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(to_lbl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(to_lbl, &font_ui_20, 0);
            lv_obj_set_style_text_color(to_lbl, lv_color_hex(t.text), 0);
            lv_label_set_text(to_lbl, safe_to.c_str());
            lv_obj_align(to_lbl, LV_ALIGN_TOP_MID, 0, 96);

            s_ww_bar = lv_bar_create(s_ww_overlay);
            lv_obj_set_size(s_ww_bar, 224, 12);
            lv_obj_align(s_ww_bar, LV_ALIGN_TOP_MID, 0, 166);
            lv_bar_set_range(s_ww_bar, 0, 100);
            lv_obj_set_style_radius(s_ww_bar, 6, LV_PART_MAIN);
            lv_obj_set_style_radius(s_ww_bar, 6, LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(s_ww_bar, lv_color_hex(t.surface), LV_PART_MAIN);
            lv_obj_set_style_bg_color(s_ww_bar, lv_color_hex(t.accent), LV_PART_INDICATOR);

            s_ww_status_lbl = lv_label_create(s_ww_overlay);
            lv_obj_set_width(s_ww_status_lbl, 240);
            lv_label_set_long_mode(s_ww_status_lbl, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_align(s_ww_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(s_ww_status_lbl, &font_ui_14, 0);
            lv_obj_set_style_text_color(s_ww_status_lbl, lv_color_hex(t.text_sub), 0);
            lv_obj_align(s_ww_status_lbl, LV_ALIGN_TOP_MID, 0, 198);

            lv_obj_t *hint = lv_label_create(s_ww_overlay);
            lv_obj_set_style_text_font(hint, &font_ui_14, 0);
            lv_obj_set_style_text_color(hint, lv_color_hex(t.text_sub), 0);
            lv_label_set_text(hint, "请保持供电, 勿强制断电");
            lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 260);
        }
        if (s_ww_status_lbl) lv_label_set_text(s_ww_status_lbl, safe_st.c_str());
        if (s_ww_bar) lv_bar_set_value(s_ww_bar, std::clamp(pct, 0, 100), LV_ANIM_OFF);
    });
}

void show_wake_word_modal(const std::string &from_label, const std::string &to_label, size_t bytes, uint32_t revision)
{
    Display::get_instance().wake_screen("wake_word_modal");
    const std::string safe_from = sanitize_wake_display(from_label.empty() ? "你好小智" : from_label);
    const std::string safe_to = sanitize_wake_display(to_label);
    Display::get_instance().send_display_task([safe_from, safe_to, bytes, revision]() {
        {
            std::lock_guard state(s_mu);
            if (revision != s_ww_request_rev || !s_snap.bound || s_pending_unbind.load() >= 0 ||
                esp_timer_get_time() >= s_requested_ww_expires_us) return;
        }
        if (watch_intercom::foreground_call() || s_bind_overlay || s_ww_busy.load()) return;
        hide_guide_overlay_on_ui();
        hide_ota_ready_overlay_on_ui();
        hide_ww_overlay_on_ui();

        const bool on_emote = (Display::get_instance().current_screen_name() ==
                               BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
        s_ww_was_emote = on_emote;
        if (on_emote) Display::get_instance().force_lvgl_overlay(true);

        lv_obj_t *top = lv_layer_top();
        if (!top) return;

        const auto &t = watch_ui::theme();
        s_ww_overlay = lv_obj_create(top);
        lv_obj_remove_style_all(s_ww_overlay);
        lv_obj_set_size(s_ww_overlay, 360, 360);
        lv_obj_set_pos(s_ww_overlay, 0, 0);
        watch_ui::apply_screen_bg(s_ww_overlay);
        lv_obj_add_flag(s_ww_overlay, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_ww_overlay, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *pill = lv_obj_create(s_ww_overlay);
        lv_obj_remove_style_all(pill);
        lv_obj_set_size(pill, 140, 30);
        lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(pill, lv_color_hex(t.accent), 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
        lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 30);
        lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *pl = lv_label_create(pill);
        lv_obj_set_style_text_font(pl, &font_ui_14, 0);
        lv_obj_set_style_text_color(pl, lv_color_hex(t.accent_fg), 0);
        lv_label_set_text(pl, "更换唤醒词");
        lv_obj_center(pl);

        lv_obj_t *card = lv_obj_create(s_ww_overlay);
        lv_obj_remove_style_all(card);
        watch_ui::apply_theme_card(card, true, 20);
        lv_obj_set_size(card, 248, 128);
        lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 74);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *from_lbl = lv_label_create(card);
        lv_obj_set_width(from_lbl, 224);
        lv_label_set_long_mode(from_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(from_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(from_lbl, &font_ui_14, 0);
        lv_obj_set_style_text_color(from_lbl, lv_color_hex(t.text_sub), 0);
        std::string ftxt = "当前: " + safe_from;
        lv_label_set_text(from_lbl, ftxt.c_str());
        lv_obj_align(from_lbl, LV_ALIGN_TOP_MID, 0, 12);

        lv_obj_t *arrow_lbl = lv_label_create(card);
        lv_obj_set_style_text_font(arrow_lbl, &font_ui_14, 0);
        lv_obj_set_style_text_color(arrow_lbl, lv_color_hex(t.accent), 0);
        lv_label_set_text(arrow_lbl, "更换为");
        lv_obj_align(arrow_lbl, LV_ALIGN_TOP_MID, 0, 36);

        lv_obj_t *to_lbl = lv_label_create(card);
        lv_obj_set_width(to_lbl, 228);
        lv_label_set_long_mode(to_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(to_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(to_lbl, &font_ui_20, 0);
        lv_obj_set_style_text_color(to_lbl, lv_color_hex(t.text), 0);
        lv_label_set_text(to_lbl, safe_to.c_str());
        lv_obj_align(to_lbl, LV_ALIGN_TOP_MID, 0, 58);

        lv_obj_t *meta_lbl = lv_label_create(card);
        lv_obj_set_style_text_font(meta_lbl, &font_ui_14, 0);
        lv_obj_set_style_text_color(meta_lbl, lv_color_hex(t.text_sub), 0);
        char mbuf[64];
        snprintf(mbuf, sizeof(mbuf), "约 %.0f KB · 写入后自动重启", static_cast<double>(bytes) / 1024.0);
        lv_label_set_text(meta_lbl, mbuf);
        lv_obj_align(meta_lbl, LV_ALIGN_BOTTOM_MID, 0, -10);

        auto make_btn = [&](int x, const char *label, uint32_t bg, uint32_t fg, bool confirm) {
            lv_obj_t *b = lv_obj_create(s_ww_overlay);
            lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<uintptr_t>(revision)));
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, 114, 52);
            lv_obj_set_pos(b, x, 222);
            lv_obj_set_style_radius(b, 26, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(t.surface_press), LV_STATE_PRESSED);
            lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_t *l = lv_label_create(b);
            lv_obj_set_style_text_font(l, &font_ui_20, 0);
            lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
            lv_label_set_text(l, label);
            lv_obj_center(l);
            lv_obj_add_event_cb(b, [](lv_event_t *e) {
                const auto token = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_current_target(e)))));
                const bool go = (lv_event_get_user_data(e) != nullptr);
                if (go) {
                    confirm_requested_wake_word(token);
                } else {
                    hide_ww_overlay_on_ui();
                    cancel_requested_wake_word(token);
                }
            }, LV_EVENT_CLICKED, confirm ? reinterpret_cast<void *>(1) : nullptr);
        };
        make_btn(58, "稍后", t.surface, t.text, false);
        make_btn(188, "立即更换", t.success, 0x041A0C, true);
    });
}

void show_ota_ready_modal(const std::string &ver, size_t bytes, bool request = false, uint32_t revision = 0)
{
    Display::get_instance().send_display_task([ver, bytes, request, revision]() {
        if (request) {
            std::lock_guard state(s_mu);
            if (revision != s_ota_request_rev) return;
        }
        if (watch_intercom::foreground_call() ||
            (request && CloudClient::get_instance().snapshot().ota_requested_version != ver)) return;
        hide_guide_overlay_on_ui();
        hide_ota_ready_overlay_on_ui();
        if (s_bind_overlay) return; /* Do not clobber active bind modal */

        const bool on_emote = (Display::get_instance().current_screen_name() ==
                               BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
        s_ota_ready_was_emote = on_emote;
        if (on_emote) {
            Display::get_instance().force_lvgl_overlay(true);
        }

        lv_obj_t *top = lv_layer_top();
        if (!top) return;

        const auto &t = watch_ui::theme();
        s_ota_ready_overlay = lv_obj_create(top);
        lv_obj_remove_style_all(s_ota_ready_overlay);
        lv_obj_set_size(s_ota_ready_overlay, 360, 360);
        lv_obj_set_pos(s_ota_ready_overlay, 0, 0);
        watch_ui::apply_screen_bg(s_ota_ready_overlay);
        lv_obj_add_flag(s_ota_ready_overlay, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_ota_ready_overlay, LV_OBJ_FLAG_SCROLLABLE);

        /* Top solid success pill (ZERO hollow outline) */
        lv_obj_t *pill = lv_obj_create(s_ota_ready_overlay);
        lv_obj_remove_style_all(pill);
        lv_obj_set_size(pill, 148, 30);
        lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(pill, lv_color_hex(request ? t.surface_hi : t.success), 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
        lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 32);
        lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *pl = lv_label_create(pill);
        lv_obj_set_style_text_font(pl, &font_ui_14, 0);
        lv_obj_set_style_text_color(pl, lv_color_hex(request ? t.text : 0x041A0C), 0);
        lv_label_set_text(pl, request ? "系统更新" : "可以安装");
        lv_obj_center(pl);

        lv_obj_t *ver_lbl = lv_label_create(s_ota_ready_overlay);
        lv_obj_set_style_text_font(ver_lbl, &font_ui_20, 0);
        lv_obj_set_style_text_color(ver_lbl, lv_color_hex(t.text), 0);
        lv_obj_set_width(ver_lbl, 236);
        lv_obj_set_height(ver_lbl, lv_font_get_line_height(&font_ui_20));
        lv_label_set_long_mode(ver_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(ver_lbl, LV_TEXT_ALIGN_CENTER, 0);
        std::string vtxt = "v" + ver;
        lv_label_set_text(ver_lbl, vtxt.c_str());
        lv_obj_align(ver_lbl, LV_ALIGN_TOP_MID, 0, 74);

        lv_obj_t *card = lv_obj_create(s_ota_ready_overlay);
        lv_obj_remove_style_all(card);
        watch_ui::apply_theme_card(card, true, 20);
        lv_obj_set_size(card, 236, 92);
        lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 115);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *desc = lv_label_create(card);
        lv_obj_set_width(desc, 214);
        lv_label_set_long_mode(desc, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(desc, &font_ui_14, 0);
        lv_obj_set_style_text_color(desc, lv_color_hex(t.text_sub), 0);
        char dbuf[196];
        if (request) {
            snprintf(dbuf, sizeof(dbuf), "当前 v%s\n固件大小 %.1f MiB\n下载完成后确认安装",
                     watch_config::firmware_version().c_str(), static_cast<double>(bytes) / 1048576.0);
        } else {
            snprintf(dbuf, sizeof(dbuf), "已下载并校验 %.1f MiB\n重启后将熄屏安装\n请保持供电",
                     static_cast<double>(bytes) / 1048576.0);
        }
        lv_label_set_text(desc, dbuf);
        lv_obj_center(desc);

        auto make_btn = [&](int x, const char *label, uint32_t bg, uint32_t fg, int action) {
            lv_obj_t *b = lv_obj_create(s_ota_ready_overlay);
            lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<uintptr_t>(revision)));
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, 114, 52);
            lv_obj_set_pos(b, x, 222);
            lv_obj_set_style_radius(b, 26, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(t.surface_press), LV_STATE_PRESSED);
            lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_t *l = lv_label_create(b);
            lv_obj_set_style_text_font(l, &font_ui_20, 0);
            lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
            lv_label_set_text(l, label);
            lv_obj_center(l);
            lv_obj_add_event_cb(b, [](lv_event_t *e) {
                const auto token = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_current_target(e)))));
                const auto action = reinterpret_cast<uintptr_t>(lv_event_get_user_data(e));
                hide_ota_ready_overlay_on_ui();
                if (action == 1) {
                    CloudClient::get_instance().confirm_and_install_ota();
                } else if (action == 2) {
                    CloudClient::get_instance().confirm_requested_ota(token);
                }
            }, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<uintptr_t>(action)));
        };
        make_btn(58, "稍后", t.surface, t.text, 0);
        make_btn(188, request ? "开始下载" : "重启安装", request ? t.accent : t.success,
                 request ? t.accent_fg : 0x041A0C, request ? 2 : 1);
    });
}

void send_bind_reply(const std::string &req_id, bool approved)
{
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "type", "bind_reply");
    cJSON_AddStringToObject(msg, "req_id", req_id.c_str());
    cJSON_AddBoolToObject(msg, "approved", approved);
    auto reply = json_to_string_free(msg);
    std::lock_guard<std::mutex> lock(s_mu);
    if (req_id == s_bind_pending_id) s_bind_reply = std::move(reply);
}

void show_bind_confirm_overlay(const std::string &req_id, const std::string &username,
                               const std::string &code, int expires_in, bool reclaim)
{
    Display::get_instance().send_display_task([req_id, username, code, expires_in, reclaim]() {
        {
            std::lock_guard<std::mutex> lock(s_mu);
            if (s_bind_pending_id != req_id) return;
        }
        hide_guide_overlay_on_ui();
        hide_bind_overlay_on_ui();

        const bool on_emote = (Display::get_instance().current_screen_name() ==
                               BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
        s_bind_was_emote = on_emote;
        if (on_emote) {
            Display::get_instance().force_lvgl_overlay(true);
        }

        lv_obj_t *top = lv_layer_top();
        if (!top) return;

        const auto &t = watch_ui::theme();
        s_bind_req_id = req_id;
        s_bind_remaining = std::clamp(expires_in, 10, 120);

        s_bind_overlay = lv_obj_create(top);
        lv_obj_remove_style_all(s_bind_overlay);
        lv_obj_set_size(s_bind_overlay, 360, 360);
        lv_obj_set_pos(s_bind_overlay, 0, 0);
        watch_ui::apply_screen_bg(s_bind_overlay);
        lv_obj_add_flag(s_bind_overlay, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_bind_overlay, LV_OBJ_FLAG_SCROLLABLE);

        /* Top pill strictly inside W_safe(34)=168px */
        lv_obj_t *pill = lv_obj_create(s_bind_overlay);
        watch_ui::apply_theme_card(pill, true);
        lv_obj_set_size(pill, 160, 30);
        lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
        lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 26);
        lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *pt = lv_label_create(pill);
        lv_obj_set_style_text_font(pt, &font_ui_14, 0);
        lv_obj_set_style_text_color(pt, lv_color_hex(t.accent), 0);
        lv_label_set_text(pt, reclaim ? "重新认领设备" : "云端绑定请求");
        lv_obj_center(pt);

        /* Requesting username */
        lv_obj_t *user_lbl = lv_label_create(s_bind_overlay);
        lv_obj_set_width(user_lbl, 250);
        lv_label_set_long_mode(user_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(user_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(user_lbl, &font_ui_20, 0);
        lv_obj_set_style_text_color(user_lbl, lv_color_hex(t.text), 0);
        std::string utxt = "账号: " + username;
        lv_label_set_text(user_lbl, utxt.c_str());
        lv_obj_align(user_lbl, LV_ALIGN_TOP_MID, 0, 68);

        /* 4-digit confirm code SOLID accent card (ZERO wireframe border!) */
        lv_obj_t *code_card = lv_obj_create(s_bind_overlay);
        lv_obj_remove_style_all(code_card);
        watch_ui::apply_solid_accent_card(code_card, false, 20);
        lv_obj_set_size(code_card, 196, 68);
        lv_obj_align(code_card, LV_ALIGN_TOP_MID, 0, 106);
        lv_obj_remove_flag(code_card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *code_lbl = lv_label_create(code_card);
        lv_obj_set_style_text_font(code_lbl, &font_ui_28, 0);
        lv_obj_set_style_text_color(code_lbl, lv_color_hex(t.accent_fg), 0);
        lv_label_set_text(code_lbl, code.c_str());
        lv_obj_align(code_lbl, LV_ALIGN_TOP_MID, 0, 6);

        lv_obj_t *hint_lbl = lv_label_create(code_card);
        lv_obj_set_style_text_font(hint_lbl, &font_ui_14, 0);
        lv_obj_set_style_text_color(hint_lbl, lv_color_hex(t.accent_fg), 0);
        lv_obj_set_style_text_opa(hint_lbl, LV_OPA_80, 0);
        lv_label_set_text(hint_lbl, "请核对网页确认码");
        lv_obj_align(hint_lbl, LV_ALIGN_BOTTOM_MID, 0, -5);

        /* Countdown */
        s_bind_cd_lbl = lv_label_create(s_bind_overlay);
        lv_obj_set_style_text_font(s_bind_cd_lbl, &font_ui_14, 0);
        lv_obj_set_style_text_color(s_bind_cd_lbl, lv_color_hex(t.text_sub), 0);
        char cdbuf[48];
        snprintf(cdbuf, sizeof(cdbuf), "剩余 %d 秒自动拒绝", s_bind_remaining);
        lv_label_set_text(s_bind_cd_lbl, cdbuf);
        lv_obj_align(s_bind_cd_lbl, LV_ALIGN_TOP_MID, 0, 184);

        /* Dual thumb-friendly buttons (54px tall, 114px wide each, total 244px <= W_safe(272)=276px) */
        auto make_btn = [&](int x, const char *label, uint32_t bg, uint32_t fg, bool approve) {
            lv_obj_t *b = lv_obj_create(s_bind_overlay);
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, 114, 54);
            lv_obj_set_pos(b, x, 218);
            lv_obj_set_style_radius(b, 27, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
            lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(t.surface_press), LV_STATE_PRESSED);
            lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_t *l = lv_label_create(b);
            lv_obj_set_style_text_font(l, &font_ui_20, 0);
            lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
            lv_label_set_text(l, label);
            lv_obj_center(l);
            lv_obj_add_event_cb(b, [](lv_event_t *e) {
                const bool ok = (lv_event_get_user_data(e) != nullptr);
                const std::string rid = s_bind_req_id;
                hide_bind_overlay_on_ui();
                if (!rid.empty()) {
                    send_bind_reply(rid, ok);
                }
            }, LV_EVENT_CLICKED, approve ? reinterpret_cast<void *>(1) : nullptr);
        };

        make_btn(58, "拒绝", t.surface, t.text, false);
        make_btn(188, reclaim ? "确认认领" : "确认绑定", t.accent, t.accent_fg, true);

        s_bind_timer = lv_timer_create([](lv_timer_t *) {
            if (!s_bind_overlay) return;
            s_bind_remaining--;
            if (s_bind_remaining <= 0) {
                const std::string rid = s_bind_req_id;
                hide_bind_overlay_on_ui();
                if (!rid.empty()) send_bind_reply(rid, false);
                return;
            }
            if (s_bind_cd_lbl) {
                char buf[48];
                snprintf(buf, sizeof(buf), "剩余 %d 秒自动拒绝", s_bind_remaining);
                lv_label_set_text(s_bind_cd_lbl, buf);
            }
        }, 1000, nullptr);
    });
}

void maybe_show_first_boot_guide()
{
    if (s_guide_shown_boot.load() || WifiProvisioning::get_instance().setup_open()) return;
    const auto cfg = watch_config::get();
    if (cfg.cloud_guide_seen) return;

    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.bound) return;
    }

    Display::get_instance().send_display_task([]() {
        if (s_bind_overlay || s_guide_overlay || watch_intercom::foreground_call() ||
            WifiProvisioning::get_instance().setup_open() ||
            Display::get_instance().current_screen_name() != "Emote" ||
            CloudClient::get_instance().snapshot().bound ||
            s_guide_shown_boot.exchange(true)) return;
        const bool on_emote = (Display::get_instance().current_screen_name() ==
                               BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
        s_guide_was_emote = on_emote;
        if (on_emote) {
            Display::get_instance().force_lvgl_overlay(true);
        }

        lv_obj_t *top = lv_layer_top();
        if (!top) return;

        const auto &t = watch_ui::theme();
        s_guide_overlay = lv_obj_create(top);
        lv_obj_remove_style_all(s_guide_overlay);
        lv_obj_set_size(s_guide_overlay, 360, 360);
        lv_obj_set_pos(s_guide_overlay, 0, 0);
        watch_ui::apply_screen_bg(s_guide_overlay);
        lv_obj_add_flag(s_guide_overlay, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_guide_overlay, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *title = lv_label_create(s_guide_overlay);
        lv_obj_set_style_text_font(title, &font_ui_20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(t.text), 0);
        lv_label_set_text(title, "绑定云端总控");
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 36);

        lv_obj_t *sub = lv_label_create(s_guide_overlay);
        lv_obj_set_width(sub, 250);
        lv_label_set_long_mode(sub, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(sub, &font_ui_14, 0);
        lv_obj_set_style_text_color(sub, lv_color_hex(t.text_sub), 0);
        lv_label_set_text(sub, "vocat.yqreal.top/console\n登录后添加下方设备号");
        lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 70);

        /* SOLID Accent Hero Device-ID Card (ZERO wireframe green border!) */
        lv_obj_t *id_card = lv_obj_create(s_guide_overlay);
        lv_obj_remove_style_all(id_card);
        watch_ui::apply_theme_card(id_card, false, 20);
        lv_obj_set_size(id_card, 248, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_ver(id_card, 14, 0);
        lv_obj_set_style_pad_hor(id_card, 14, 0);
        lv_obj_set_flex_flow(id_card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(id_card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_gap(id_card, 10, 0);
        lv_obj_align(id_card, LV_ALIGN_TOP_MID, 0, 114);
        lv_obj_remove_flag(id_card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *id_cap = lv_label_create(id_card);
        lv_obj_set_style_text_font(id_cap, &font_ui_14, 0);
        lv_obj_set_style_text_color(id_cap, lv_color_hex(t.text_sub), 0);
        lv_obj_set_style_text_opa(id_cap, LV_OPA_80, 0);
        lv_label_set_text(id_cap, "设备号");

        lv_obj_t *id_val = lv_label_create(id_card);
        lv_obj_set_style_text_font(id_val, &font_ui_20, 0);
        lv_obj_set_style_text_color(id_val, lv_color_hex(t.text), 0);
        const std::string dev_id = watch_config::permanent_device_id();
        lv_label_set_text(id_val, dev_id.c_str());

        lv_obj_t *note = lv_label_create(s_guide_overlay);
        lv_obj_set_style_text_font(note, &font_ui_14, 0);
        lv_obj_set_style_text_color(note, lv_color_hex(t.text_sub), 0);
        lv_label_set_text(note, "稍后可在 设置-云端绑定 开启");
        lv_obj_align(note, LV_ALIGN_TOP_MID, 0, 208);

        lv_obj_t *skip_btn = lv_obj_create(s_guide_overlay);
        lv_obj_remove_style_all(skip_btn);
        lv_obj_set_size(skip_btn, 180, 48);
        lv_obj_set_style_radius(skip_btn, 24, 0);
        lv_obj_set_style_bg_color(skip_btn, lv_color_hex(t.surface_hi), 0);
        lv_obj_set_style_bg_opa(skip_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(skip_btn, lv_color_hex(t.surface_press), LV_STATE_PRESSED);
        lv_obj_align(skip_btn, LV_ALIGN_TOP_MID, 0, 242);
        lv_obj_add_flag(skip_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(skip_btn, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *sl = lv_label_create(skip_btn);
        lv_obj_set_style_text_font(sl, &font_ui_20, 0);
        lv_obj_set_style_text_color(sl, lv_color_hex(t.text), 0);
        lv_label_set_text(sl, "暂不绑定");
        lv_obj_center(sl);

        lv_obj_add_event_cb(skip_btn, [](lv_event_t *) {
            hide_guide_overlay_on_ui();
            watch_config::update_and_save([](watch_config::Config &c) {
                c.cloud_guide_seen = true;
            });
        }, LV_EVENT_CLICKED, nullptr);
    });
}

/* ================= RPC COMMAND HANDLER ================= */
bool ensure_sd_ready_for_ota()
{
    return storage::sd_ready() || storage::mount();
}

void report_ota_progress(const char *stage, int pct, const std::string &msg, OtaStage st_enum);
void emit_ota_progress(const char *stage, int pct, const std::string &msg);

void send_rpc_reply(const std::string &req_id, bool ok, cJSON *data, const std::string &err = "",
                    const char *code = nullptr)
{
    cJSON *rep = cJSON_CreateObject();
    cJSON_AddStringToObject(rep, "type", "rpc_reply");
    cJSON_AddStringToObject(rep, "req_id", req_id.c_str());
    cJSON_AddBoolToObject(rep, "ok", ok);
    if (data) {
        cJSON_AddItemToObject(rep, "data", data);
    }
    if (!err.empty()) {
        cJSON_AddStringToObject(rep, "error", err.c_str());
    }
    if (code) cJSON_AddStringToObject(rep, "code", code);
    enqueue_tx(json_to_string_free(rep));
}

void handle_rpc_command(const std::string &req_id, const std::string &cmd, cJSON *params)
{
    ESP_LOGI(TAG, "RPC cmd=%s req=%s", cmd.c_str(), req_id.c_str());
    const char *audio_action = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "action"));
    const bool volume_only = audio_action && (strcmp(audio_action, "volume") == 0 || strcmp(audio_action, "mute") == 0);
    const bool quiet = audio_action && (strcmp(audio_action, "stop") == 0 || strcmp(audio_action, "pause") == 0 ||
                                        strcmp(audio_action, "like") == 0);
    if (!watch_audio::can_start_music() &&
        (cmd == "music_play" || (cmd == "music_control" && !volume_only && !quiet))) {
        send_rpc_reply(req_id, false, nullptr, "手表音频正在使用，结束后可继续操作音乐", "intercom_busy");
        return;
    }

    if (cmd == "status") {
        send_rpc_reply(req_id, true, build_telemetry_json(true));
        return;
    }

    if (cmd == "xiaozhi_binding") {
        CloudClient::get_instance().refresh_xiaozhi_binding();
        const auto state = CloudClient::get_instance().snapshot();
        cJSON *reply = cJSON_CreateObject();
        cJSON_AddStringToObject(reply, "state",
                               state.xiaozhi_checking && state.xiaozhi_code.empty() ? "unknown" :
                               state.xiaozhi_state.c_str());
        if (!state.xiaozhi_code.empty()) {
            cJSON_AddStringToObject(reply, "code", state.xiaozhi_code.c_str());
            cJSON_AddNumberToObject(reply, "ttl", state.xiaozhi_ttl);
        }
        send_rpc_reply(req_id, true, reply);
        return;
    }

    if (cmd == "config_set") {
        int new_theme = -1;
        bool cy_changed = false;
        bool wheel_changed = false;
        std::optional<uint32_t> base_revision;
        if (const auto *rev = cJSON_GetObjectItemCaseSensitive(params, "base_revision"); cJSON_IsNumber(rev)) {
            if (rev->valuedouble < 0 || rev->valuedouble > UINT32_MAX ||
                rev->valuedouble != static_cast<uint32_t>(rev->valuedouble)) {
                send_rpc_reply(req_id, false, nullptr, "Invalid config revision", "invalid_config");
                return;
            }
            base_revision = static_cast<uint32_t>(rev->valuedouble);
        }
        const bool reset_service_keys = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "service_keys_reset"));
        const auto *music_app = cJSON_GetObjectItemCaseSensitive(params, "default_music_app");
        const auto *netease_quality = cJSON_GetObjectItemCaseSensitive(params, "netease_high_quality");
        const auto *wheel_title_j = cJSON_GetObjectItemCaseSensitive(params, "wheel_title");
        const auto *wheel_opts_j = cJSON_GetObjectItemCaseSensitive(params, "wheel_options");
        if (music_app && (!cJSON_IsNumber(music_app) || music_app->valuedouble != music_app->valueint ||
                music_app->valueint < 0 || music_app->valueint > 2)) {
            send_rpc_reply(req_id, false, nullptr, "Invalid default music app", "invalid_config");
            return;
        }
        if (netease_quality && !cJSON_IsBool(netease_quality)) {
            send_rpc_reply(req_id, false, nullptr, "Invalid NetEase audio quality", "invalid_config");
            return;
        }
        if (wheel_title_j && !cJSON_IsString(wheel_title_j)) {
            send_rpc_reply(req_id, false, nullptr, "Invalid wheel title", "invalid_config");
            return;
        }
        std::string parsed_wheel_opts;
        if (wheel_opts_j) {
            if (cJSON_IsString(wheel_opts_j) && wheel_opts_j->valuestring) {
                parsed_wheel_opts = wheel_opts_j->valuestring;
            } else if (cJSON_IsArray(wheel_opts_j)) {
                cJSON *it = nullptr;
                cJSON_ArrayForEach(it, wheel_opts_j) {
                    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] != '\0') {
                        if (!parsed_wheel_opts.empty()) parsed_wheel_opts.push_back('|');
                        parsed_wheel_opts += it->valuestring;
                    }
                }
            } else {
                send_rpc_reply(req_id, false, nullptr, "Invalid wheel options", "invalid_config");
                return;
            }
        }
        const auto result = watch_config::update_and_save_at_revision([&](watch_config::Config &c) {
            if (!params) return;
            if (music_app) c.default_music_app = static_cast<watch_config::MusicApp>(music_app->valueint);
            if (netease_quality) c.netease_high_quality = cJSON_IsTrue(netease_quality);
            if (auto *v = cJSON_GetObjectItemCaseSensitive(params, "monitor_auto_open"); cJSON_IsBool(v)) c.monitor_auto_open = cJSON_IsTrue(v);
            if (cJSON *jt = cJSON_GetObjectItemCaseSensitive(params, "ui_theme"); cJSON_IsNumber(jt)) {
                c.ui_theme = std::clamp(jt->valueint, 0, 2);
                new_theme = c.ui_theme;
            }
            if (reset_service_keys) {
                c.caiyun_api_token.clear();
                c.music_api_key.clear();
                c.music_api_url.clear();
                cy_changed = true;
            }
            if (cJSON *jc = cJSON_GetObjectItemCaseSensitive(params, "caiyun_token"); cJSON_IsString(jc) && jc->valuestring) {
                c.caiyun_api_token = jc->valuestring;
                cy_changed = true;
            }
            if (cJSON *jm = cJSON_GetObjectItemCaseSensitive(params, "music_api_key"); cJSON_IsString(jm) && jm->valuestring) {
                c.music_api_key = jm->valuestring;
            }
            if (cJSON *ju = cJSON_GetObjectItemCaseSensitive(params, "music_api_url"); cJSON_IsString(ju) && ju->valuestring) {
                c.music_api_url = ju->valuestring;
            }
            if (cJSON *jp = cJSON_GetObjectItemCaseSensitive(params, "music_platform"); cJSON_IsString(jp) && jp->valuestring) {
                c.music_platform = jp->valuestring;
            }
            if (cJSON *jo = cJSON_GetObjectItemCaseSensitive(params, "ota_channel"); cJSON_IsString(jo) && jo->valuestring) {
                c.ota_channel = jo->valuestring;
            }
            if (wheel_title_j && wheel_title_j->valuestring) {
                c.wheel_title = wheel_title_j->valuestring;
                wheel_changed = true;
            }
            if (wheel_opts_j) {
                c.wheel_options = parsed_wheel_opts;
                wheel_changed = true;
            }
        }, base_revision);
        if (result == watch_config::SaveResult::Conflict) {
            send_rpc_reply(req_id, false, build_telemetry_json(false), "Config changed on the watch", "config_conflict");
            return;
        }
        const bool saved = result == watch_config::SaveResult::Saved;
        if (saved && cJSON_HasObjectItem(params, "ota_channel")) {
            std::lock_guard<std::mutex> lock(s_mu);
            s_snap.ota_channel = watch_config::get().ota_channel;
            s_next_ota_check_us.store(0);
        }
        if (saved && new_theme >= 0) {
            Display::get_instance().send_display_task([]() {
                watch_ui::set_theme_on_lvgl(static_cast<watch_ui::ThemeId>(watch_config::get().ui_theme));
            });
        }
        if (saved && cy_changed) {
            watch_weather::WeatherService::get_instance().request_refresh(true);
        }
        if (saved && wheel_changed) {
            Display::get_instance().refresh_wheel_ui();
        }
        auto *reply = build_telemetry_json(false);
        if (saved && reset_service_keys) cJSON_AddBoolToObject(reply, "service_keys_reset", true);
        send_rpc_reply(req_id, saved, reply, saved ? "" : "NVS 保存失败",
                       saved ? nullptr : "persist_failed");
        return;
    }

    if (cmd == "weather_refresh") {
        watch_weather::WeatherService::get_instance().request_refresh(true);
        send_rpc_reply(req_id, true, build_telemetry_json(true));
        return;
    }

    if (cmd == "weather_city_select") {
        int idx = 0;
        if (cJSON *ji = cJSON_GetObjectItemCaseSensitive(params, "index"); cJSON_IsNumber(ji)) idx = ji->valueint;
        const bool ok = watch_weather::WeatherService::get_instance().select_city(idx, true);
        send_rpc_reply(req_id, ok, build_telemetry_json(true), ok ? "" : "城市索引无效");
        return;
    }

    if (cmd == "weather_city_add") {
        const char *name = nullptr;
        double lon = 0, lat = 0;
        if (cJSON *jn = cJSON_GetObjectItemCaseSensitive(params, "name"); cJSON_IsString(jn)) name = jn->valuestring;
        if (cJSON *jl = cJSON_GetObjectItemCaseSensitive(params, "lon"); cJSON_IsNumber(jl)) lon = jl->valuedouble;
        if (cJSON *ja = cJSON_GetObjectItemCaseSensitive(params, "lat"); cJSON_IsNumber(ja)) lat = ja->valuedouble;
        bool ok = false;
        if (name && name[0] != '\0') {
            ok = watch_weather::WeatherService::get_instance().add_city(name, lon, lat, true);
        }
        send_rpc_reply(req_id, ok, build_telemetry_json(true), ok ? "" : "添加城市失败 (最多 6 个)");
        return;
    }

    if (cmd == "weather_city_delete") {
        int idx = -1;
        if (cJSON *ji = cJSON_GetObjectItemCaseSensitive(params, "index"); cJSON_IsNumber(ji)) idx = ji->valueint;
        const bool ok = watch_weather::WeatherService::get_instance().remove_city(idx);
        send_rpc_reply(req_id, ok, build_telemetry_json(true), ok ? "" : "删除城市失败 (至少保留 1 个)");
        return;
    }

    if (cmd == "music_control") {
        std::string act;
        if (cJSON *ja = cJSON_GetObjectItemCaseSensitive(params, "action"); cJSON_IsString(ja) && ja->valuestring) {
            act = ja->valuestring;
        }
        bool ok = true;
        std::string error;
        if (act == "volume") {
            int val = 60;
            if (cJSON *jv = cJSON_GetObjectItemCaseSensitive(params, "value"); cJSON_IsNumber(jv)) val = std::clamp(jv->valueint, 0, 100);
            GeneralServices::get_instance().set_user_volume(val);
            using AudioPlaybackHelper = esp_brookesia::service::helper::AudioPlayback;
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetVolume, static_cast<double>(val));
        } else if (act == "mute") {
            GeneralServices::get_instance().toggle_mute();
        } else {
            const auto result = media::MusicSession::get_instance().control(act);
            ok = result.ok;
            error = result.error;
            if (ok && (result.status == "playing" || result.snapshot.state == media::PlayStatus::Buffering) &&
                (act == "play" || act == "resume" || act == "toggle")) {
                const bool open_ne = result.snapshot.source == media::MusicSource::Netease ||
                    (result.snapshot.source == media::MusicSource::None &&
                     watch_config::get().default_music_app == watch_config::MusicApp::Netease);
                std::string app, ignored;
                Display::get_instance().open_app(open_ne ? "netease" : "music", app, ignored, false);
            }
        }
        send_rpc_reply(req_id, ok, ok ? build_telemetry_json(false) : nullptr, error);
        return;
    }

    if (cmd == "notify_push") {
        std::string title = "云端提醒";
        std::string body;
        std::string source = "云端提醒";
        if (cJSON *jt = cJSON_GetObjectItemCaseSensitive(params, "title"); cJSON_IsString(jt) && jt->valuestring) title = jt->valuestring;
        if (cJSON *jb = cJSON_GetObjectItemCaseSensitive(params, "body"); cJSON_IsString(jb) && jb->valuestring) body = jb->valuestring;
        if (cJSON *js = cJSON_GetObjectItemCaseSensitive(params, "source"); cJSON_IsString(js) && js->valuestring && js->valuestring[0]) source = js->valuestring;
        watch_alarm::AlarmManager::get_instance().push_notification(title, body, source);
        Display::get_instance().open_notifications_for_alert();
        send_rpc_reply(req_id, true, nullptr);
        return;
    }

    if (cmd == "ota_start") {
        if (s_ota_installing.load() || s_ota_busy.load() || s_ww_busy.load()) {
            send_rpc_reply(req_id, false, nullptr, "系统更新正在处理，请稍后重试", "ota_busy");
            return;
        }
        if (!ensure_sd_ready_for_ota()) {
            const std::string message = std::string(storage::sd_unavailable_message()) + "\n或使用网页 USB 刷机";
            report_ota_progress("error", 0, message, OtaStage::Error);
            if (!watch_intercom::busy()) Display::get_instance().open_notifications_for_alert();
            send_rpc_reply(req_id, false, nullptr, message, "ota_failed");
            return;
        }
        std::string ver, url, sha;
        size_t sz = 0;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "version"); cJSON_IsString(j) && j->valuestring) ver = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "url"); cJSON_IsString(j) && j->valuestring) url = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "sha256"); cJSON_IsString(j) && j->valuestring) sha = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "size"); cJSON_IsNumber(j) && j->valueint > 0 &&
            j->valueint == j->valuedouble) sz = static_cast<size_t>(j->valueint);
        if (!url.starts_with("https://") || !watch_ota::valid_release(ver, sha, sz)) {
            send_rpc_reply(req_id, false, nullptr, "升级包信息无效", "ota_failed");
            return;
        }
        if (!watch_ota::layout_accepts(ver, watch_ota::has_expanded_layout())) {
            send_rpc_reply(req_id, false, nullptr, "固件与本机分区不兼容", "ota_failed");
            return;
        }
        if (s_ota_installing.load() || s_ota_busy.load() || s_ww_busy.load()) {
            send_rpc_reply(req_id, false, nullptr, "系统更新正在处理，请稍后重试", "ota_busy");
            return;
        }
        uint32_t revision = 0;
        bool already_requested = false;
        bool ready = false;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            ready = s_snap.ota_ready_to_install;
            if (!ready) {
                already_requested = esp_timer_get_time() < s_requested_ota_expires_us &&
                                    s_requested_ota.version == ver && s_requested_ota.sha256 == sha && s_requested_ota.size == sz;
                if (!already_requested) ++s_ota_request_rev;
                revision = s_ota_request_rev;
                s_requested_ota = {ver, url, sha, sz, false};
                const cJSON *ttl = cJSON_GetObjectItemCaseSensitive(params, "download_ttl");
                const int seconds = cJSON_IsNumber(ttl) ? std::clamp(ttl->valueint, 1, 3600) : 3600;
                s_requested_ota_expires_us = esp_timer_get_time() + seconds * 1000000LL;
            }
        }
        if (ready) {
            send_rpc_reply(req_id, false, nullptr, "已有升级包等待安装", "ota_busy");
            return;
        }
        cJSON *ack = cJSON_CreateObject();
        cJSON_AddStringToObject(ack, "state", "awaiting_confirmation");
        send_rpc_reply(req_id, true, ack);
        emit_ota_progress("awaiting_confirmation", 0, "等待手表确认下载 v" + ver);
        if (!already_requested) show_ota_ready_modal(ver, sz, true, revision);
        return;
    }

    if (cmd == "wake_word_update") {
        std::string from_lbl, to_lbl, url, sha;
        size_t sz = 0;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "from_label"); cJSON_IsString(j) && j->valuestring) from_lbl = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "to_label"); cJSON_IsString(j) && j->valuestring) to_lbl = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "url"); cJSON_IsString(j) && j->valuestring) url = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "sha256"); cJSON_IsString(j) && j->valuestring) sha = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "size"); cJSON_IsNumber(j) && j->valuedouble > 0) sz = static_cast<size_t>(j->valuedouble);

        if (to_lbl.empty() || !url.starts_with("https://") || sha.size() != 64 ||
            sz < 44 || sz > watch_audio::wake_model::kPartitionMaxBytes) {
            send_rpc_reply(req_id, false, nullptr, "唤醒词包参数无效", "invalid_config");
            return;
        }
        if (s_ota_installing.load() || s_ota_busy.load() || s_ww_busy.load() || watch_intercom::busy()) {
            send_rpc_reply(req_id, false, nullptr, "手表正在通话或更新中，请稍后重试", "wakeword_busy");
            return;
        }
        uint32_t revision;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            revision = ++s_ww_request_rev;
            s_requested_ww = {from_lbl, to_lbl, url, sha, sz};
            const cJSON *ttl = cJSON_GetObjectItemCaseSensitive(params, "download_ttl");
            const int seconds = cJSON_IsNumber(ttl) ? std::clamp(ttl->valueint, 30, 3600) : 3600;
            s_requested_ww_expires_us = esp_timer_get_time() + seconds * 1000000LL;
        }
        cJSON *ack = cJSON_CreateObject();
        cJSON_AddStringToObject(ack, "state", "awaiting_confirmation");
        send_rpc_reply(req_id, true, ack);
        emit_wake_word_progress("awaiting_confirmation", 0, "等待手表弹窗确认更换", from_lbl, to_lbl);
        show_wake_word_modal(from_lbl, to_lbl, sz, revision);
        return;
    }

    if (cmd == "reboot" && (watch_intercom::busy() || s_cam_streaming.load() ||
                            s_ota_busy.load() || s_ota_installing.load() || s_ww_busy.load())) {
        send_rpc_reply(req_id, false, nullptr, "请先结束通话、查看或升级", "device_busy");
        return;
    }
    if (cmd == "reboot") {
        send_rpc_reply(req_id, true, nullptr);
        vTaskDelay(pdMS_TO_TICKS(600));
        esp_restart();
        return;
    }

    /* ================= Remote Alarm Management (LAN Parity) ================= */
    if (cmd == "alarm_list") {
        cJSON *d = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(d, "alarms");
        for (const auto &a : watch_alarm::AlarmManager::get_instance().list_alarms()) {
            cJSON *it = cJSON_CreateObject();
            cJSON_AddNumberToObject(it, "id", a.id);
            cJSON_AddNumberToObject(it, "hour", a.hour);
            cJSON_AddNumberToObject(it, "minute", a.minute);
            cJSON_AddNumberToObject(it, "repeat_mask", a.repeat_mask);
            cJSON_AddStringToObject(it, "repeat_text", watch_alarm::format_repeat_mask(a.repeat_mask).c_str());
            cJSON_AddBoolToObject(it, "enabled", a.enabled);
            cJSON_AddStringToObject(it, "label", a.label.c_str());
            cJSON_AddItemToArray(arr, it);
        }
        send_rpc_reply(req_id, true, d);
        return;
    }
    if (cmd == "alarm_upsert") {
        watch_alarm::AlarmItem item{};
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "id"); cJSON_IsNumber(j)) item.id = static_cast<uint8_t>(j->valueint);
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "hour"); cJSON_IsNumber(j)) item.hour = static_cast<uint8_t>(std::clamp(j->valueint, 0, 23));
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "minute"); cJSON_IsNumber(j)) item.minute = static_cast<uint8_t>(std::clamp(j->valueint, 0, 59));
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "repeat_mask"); cJSON_IsNumber(j)) item.repeat_mask = static_cast<uint8_t>(j->valueint & 0x7F);
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "enabled"); cJSON_IsBool(j)) item.enabled = cJSON_IsTrue(j);
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "label"); cJSON_IsString(j) && j->valuestring && j->valuestring[0]) item.label = j->valuestring;
        const uint8_t id = watch_alarm::AlarmManager::get_instance().upsert_alarm(std::move(item));
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "id", id);
        send_rpc_reply(req_id, id > 0, d, id > 0 ? "" : "闹钟数量已达上限 (最多 6 个)");
        return;
    }
    if (cmd == "alarm_toggle") {
        int id = 0;
        bool en = true;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "id"); cJSON_IsNumber(j)) id = j->valueint;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "enabled"); cJSON_IsBool(j)) en = cJSON_IsTrue(j);
        const bool ok = watch_alarm::AlarmManager::get_instance().set_enabled(static_cast<uint8_t>(id), en);
        send_rpc_reply(req_id, ok, nullptr, ok ? "" : "闹钟不存在");
        return;
    }
    if (cmd == "alarm_delete") {
        int id = 0;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "id"); cJSON_IsNumber(j)) id = j->valueint;
        const bool ok = watch_alarm::AlarmManager::get_instance().remove_alarm(static_cast<uint8_t>(id));
        send_rpc_reply(req_id, ok, nullptr, ok ? "" : "删除闹钟失败");
        return;
    }

    /* ================= Remote Music Search / Library (LAN Parity) ================= */
    if (cmd == "music_tracks") {
        const auto tracks = media::MusicSession::get_instance().scan_local_tracks(48);
        cJSON *d = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(d, "tracks");
        for (const auto &tr : tracks) {
            cJSON *it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "track_id", tr.track_id.c_str());
            cJSON_AddStringToObject(it, "title", tr.title.c_str());
            cJSON_AddStringToObject(it, "artist", tr.artist.c_str());
            cJSON_AddStringToObject(it, "source", tr.source_label.c_str());
            cJSON_AddItemToArray(arr, it);
        }
        send_rpc_reply(req_id, true, d);
        return;
    }
    if (cmd == "music_search") {
        std::string q, src = "auto";
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "query"); cJSON_IsString(j) && j->valuestring) q = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "source"); cJSON_IsString(j) && j->valuestring) src = j->valuestring;
        if (q.empty()) {
            send_rpc_reply(req_id, false, nullptr, "请输入搜索关键词");
            return;
        }
        const auto sr = media::MusicSession::get_instance().search_sync(q, src);
        cJSON *d = cJSON_CreateObject();
        cJSON *arr = cJSON_AddArrayToObject(d, "candidates");
        for (const auto &tr : sr.candidates) {
            cJSON *it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "track_id", tr.track_id.c_str());
            cJSON_AddStringToObject(it, "title", tr.title.c_str());
            cJSON_AddStringToObject(it, "artist", tr.artist.c_str());
            cJSON_AddStringToObject(it, "source", tr.source_label.c_str());
            cJSON_AddBoolToObject(it, "downloaded", tr.downloaded);
            cJSON_AddItemToArray(arr, it);
        }
        send_rpc_reply(req_id, sr.ok, d, sr.error);
        return;
    }
    if (cmd == "music_play") {
        std::string tid, q;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "track_id"); cJSON_IsString(j) && j->valuestring) tid = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "query"); cJSON_IsString(j) && j->valuestring) q = j->valuestring;
        const auto res = !tid.empty()
            ? media::MusicSession::get_instance().play_track_id(tid, true)
            : media::MusicSession::get_instance().play_query(q, "auto", true);
        if (res.status == "choose") {
            send_rpc_reply(req_id, false, nullptr, "找到多首歌曲，请选择要播放的曲目");
        } else {
            send_rpc_reply(req_id, res.ok, build_telemetry_json(false), res.error);
        }
        return;
    }
    if (cmd == "music_download") {
        std::string tid;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "track_id"); cJSON_IsString(j) && j->valuestring) tid = j->valuestring;
        const auto res = media::MusicSession::get_instance().download_track(tid);
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "request_id", res.request_id);
        cJSON_AddStringToObject(d, "status", res.status.c_str());
        cJSON_AddStringToObject(d, "message", res.message.c_str());
        send_rpc_reply(req_id, res.ok, d, res.ok ? "" : (res.message.empty() ? "下载失败" : res.message),
                       res.status == "busy" ? "music_download_busy" : nullptr);
        return;
    }

    /* ================= Low-Bandwidth Cloud Album (Photos & Videos) ================= */
    if (cmd == "album_list") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        struct Item { std::string name, path, kind; size_t size; time_t mtime; };
        constexpr size_t kPageSize = 100;
        const auto *offset_arg = cJSON_GetObjectItemCaseSensitive(params, "offset");
        const size_t offset = cJSON_IsNumber(offset_arg) ? std::max(0, offset_arg->valueint) : 0;
        std::vector<Item> items;
        auto scan_dir = [&](const std::string &dpath) {
            DIR *dir = opendir(dpath.c_str());
            if (!dir) return;
            while (const auto *ent = readdir(dir)) {
                if (ent->d_name[0] == '.') continue;
                std::string n = ent->d_name;
                const bool is_photo = has_ext_ci(n, ".jpg") || has_ext_ci(n, ".jpeg");
                const bool is_vid = media_decoder::is_supported_video_file(n.c_str());
                if (!is_photo && !is_vid) continue;
                std::string full = dpath + "/" + n;
                struct stat st{};
                if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                    const auto media_time = media_decoder::media_file_time(full.c_str(), st.st_mtime);
                    items.push_back({n, full, is_vid ? "video" : "photo", static_cast<size_t>(st.st_size), media_time});
                }
            }
            closedir(dir);
        };
        const std::string pdir = storage::photo_dir();
        const std::string rdir = storage::record_dir();
        scan_dir(pdir);
        if (rdir != pdir) scan_dir(rdir);
        media_sort::sort_media_chronologically(
            items,
            [](const Item &item) { return std::string_view(item.name); },
            [](const Item &item) { return item.kind == "video"; },
            [](const Item &item) { return item.mtime; });
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "free_kb", static_cast<double>(storage::free_kb()));
        cJSON_AddNumberToObject(d, "total_kb", static_cast<double>(storage::total_kb()));
        const size_t end = std::min(items.size(), offset + kPageSize);
        cJSON_AddNumberToObject(d, "next_offset", end < items.size() ? end : 0);
        cJSON *arr = cJSON_AddArrayToObject(d, "items");
        for (size_t index = offset; index < end; ++index) {
            const auto &it = items[index];
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", it.name.c_str());
            cJSON_AddStringToObject(o, "path", it.path.c_str());
            cJSON_AddStringToObject(o, "kind", it.kind.c_str());
            cJSON_AddNumberToObject(o, "size", static_cast<double>(it.size));
            cJSON_AddNumberToObject(o, "mtime", static_cast<double>(it.mtime));
            cJSON_AddItemToArray(arr, o);
        }
        send_rpc_reply(req_id, true, d);
        return;
    }

    if (cmd == "album_thumb") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        std::string raw_p, path;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "path"); cJSON_IsString(j) && j->valuestring) raw_p = j->valuestring;
        if (!normalize_sd_path(raw_p, path)) {
            send_rpc_reply(req_id, false, nullptr, "非法路径");
            return;
        }
        std::vector<uint8_t> jpg;
        if (!make_album_thumb_jpeg(path, jpg) || jpg.empty()) {
            send_rpc_reply(req_id, false, nullptr, "缩略图生成失败");
            return;
        }
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "mime", "image/jpeg");
        cJSON_AddNumberToObject(d, "size", static_cast<double>(jpg.size()));
        const std::string b64 = b64_encode_bytes(jpg.data(), jpg.size());
        cJSON_AddStringToObject(d, "b64", b64.c_str());
        send_rpc_reply(req_id, true, d);
        return;
    }

    /* ================= Cloud MicroSD File Manager (Chunked Low-RAM Transfer) ================= */
    if (cmd == "fs_list") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        std::string raw_dir = "/sdcard", dir_path;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "dir"); cJSON_IsString(j) && j->valuestring) raw_dir = j->valuestring;
        if (!normalize_sd_path(raw_dir, dir_path)) {
            send_rpc_reply(req_id, false, nullptr, "非法目录路径");
            return;
        }
        constexpr size_t kPageSize = 150;
        // ESP-IDF FAT (exFAT disabled) allows a 2 MiB directory of 32-byte records.
        constexpr uint32_t kMaxOffset = 65536;
        const auto generation = storage::sd_generation();
        uint32_t offset = 0;
        uint32_t requested_generation = generation;
        const auto read_number = [&](const char *key, uint32_t &value, uint32_t limit) {
            const auto *field = cJSON_GetObjectItemCaseSensitive(params, key);
            if (!field) return true;
            if (!cJSON_IsNumber(field) || !(field->valuedouble >= 0 && field->valuedouble <= limit)) return false;
            const auto number = static_cast<uint32_t>(field->valuedouble);
            if (static_cast<double>(number) != field->valuedouble) return false;
            value = number;
            return true;
        };
        if (!read_number("offset", offset, kMaxOffset) ||
            !read_number("generation", requested_generation, UINT32_MAX)) {
            send_rpc_reply(req_id, false, nullptr, "无效的目录分页参数", "invalid_pagination");
            return;
        }
        if (requested_generation != generation) {
            send_rpc_reply(req_id, false, nullptr, "SD 卡已更换，请刷新目录", "sd_changed");
            return;
        }
        storage::DirectoryPage page;
        const int status = storage::list_user_dir(dir_path, offset, kPageSize, page);
        const size_t free_kb = status == 200 ? storage::free_kb() : 0;
        const size_t total_kb = status == 200 ? storage::total_kb() : 0;
        if (generation != storage::sd_generation()) {
            send_rpc_reply(req_id, false, nullptr, "SD 卡已更换，请刷新目录", "sd_changed");
            return;
        }
        if (status == 503 || !storage::sd_ready()) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        if (status != 200) {
            send_rpc_reply(req_id, false, nullptr, status == 404 ? "目录不存在" : "目录读取失败");
            return;
        }
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "dir", dir_path.c_str());
        cJSON_AddNumberToObject(d, "free_kb", static_cast<double>(free_kb));
        cJSON_AddNumberToObject(d, "total_kb", static_cast<double>(total_kb));
        cJSON_AddNumberToObject(d, "generation", generation);
        cJSON_AddNumberToObject(d, "offset", offset);
        cJSON_AddNumberToObject(d, "page_size", kPageSize);
        cJSON_AddNumberToObject(d, "next_offset", static_cast<double>(page.next_offset));
        cJSON_AddBoolToObject(d, "has_more", page.has_more);
        cJSON *arr = cJSON_AddArrayToObject(d, "entries");
        for (const auto &e : page.entries) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", e.name.c_str());
            cJSON_AddBoolToObject(o, "is_dir", e.is_dir);
            cJSON_AddNumberToObject(o, "size", static_cast<double>(e.size));
            cJSON_AddNumberToObject(o, "mtime", static_cast<double>(e.mtime));
            cJSON_AddItemToArray(arr, o);
        }
        send_rpc_reply(req_id, true, d);
        return;
    }

    if (cmd == "fs_read_chunk") {
        std::string raw_p, path;
        size_t offset = 0, req_len = 24576;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "path"); cJSON_IsString(j) && j->valuestring) raw_p = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "offset"); cJSON_IsNumber(j) && j->valuedouble > 0) offset = static_cast<size_t>(j->valuedouble);
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "length"); cJSON_IsNumber(j) && j->valuedouble > 0) req_len = std::clamp<size_t>(static_cast<size_t>(j->valuedouble), 1024, 49152);
        if (!normalize_sd_path(raw_p, path)) {
            send_rpc_reply(req_id, false, nullptr, "非法文件路径");
            return;
        }
        if (s_read_cache.fd < 0 || s_read_cache.path != path || !storage::sd_ready()) {
            close_cloud_read_cache();
            storage::mount();
            storage::SdAccess sd;
            if (!sd) {
                send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
                return;
            }
            struct stat st{};
            if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
                send_rpc_reply(req_id, false, nullptr, "文件不存在");
                return;
            }
            const int fd = open(path.c_str(), O_RDONLY);
            if (fd < 0) {
                send_rpc_reply(req_id, false, nullptr, "无法读取文件");
                return;
            }
            s_read_cache.sd = std::move(sd);
            s_read_cache.fd = fd;
            s_read_cache.path = path;
            const size_t sl = path.rfind('/');
            s_read_cache.name = (sl != std::string::npos) ? path.substr(sl + 1) : path;
            s_read_cache.total = static_cast<size_t>(st.st_size);
            s_read_cache.offset = 0;
            s_read_cache.started_us = esp_timer_get_time();
        }
        touch_cloud_transfer_boost();
        const size_t total = s_read_cache.total;
        if (offset > total || (offset != s_read_cache.offset && lseek(s_read_cache.fd, static_cast<off_t>(offset), SEEK_SET) < 0)) {
            close_cloud_read_cache();
            send_rpc_reply(req_id, false, nullptr, "Invalid file offset");
            return;
        }
        const size_t want = std::min(req_len, total - offset);
        uint8_t *buf = want ? storage::allocate_sd_io_buffer(want) : nullptr;
        if (want && !buf) {
            close_cloud_read_cache();
            send_rpc_reply(req_id, false, nullptr, "OOM");
            return;
        }
        ssize_t rd = 0;
        if (want > 0) {
            rd = read(s_read_cache.fd, buf, want);
        }
        const bool read_ok = (rd >= 0) && (rd > 0 || offset == total);
        if (!read_ok) {
            heap_caps_free(buf);
            close_cloud_read_cache();
            send_rpc_reply(req_id, false, nullptr, "SD file read interrupted");
            return;
        }
        const size_t got = static_cast<size_t>(rd);
        s_read_cache.offset = offset + got;
        s_read_cache.last_used_us = esp_timer_get_time();
        const bool eof = (offset + got) >= total;
        if (total >= 32 * 1024) {
            const int pct = static_cast<int>((static_cast<uint64_t>(s_read_cache.offset) * 100ULL) / std::max<size_t>(1, total));
            const int kbps = static_cast<int>((static_cast<uint64_t>(s_read_cache.offset) * 1000000ULL) /
                                              (1024ULL * std::max<int64_t>(1, s_read_cache.last_used_us - s_read_cache.started_us)));
            watch_alarm::AlarmManager::get_instance().update_activity("cloud_dl", "云端下载", s_read_cache.name, pct, kbps);
        }
        const std::string b64 = b64_encode_bytes(buf, got);
        heap_caps_free(buf);
        if (eof) {
            close_cloud_read_cache();
        }
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "offset", static_cast<double>(offset));
        cJSON_AddNumberToObject(d, "read", static_cast<double>(got));
        cJSON_AddNumberToObject(d, "total_size", static_cast<double>(total));
        cJSON_AddBoolToObject(d, "eof", eof);
        cJSON_AddStringToObject(d, "b64", b64.c_str());
        send_rpc_reply(req_id, true, d);
        return;
    }

    if (cmd == "fs_upload_begin") {
        if (s_upload.fd >= 0) {
            send_rpc_reply(req_id, false, nullptr, "Upload already active", "upload_busy");
            return;
        }
        close_cloud_read_cache();
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        std::string raw_dir = "/sdcard", dir_path, name, target;
        size_t total = 0;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "dir"); cJSON_IsString(j) && j->valuestring) raw_dir = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "name"); cJSON_IsString(j) && j->valuestring) name = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "size");
            cJSON_IsNumber(j) && j->valuedouble >= 1 && j->valuedouble <= 16 * 1024 * 1024) {
            const auto n = static_cast<size_t>(j->valuedouble);
            if (j->valuedouble == static_cast<double>(n)) total = n;
        }
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "id"));
        if ((id && std::strlen(id) != 32) || !total ||
            !normalize_sd_path(raw_dir, dir_path) || !is_safe_filename(name) ||
            !normalize_sd_path(dir_path + "/" + name, target)) {
            send_rpc_reply(req_id, false, nullptr, "非法目录、文件名或文件大小");
            return;
        }
        const auto space = storage::check_sd_space(total);
        if (space != storage::SdSpace::Ready) {
            send_rpc_reply(req_id, false, nullptr, space == storage::SdSpace::Insufficient ?
                           "SD 卡空间不足（需留 4 MiB 余量）" : storage::sd_space_message(space));
            return;
        }
        struct stat existing{};
        if (stat(target.c_str(), &existing) == 0) {
            send_rpc_reply(req_id, false, nullptr, "File already exists", "file_exists");
            return;
        }
        if (errno != ENOENT) {
            send_rpc_reply(req_id, false, nullptr, "无法检查目标文件");
            return;
        }
        const bool dir_exists = stat(dir_path.c_str(), &existing) == 0;
        if ((dir_exists && !S_ISDIR(existing.st_mode)) ||
            (!dir_exists && (errno != ENOENT || (mkdir(dir_path.c_str(), 0777) != 0 && errno != EEXIST)))) {
            send_rpc_reply(req_id, false, nullptr, "无法访问目标目录");
            return;
        }
        const int fd = open(storage::kCloudUploadTemp, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) {
            const bool busy = errno == EEXIST;
            send_rpc_reply(req_id, false, nullptr, busy ? "Upload slot is busy" : "无法创建写入文件",
                           busy ? "upload_busy" : nullptr);
            return;
        }
        s_upload.fd = fd;
        s_upload.sd = std::move(sd);
        // A failed O_EXCL never records a path for abort_cloud_upload() to unlink.
        s_upload.part = storage::kCloudUploadTemp;
        s_upload.dir = dir_path;
        s_upload.name = name;
        s_upload.target = target;
        s_upload.id = id ? id : "";
        s_upload.written = 0;
        s_upload.expected = total;
        s_upload.stage_cap = 64 * 1024;
        s_upload.stage_buf = storage::allocate_sd_io_buffer(s_upload.stage_cap);
        if (!s_upload.stage_buf) s_upload.stage_cap = 0;
        s_upload.stage_len = 0;
        s_upload.last_progress_us = s_upload.started_us = esp_timer_get_time();
        watch_alarm::AlarmManager::get_instance().update_activity("cloud_up", "云端上传", s_upload.name, 0, 0);
        touch_cloud_transfer_boost(15000000LL);
        send_rpc_reply(req_id, true, nullptr);
        return;
    }

    if (cmd == "fs_upload_abort") {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "id"));
        if (id && s_upload.id == id) abort_cloud_upload();
        send_rpc_reply(req_id, true, nullptr);
        return;
    }

    if (cmd == "fs_upload_chunk") {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "id"));
        const auto *offset = cJSON_GetObjectItemCaseSensitive(params, "offset");
        if (s_upload.fd < 0 || s_upload.id != (id ? id : "") ||
            (!s_upload.id.empty() && (!cJSON_IsNumber(offset) || offset->valuedouble != s_upload.written))) {
            send_rpc_reply(req_id, false, nullptr, "没有正在进行的上传任务");
            return;
        }
        if (!storage::sd_ready()) {
            abort_cloud_upload();
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        touch_cloud_transfer_boost(15000000LL);
        std::string b64;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "b64"); cJSON_IsString(j) && j->valuestring) b64 = j->valuestring;
        std::vector<uint8_t> chunk;
        if (!b64_decode_bytes(b64, chunk)) {
            abort_cloud_upload();
            send_rpc_reply(req_id, false, nullptr, "数据解码失败");
            return;
        }
        if (chunk.empty() || chunk.size() > 49152 || chunk.size() > s_upload.expected - s_upload.written) {
            abort_cloud_upload();
            send_rpc_reply(req_id, false, nullptr, "写入 SD 卡失败");
            return;
        }
        bool write_ok = true;
        if (s_upload.stage_buf && s_upload.stage_cap > 0) {
            const uint8_t *src = chunk.data();
            size_t left = chunk.size();
            while (left > 0) {
                const size_t space = s_upload.stage_cap - s_upload.stage_len;
                const size_t copy_n = std::min(left, space);
                memcpy(s_upload.stage_buf + s_upload.stage_len, src, copy_n);
                s_upload.stage_len += copy_n;
                src += copy_n;
                left -= copy_n;
                if (s_upload.stage_len == s_upload.stage_cap && !flush_cloud_upload_stage()) {
                    write_ok = false;
                    break;
                }
            }
        } else {
            write_ok = (write(s_upload.fd, chunk.data(), chunk.size()) == static_cast<ssize_t>(chunk.size()));
        }
        if (!write_ok) {
            abort_cloud_upload();
            send_rpc_reply(req_id, false, nullptr, "写入 SD 卡失败");
            return;
        }
        s_upload.written += chunk.size();
        if (!chunk.empty()) s_upload.last_progress_us = esp_timer_get_time();
        {
            const int64_t dt_us = std::max<int64_t>(1, esp_timer_get_time() - s_upload.started_us);
            const int pct = static_cast<int>((static_cast<uint64_t>(s_upload.written) * 100ULL) /
                                             std::max<size_t>(1, s_upload.expected));
            const int kbps = static_cast<int>((static_cast<uint64_t>(s_upload.written) * 1000000ULL) /
                                              (1024ULL * static_cast<uint64_t>(dt_us)));
            watch_alarm::AlarmManager::get_instance().update_activity("cloud_up", "云端上传", s_upload.name, pct, kbps);
        }
        cJSON *d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "written", static_cast<double>(s_upload.written));
        send_rpc_reply(req_id, true, d);
        return;
    }

    if (cmd == "fs_upload_end") {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "id"));
        if (s_upload.fd < 0 || s_upload.id != (id ? id : "")) {
            send_rpc_reply(req_id, false, nullptr, "上传会话已失效");
            return;
        }
        if (!storage::sd_ready() || s_upload.written != s_upload.expected || !flush_cloud_upload_stage()) {
            abort_cloud_upload();
            send_rpc_reply(req_id, false, nullptr, storage::sd_ready() ? "Upload is incomplete" : storage::sd_unavailable_message());
            return;
        }
        const int rc = close(s_upload.fd);
        s_upload.fd = -1;
        if (s_upload.stage_buf) {
            heap_caps_free(s_upload.stage_buf);
            s_upload.stage_buf = nullptr;
        }
        if (rc != 0) {
            abort_cloud_upload();
            send_rpc_reply(req_id, false, nullptr, "文件刷盘失败");
            return;
        }
        const auto commit = storage::publish_new_file(s_upload.part, s_upload.target, s_upload.expected);
        if (commit != storage::PublishResult::Saved) {
            abort_cloud_upload();
            const bool exists = commit == storage::PublishResult::Exists;
            send_rpc_reply(req_id, false, nullptr, exists ? "File already exists" : "文件保存重命名失败",
                           exists ? "file_exists" : nullptr);
            return;
        }
        const bool is_audio = has_ext_ci(s_upload.name, ".mp3") || has_ext_ci(s_upload.name, ".wav") ||
                              has_ext_ci(s_upload.name, ".flac") || has_ext_ci(s_upload.name, ".aac") ||
                              has_ext_ci(s_upload.name, ".m4a") || has_ext_ci(s_upload.name, ".ogg");
        if ((s_upload.dir == "/sdcard/music" || s_upload.dir == "/sdcard") && is_audio) {
            const auto refresh = [] { media::MusicSession::get_instance().scan_local_tracks(); };
            if (!Display::get_instance().send_storage_task(refresh)) refresh();
        }
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "path", s_upload.target.c_str());
        cJSON_AddNumberToObject(d, "size", static_cast<double>(s_upload.written));
        s_upload = {};
        s_cloud_boost_until_us = 0;
        media::MusicDownloader::get_instance().set_cloud_transfer_boost(false);
        watch_alarm::AlarmManager::get_instance().finish_activity("cloud_up");
        send_rpc_reply(req_id, true, d);
        return;
    }

    if (cmd == "fs_mkdir") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        std::string raw_dir = "/sdcard", dir_path, name, target;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "dir"); cJSON_IsString(j) && j->valuestring) raw_dir = j->valuestring;
        if (cJSON *j = cJSON_GetObjectItemCaseSensitive(params, "name"); cJSON_IsString(j) && j->valuestring) name = j->valuestring;
        if (!normalize_sd_path(raw_dir, dir_path) || !is_safe_filename(name) ||
            !normalize_sd_path(dir_path + "/" + name, target)) {
            send_rpc_reply(req_id, false, nullptr, "非法目录名");
            return;
        }
        const bool ok = (mkdir(target.c_str(), 0777) == 0);
        send_rpc_reply(req_id, ok, nullptr, ok ? "" : "创建目录失败（可能已存在）");
        return;
    }

    if (cmd == "fs_delete") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            send_rpc_reply(req_id, false, nullptr, storage::sd_unavailable_message());
            return;
        }
        const auto *raw = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "path"));
        std::string error;
        const int status = storage::delete_user_path(raw ? raw : "", error);
        send_rpc_reply(req_id, status == 200, nullptr, error);

        return;
    }

    if (cmd == "fs_rename") {
        storage::mount();
        const auto *path = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "path"));
        const auto *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(params, "name"));
        std::string error;
        const int status = storage::rename_user_path(path ? path : "", name ? name : "", error);
        if (status == 200) Display::get_instance().refresh_storage_screens();
        send_rpc_reply(req_id, status == 200, nullptr, error);
        return;
    }

    send_rpc_reply(req_id, false, nullptr, "未知指令: " + cmd);
}

/* ================= OTA CHECK & TWO-STAGE RECOVERY DOWNLOADER ================= */
void report_ota_progress(const char *stage, int pct, const std::string &msg, OtaStage st_enum)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_snap.ota_stage = st_enum;
        s_snap.ota_progress = pct;
        s_snap.ota_status = msg;
    }
    const bool ota_active = (st_enum == OtaStage::Downloading ||
                             st_enum == OtaStage::Verifying ||
                             st_enum == OtaStage::Installing);
    status_led::set(status_led::Source::SystemUpdating, ota_active);
    if (st_enum == OtaStage::Error) {
        watch_alarm::AlarmManager::get_instance().push_notification("系统更新失败", msg, "系统更新");
    }
    emit_ota_progress(stage, pct, msg);
}

void emit_ota_progress(const char *stage, int pct, const std::string &msg)
{
    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "type", "ota_progress");
    cJSON_AddStringToObject(ev, "stage", stage);
    cJSON_AddNumberToObject(ev, "pct", pct);
    cJSON_AddStringToObject(ev, "msg", msg.c_str());
    enqueue_tx(json_to_string_free(ev));
}

bool query_ota()
{
    const auto dev_id = watch_config::permanent_device_id();
    const auto cur_ver = watch_config::firmware_version();
    const auto channel = CloudClient::get_instance().snapshot().ota_channel;
    char url[256];
    snprintf(url, sizeof(url), "https://%s/api/ota/latest?channel=%s&ver=%s&device_id=%s",
             kCloudHost, channel.c_str(), cur_ver.c_str(), dev_id.c_str());

    esp_http_client_config_t hc{};
    hc.url = url;
    hc.timeout_ms = 12000;
    hc.crt_bundle_attach = esp_crt_bundle_attach;
    hc.buffer_size = 2048;
    hc.buffer_size_tx = 1024;
    std::string body;
    if (auto client = esp_http_client_init(&hc)) {
        if (esp_http_client_open(client, 0) == ESP_OK) {
            esp_http_client_fetch_headers(client);
            if (esp_http_client_get_status_code(client) == 200) {
                char buf[512];
                int count;
                while ((count = esp_http_client_read(client, buf, sizeof(buf))) > 0 && body.size() < 32768) {
                    body.append(buf, count);
                }
                if (!esp_http_client_is_complete_data_received(client)) body.clear();
            }
            esp_http_client_close(client);
        }
        esp_http_client_cleanup(client);
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_snap.ota_channel != channel) {
        s_snap.ota_stage = OtaStage::Idle;
        s_next_ota_check_us.store(0);
        return false;
    }
    const char *actual_channel = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "channel"));
    if (!actual_channel || !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root.get(), "ok"))) {
        s_snap.ota_stage = OtaStage::Error;
        s_snap.ota_status = "检查失败，请稍后重试";
        s_next_ota_check_us.store(esp_timer_get_time() + 15 * 60 * 1000000LL);
        return false;
    }
    const char *ver = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "version"));
    const char *cl = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "changelog"));
    const char *app_url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "app_url"));
    const char *app_sha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "app_sha256"));
    const auto *size = cJSON_GetObjectItemCaseSensitive(root.get(), "app_size");

    s_snap.ota_channel = actual_channel;
    s_snap.latest_version = ver ? ver : "";
    s_snap.changelog = cl ? sanitize_watch_text(cl) : "";
    s_snap.ota_has_update = ver && app_url && app_url[0] &&
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root.get(), "has_update"));
    s_ota_url = app_url ? app_url : "";
    s_ota_sha256 = app_sha ? app_sha : "";
    s_ota_size = cJSON_IsNumber(size) && size->valueint > 0 && size->valueint == size->valuedouble ?
                 static_cast<size_t>(size->valueint) : 0;
    s_snap.ota_total_bytes = s_ota_size;
    s_next_ota_check_us.store(esp_timer_get_time() + 6 * 60 * 60 * 1000000LL);
    if (s_snap.ota_has_update) {
        s_snap.ota_stage = OtaStage::Available;
        s_snap.ota_status = "发现新版本 v" + s_snap.latest_version;
    } else {
        s_snap.ota_stage = ver ? OtaStage::UpToDate : OtaStage::NoRelease;
        s_snap.ota_status = ver ? "订阅渠道暂无更高版本" : "订阅渠道暂无发布";
    }
    ESP_LOGI(TAG, "OTA checked channel=%s latest=%s update=%d",
             s_snap.ota_channel.c_str(), s_snap.latest_version.c_str(), s_snap.ota_has_update);
    return s_snap.ota_has_update;
}

bool reserve_ota_operation(std::atomic<bool> &operation)
{
    std::lock_guard lock(s_ota_worker_mu);
    if (s_ota_busy.load() || s_ota_installing.load() || s_ww_busy.load() ||
            s_cam_streaming.load() || watch_audio::high_priority() ||
            (&operation == &s_ota_installing && watch_audio::playback_focus.has(watch_audio::AudioOwner::Recording))) return false;
    operation.store(true);
    return true;
}

void ota_worker(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        TaskFunction_t work;
        void *arg;
        {
            std::lock_guard lock(s_ota_worker_mu);
            work = s_ota_pending;
            arg = s_ota_pending_arg;
            s_ota_pending = nullptr;
            s_ota_pending_arg = nullptr;
        }
        if (work) work(arg);
    }
}

bool queue_ota_operation(TaskFunction_t work, void *arg)
{
    std::lock_guard lock(s_ota_worker_mu);
    if (s_ota_pending) return false;
    if (!s_ota_task && xTaskCreatePinnedToCoreWithCaps(
            ota_worker, "ota_worker", 10 * 1024, nullptr, 4, &s_ota_task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        return false;
    }
    s_ota_pending = work;
    s_ota_pending_arg = arg;
    xTaskNotifyGive(s_ota_task);
    return true;
}

void ota_check_worker(void *download)
{
    const bool available = query_ota();
    s_ota_busy.store(false);
    if (available && download) CloudClient::get_instance().start_ota_async();
    if (available && !download) {
        const auto current = CloudClient::get_instance().snapshot();
        const auto release = current.ota_channel + "/" + current.latest_version;
        bool announce = false;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            if (current.ota_notice && s_last_ota_alert != release) {
                s_last_ota_alert = release;
                announce = true;
            }
        }
        if (announce && Display::get_instance().current_screen_name() == "Emote") {
            using EmoteHelper = esp_brookesia::service::helper::ExpressionEmote;
            EmoteHelper::call_function_async(EmoteHelper::FunctionId::SetEventMessage,
                BROOKESIA_DESCRIBE_TO_STR(EmoteHelper::EventMessageType::System),
                std::string("发现系统更新 · 下拉查看"));
        }
    }
}

struct OtaRangeHeader {
    char expected[64]{};
    bool matches = false;
};

esp_err_t check_ota_range_header(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
        strcasecmp(event->header_key, "Content-Range") == 0) {
        auto &range = *static_cast<OtaRangeHeader *>(event->user_data);
        range.matches = strcmp(event->header_value, range.expected) == 0;
    }
    return ESP_OK;
}

void download_ota(void *arg)
{
    auto *job = static_cast<OtaJobArgs *>(arg);
    const std::string ver = job->version;
    const std::string url = job->url;
    const std::string expected_sha = job->sha256;
    const size_t expected_sz = job->size;
    const bool auto_reboot = job->auto_reboot;
    delete job;

    ensure_sd_ready_for_ota();
    storage::SdAccess sd;
    if (!sd) {
        report_ota_progress("error", 0, std::string(storage::sd_unavailable_message()) +
                            "\n或前往 vocat.yqreal.top 网页烧录", OtaStage::Error);
        s_ota_busy.store(false);
        return;
    }

    const auto stop = [](const char *message) {
        report_ota_progress("error", 0, message, OtaStage::Error);
        s_ota_busy.store(false);
    };
    const auto download_generation = storage::sd_generation();
    const auto same_card = [download_generation] {
        return storage::sd_ready() && storage::sd_generation() == download_generation;
    };
    std::string exp_lower = expected_sha;
    std::transform(exp_lower.begin(), exp_lower.end(), exp_lower.begin(), [](unsigned char c) { return std::tolower(c); });
    const std::string flag = "version=" + ver + "\nsha256=" + exp_lower + "\nsize=" +
                             std::to_string(expected_sz) + "\n";
    const auto pending = read_ota_marker(kOtaFlagPath);
    const auto applied = read_ota_marker(kOtaAppliedPath);
    const auto resume = read_ota_marker(kOtaResumePath);
    if (!pending || !applied || !resume) return stop("无法读取 SD 卡上的升级标记，原文件已保留");
    const bool pending_existing = !pending->empty();
    if ((pending_existing && *pending != flag) || !applied->empty()) {
        return stop("SD 卡已有待处理升级，原文件已保留");
    }

    struct stat st{};
    const bool existing = stat(kOtaBinPath, &st) == 0;
    if ((!existing && errno != ENOENT) ||
        (existing && (!S_ISREG(st.st_mode) || st.st_size < 0 ||
                      static_cast<uint64_t>(st.st_size) > expected_sz))) {
        return stop("无法确认 SD 卡上的旧固件文件，原文件已保留");
    }
    size_t total_written = existing ? static_cast<size_t>(st.st_size) : 0;
    const bool owned_resume = *resume == flag;
    if ((pending_existing && total_written != expected_sz) ||
        (!resume->empty() && !owned_resume && !pending_existing) ||
        (existing && total_written < expected_sz && !owned_resume)) {
        return stop("SD 卡已有其他或不完整的升级文件，原文件已保留");
    }

    if (total_written < expected_sz) {
        const auto space = storage::check_sd_space(expected_sz - total_written);
        if (space != storage::SdSpace::Ready) {
            return stop(space == storage::SdSpace::Insufficient ? "SD 卡空间不足（需留 4 MiB 余量）" :
                        storage::sd_space_message(space));
        }
        if (!same_card()) return stop("SD 卡已更换或断开，请重新下载");
        if (mkdir(kOtaDir, 0777) != 0 && errno != EEXIST) return stop("无法创建 SD 升级目录");
        if (!owned_resume && !write_ota_marker(kOtaResumePath, flag)) return stop("无法保存 SD 升级续传标记");
    }

    constexpr size_t kChunk = 4096;
    constexpr int kAttempts = 4;
    OtaRangeHeader range;
    esp_http_client_config_t hc{};
    hc.url = url.c_str();
    hc.timeout_ms = 15000;
    hc.crt_bundle_attach = esp_crt_bundle_attach;
    hc.buffer_size = kChunk;
    hc.buffer_size_tx = 1024;
    hc.event_handler = check_ota_range_header;
    hc.user_data = &range;

    const bool needs_write = total_written < expected_sz;
    // A complete existing package is always read-only; it does not need 4 MiB of free space.
    const int fd = !same_card() ? -1 :
        open(kOtaBinPath, !needs_write ? O_RDONLY : (existing ? O_RDWR : O_RDWR | O_CREAT | O_EXCL), 0600);
    // Retain the aligned DMA path for both verifying a saved prefix and appending network reads.
    auto *buf = fd >= 0 ? storage::allocate_sd_io_buffer(kChunk) : nullptr;
    psa_hash_operation_t sha_op = PSA_HASH_OPERATION_INIT;
    const char *failure = fd < 0 ? "无法打开 SD 卡上的固件文件" :
        (!buf || psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&sha_op, PSA_ALG_SHA_256) != PSA_SUCCESS)
            ? "初始化下载或校验失败" : nullptr;
    if (!failure) {
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != static_cast<off_t>(total_written)) {
            failure = "SD 卡上的固件文件已变更，请重试";
        }
        size_t hashed = 0;
        while (!failure && hashed < total_written) {
            const size_t wanted = std::min(kChunk, total_written - hashed);
            const ssize_t n = same_card() ? read(fd, buf, wanted) : -1;
            if (n <= 0 || psa_hash_update(&sha_op, buf, static_cast<size_t>(n)) != PSA_SUCCESS) {
                failure = "读取已有固件进行校验失败，原文件已保留";
                break;
            }
            hashed += static_cast<size_t>(n);
        }
    }
    int last_pct = static_cast<int>(total_written * 100ULL / expected_sz);
    if (!failure && total_written && needs_write) {
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_snap.ota_downloaded_bytes = total_written;
        }
        report_ota_progress("downloading", last_pct, "正在续传已有固件…", OtaStage::Downloading);
    }
    int last_log_pct = last_pct;
    bool request_full = false;
    watch_ota::AudioPriority audio_priority{};
    bool yielded = false;
    for (int attempt = 0; attempt < kAttempts && !failure && total_written < expected_sz;) {
        // Give a newly started/rebuffering stream a short head start before
        // the TLS handshake. Never sleep on an open OTA receive window.
        bool network_music = false;
        const int wait_limit = yielded ? 40 : 16;
        for (int poll = 0; poll <= wait_limit; ++poll) {
            const auto music = media::MusicSession::get_instance().snapshot(false);
            network_music = music.can_pause && (music.play_url.starts_with("https://") ||
                                                music.play_url.starts_with("http://"));
            const bool recovering = yielded && (poll < 8 || music.buffer_bytes < 64 * 1024);
            if (!network_music || (!music.buffering && !recovering) || poll == wait_limit || !same_card()) break;
            vTaskDelay(pdMS_TO_TICKS(250));
        }
        yielded = false;
        if (!same_card()) {
            failure = "SD 卡已更换或断开，请重新下载";
            break;
        }
        const size_t offset = request_full ? 0 : total_written;
        range.matches = false;
        auto client = esp_http_client_init(&hc);
        if (!client) {
            failure = "初始化下载客户端失败";
            break;
        }
        esp_err_t err = ESP_OK;
        // Only negotiate the faster profile on the first, otherwise idle
        // transfer. Legacy servers ignore it. Reconnects always use 48 KiB/s.
        const bool music_busy = network_music || ai_agents_is_any_music_playing() ||
            media::MusicDownloader::get_instance().status().state == media::DownloadState::Downloading;
        const bool try_faster = !offset && !audio_priority.yields &&
            watch_ota::request_ramp(attempt, watch_ota::has_expanded_layout(),
                                                      music_busy, s_cam_streaming.load());
        if (try_faster) err = esp_http_client_set_header(client, "X-VoCat-OTA-Profile", "ramp-64-v1");
        if (offset) {
            char header[32];
            snprintf(header, sizeof(header), "bytes=%u-", static_cast<unsigned>(offset));
            snprintf(range.expected, sizeof(range.expected), "bytes %u-%u/%u",
                     static_cast<unsigned>(offset), static_cast<unsigned>(expected_sz - 1),
                     static_cast<unsigned>(expected_sz));
            err = esp_http_client_set_header(client, "Range", header);
        }
        if (err == ESP_OK) err = esp_http_client_open(client, 0);
        int status = 0;
        int received = 0;
        if (err == ESP_OK) {
            const int64_t length = esp_http_client_fetch_headers(client);
            status = esp_http_client_get_status_code(client);
            const auto response = watch_ota::response(status, length, esp_http_client_is_chunked_response(client),
                                                      range.matches, offset, expected_sz);
            const bool full = response == watch_ota::Response::Replace;
            const bool partial = response == watch_ota::Response::Append;
            if (offset && !partial) audio_priority.range_supported = false;
            if (full && total_written) {
                psa_hash_abort(&sha_op);
                if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) != 0 ||
                    psa_hash_setup(&sha_op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
                    failure = "无法重新写入固件文件";
                }
                total_written = 0;
                last_pct = 0;
                last_log_pct = 0;
                {
                    std::lock_guard<std::mutex> lock(s_mu);
                    s_snap.ota_downloaded_bytes = 0;
                }
                report_ota_progress("downloading", 0, "服务器需要从头下载…", OtaStage::Downloading);
            }
            request_full = !full && (request_full || (offset && (status == 206 || status == 416) && !partial));
            // A trickle of data can keep a per-read timeout alive indefinitely.
            // Detect it independently of SD write time and reconnect by Range.
            constexpr int kReadTimeoutMs = 8000;
            esp_http_client_set_timeout_ms(client, kReadTimeoutMs);
            int64_t read_us = 0;
            int64_t write_us = 0;
            size_t window_bytes = 0;
            unsigned stalled_windows = 0;
            int64_t next_audio_check = 0;
            while ((full || partial) && !failure && total_written < expected_sz) {
                const size_t want = std::min(kChunk, expected_sz - total_written);
                const int64_t started = esp_timer_get_time();
                received = esp_http_client_read(client, reinterpret_cast<char *>(buf), static_cast<int>(want));
                const int64_t read_done = esp_timer_get_time();
                read_us += read_done - started;
                if (received <= 0) break;
                const size_t count = static_cast<size_t>(received);
                if (!same_card() || write(fd, buf, count) != received) {
                    failure = "写入 SD 卡失败";
                    break;
                }
                write_us += esp_timer_get_time() - read_done;
                if (psa_hash_update(&sha_op, buf, count) != PSA_SUCCESS) {
                    failure = "计算固件校验值失败";
                    break;
                }
                total_written += count;
                window_bytes += count;
                if (read_done >= next_audio_check) {
                    next_audio_check = read_done + 500000;
                    const auto music = media::MusicSession::get_instance().snapshot(false);
                    const bool streaming = music.can_pause && music.buffer_capacity &&
                        (music.play_url.starts_with("https://") || music.play_url.starts_with("http://")) &&
                        (!music.duration_ms || music.elapsed_ms + 8000ULL < music.duration_ms);
                    if (audio_priority.sample(music.session_epoch, streaming, music.buffer_bytes,
                                              music.buffer_speed_kbps, expected_sz - total_written)) {
                        ESP_LOGW(TAG, "OTA yielding at %u, audio buffer=%u speed=%u kbps",
                                 static_cast<unsigned>(total_written), static_cast<unsigned>(music.buffer_bytes),
                                 static_cast<unsigned>(music.buffer_speed_kbps));
                        yielded = true;
                        break;
                    }
                }
                if (read_us >= kReadTimeoutMs * 1000LL) {
                    const unsigned bps = static_cast<unsigned>(window_bytes * 1000000ULL / read_us);
                    ESP_LOGI(TAG, "OTA read=%u B/s sd=%lu ms bytes=%u attempt=%d ramp=%d",
                             bps, static_cast<unsigned long>(write_us / 1000), static_cast<unsigned>(total_written),
                             attempt + 1, try_faster);
                    // On a resumed connection tolerate short dips. Only renew
                    // a sustained trickle, keeping the last attempt for slow Wi-Fi.
                    stalled_windows = watch_ota::trickling(window_bytes, read_us) ? stalled_windows + 1 : 0;
                    if (watch_ota::retry_slow_link(attempt, window_bytes, read_us,
                                                   expected_sz - total_written, stalled_windows)) break;
                    window_bytes = 0;
                    read_us = write_us = 0;
                }
                const int pct = static_cast<int>(total_written * 100ULL / expected_sz);
                if (pct >= last_log_pct + 10 || pct == 100) {
                    last_log_pct = pct;
                    ESP_LOGI(TAG, "OTA download v%s: %d%% (%u / %u B)",
                             ver.c_str(), pct, static_cast<unsigned>(total_written),
                             static_cast<unsigned>(expected_sz));
                }
                if (pct >= last_pct + 2) {
                    last_pct = pct;
                    {
                        std::lock_guard<std::mutex> lock(s_mu);
                        s_snap.ota_downloaded_bytes = total_written;
                    }
                    char msg[80];
                    snprintf(msg, sizeof(msg), "已下载 %.1f / %.1f MiB",
                             total_written / 1048576.0, expected_sz / 1048576.0);
                    report_ota_progress("downloading", pct, msg, OtaStage::Downloading);
                }
            }
        }
        esp_http_client_cleanup(client);
        if (!failure && total_written < expected_sz) {
            if (yielded) {
                report_ota_progress("downloading", last_pct, "优先缓冲音乐 · 稍后续传", OtaStage::Downloading);
                continue;
            }
            ESP_LOGW(TAG, "OTA attempt %d HTTP=%d err=%d read=%d written=%u/%u",
                     attempt + 1, status, static_cast<int>(err), received,
                     static_cast<unsigned>(total_written), static_cast<unsigned>(expected_sz));
            if (!same_card()) {
                failure = "SD 卡已断开，请重新下载";
            } else if (status == 401 || status == 403 || status == 404 || status == 410) {
                std::lock_guard<std::mutex> lock(s_mu);
                if (s_requested_ota.url == url && s_requested_ota.version == ver) {
                    s_requested_ota = {};
                    s_requested_ota_expires_us = 0;
                }
                failure = "固件地址已失效，请重新获取更新";
            } else if (attempt + 1 < kAttempts) {
                report_ota_progress("downloading", last_pct, "连接中断 · 正在重连", OtaStage::Downloading);
                vTaskDelay(pdMS_TO_TICKS(500 * (attempt + 1)));
            }
        }
        ++attempt;
    }
    free(buf);
    if (fd >= 0) {
        const bool synced = !needs_write || (same_card() && fsync(fd) == 0);
        if (close(fd) != 0 || !synced) {
            if (!failure) failure = "保存固件到 SD 卡失败";
        }
    }
    uint8_t digest[32]{};
    size_t dig_len = 0;
    if (!failure && total_written == expected_sz &&
        (psa_hash_finish(&sha_op, digest, sizeof(digest), &dig_len) != PSA_SUCCESS || dig_len != sizeof(digest))) {
        failure = "计算固件校验值失败";
    }
    psa_hash_abort(&sha_op);
    if (!same_card()) failure = "SD 卡已更换或断开，请重新下载";
    if (failure || total_written != expected_sz) {
        return stop(failure ? failure : "多次重连后仍未完成 · 可重试续传");
    }
    const auto discard_bad_owned_transfer = [&] {
        if (!same_card() || pending_existing) return false;
        const auto current_pending = read_ota_marker(kOtaFlagPath);
        const auto current_resume = read_ota_marker(kOtaResumePath);
        if (!current_pending || !current_pending->empty() || !current_resume || *current_resume != flag) return false;
        return unlink(kOtaBinPath) == 0; // Keep our identity marker so the next attempt can restart.
    };

    char actual_sha_hex[65]{};
    for (size_t i = 0; i < sizeof(digest); ++i) {
        snprintf(actual_sha_hex + i * 2, 3, "%02x", digest[i]);
    }
    report_ota_progress("verifying", 100, "下载完成 · 正在校验", OtaStage::Verifying);

    if (actual_sha_hex != exp_lower) {
        ESP_LOGE(TAG, "OTA SHA256 mismatch");
        return stop(discard_bad_owned_transfer() ? "固件校验失败 · 请重新下载" : "固件校验失败 · 原文件已保留");
    }

    // A cached link can outlive a layout migration. Bind the verified file
    // itself to the selected release before the loader can see an install flag.
    esp_app_desc_t desc{};
    FILE *package = same_card() ? fopen(kOtaBinPath, "rb") : nullptr;
    const bool valid_app = package &&
        fseek(package, sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), SEEK_SET) == 0 &&
        fread(&desc, sizeof(desc), 1, package) == 1 && desc.magic_word == ESP_APP_DESC_MAGIC_WORD &&
        std::strncmp(desc.project_name, esp_app_get_description()->project_name, sizeof(desc.project_name)) == 0 &&
        std::strncmp(desc.version, ver.c_str(), sizeof(desc.version)) == 0;
    if (package) fclose(package);
    if (!valid_app || !watch_ota::layout_accepts(ver, watch_ota::has_expanded_layout())) {
        return stop("无法确认固件与本机及目标版本匹配，原文件已保留");
    }
    if (!same_card() || (!pending_existing && !write_ota_marker(kOtaFlagPath, flag))) {
        return stop("写入 SD 升级标记失败，已校验文件保留");
    }
    if (!same_card()) return stop("SD 卡已更换或断开，请重新校验");
    const auto current_resume = read_ota_marker(kOtaResumePath);
    if (current_resume && *current_resume == flag) unlink(kOtaResumePath);

    /* Check if two-stage Recovery Loader (`factory` != running `ota_0`) is present */
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *loader = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    const esp_partition_t *ota0 = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);

    if (loader && ota0 && running && running->address == ota0->address) {
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_snap.ota_downloaded_bytes = total_written;
            s_snap.ota_total_bytes = total_written;
            s_snap.ota_ready_to_install = true;
            s_verified_sd_generation = download_generation;
            s_verified_ota_flag = flag;
            if (s_requested_ota.url == url && s_requested_ota.version == ver) {
                s_requested_ota = {};
                s_requested_ota_expires_us = 0;
            }
        }
        if (auto_reboot) {
            report_ota_progress("rebooting", 100, "校验通过 · 即将重启升级", OtaStage::ReadyReboot);
            s_ota_busy.store(false);
            CloudClient::get_instance().confirm_and_install_ota();
            return;
        }
        report_ota_progress("ready", 100, "新版本已下载校验完成 · 可立即重启更新", OtaStage::ReadyReboot);
        watch_alarm::AlarmManager::get_instance().push_notification(
            "系统更新就绪", "v" + ver + " 已下载完成, 可立即重启安装", "系统更新");
        show_ota_ready_modal(ver, total_written);
    } else {
        report_ota_progress("error", 100, "包已校验 · 请先USB刷新出厂包", OtaStage::Error);
    }

    s_ota_busy.store(false);
}

void download_and_flash_wake_word(void *arg)
{
    std::unique_ptr<WakeWordJobArgs> job(static_cast<WakeWordJobArgs *>(arg));
    const auto fail = [&](const std::string &msg) {
        emit_wake_word_progress("error", 0, msg, job->from_label, job->to_label);
        watch_alarm::AlarmManager::get_instance().push_notification("唤醒词更换失败", msg, "系统更新");
        Display::get_instance().send_display_task([]() { hide_ww_overlay_on_ui(); });
        s_ww_busy.store(false);
    };

    show_wake_word_progress_ui(job->to_label, "正在连接云端下载模型...", 5);
    emit_wake_word_progress("downloading", 5, "正在下载唤醒词模型...", job->from_label, job->to_label);

    uint8_t *psram_buf = static_cast<uint8_t *>(heap_caps_malloc(job->size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!psram_buf) {
        fail("运行内存不足，无法缓冲唤醒词模型");
        return;
    }

    esp_http_client_config_t hc{};
    hc.url = job->url.c_str();
    hc.timeout_ms = 20000;
    hc.crt_bundle_attach = esp_crt_bundle_attach;
    hc.buffer_size = 8192;
    hc.buffer_size_tx = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&hc);
    if (!client) {
        heap_caps_free(psram_buf);
        fail("初始化下载客户端失败");
        return;
    }

    bool dl_ok = false;
    size_t received = 0;
    std::string actual_sha_hex;

    if (esp_http_client_open(client, 0) == ESP_OK) {
        const int64_t content_len = esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        const size_t target_len = (content_len > 0) ? static_cast<size_t>(content_len) : job->size;
        if (status == 200 && content_len >= 0 && target_len == job->size) {
            psa_hash_operation_t sha_op = PSA_HASH_OPERATION_INIT;
            int last_pct = 5;
            bool io_err = psa_crypto_init() != PSA_SUCCESS ||
                          psa_hash_setup(&sha_op, PSA_ALG_SHA_256) != PSA_SUCCESS;
            while (!io_err && received < job->size) {
                const size_t want = std::min<size_t>(8192, job->size - received);
                const int n = esp_http_client_read(client, reinterpret_cast<char *>(psram_buf + received), static_cast<int>(want));
                if (n < 0) { io_err = true; break; }
                if (n == 0) break;
                if (psa_hash_update(&sha_op, psram_buf + received, static_cast<size_t>(n)) != PSA_SUCCESS) {
                    io_err = true;
                    break;
                }
                received += static_cast<size_t>(n);
                const int pct = std::min(75, 5 + static_cast<int>((received * 70ULL) / job->size));
                if (pct >= last_pct + 10 || received == job->size) {
                    last_pct = pct;
                    char mbuf[64];
                    snprintf(mbuf, sizeof(mbuf), "正在下载 %.0f / %.0f KB",
                             static_cast<double>(received) / 1024.0, static_cast<double>(job->size) / 1024.0);
                    show_wake_word_progress_ui(job->to_label, mbuf, pct);
                    emit_wake_word_progress("downloading", pct, mbuf, job->from_label, job->to_label);
                }
            }
            uint8_t digest[32] = {};
            size_t dig_len = 0;
            const auto hr = io_err ? PSA_ERROR_BAD_STATE : psa_hash_finish(&sha_op, digest, sizeof(digest), &dig_len);
            psa_hash_abort(&sha_op);
            if (!io_err && received == job->size && hr == PSA_SUCCESS && dig_len == sizeof(digest)) {
                char hex[65] = {};
                for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
                actual_sha_hex = hex;
                dl_ok = true;
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);

    if (!dl_ok) {
        heap_caps_free(psram_buf);
        fail("唤醒词模型下载中断，请重试");
        return;
    }

    show_wake_word_progress_ui(job->to_label, "下载完成 · 正在校验完整性", 80);
    emit_wake_word_progress("verifying", 80, "下载完成，正在校验 SHA-256 与模型结构", job->from_label, job->to_label);

    std::string exp_lower = job->sha256;
    std::transform(exp_lower.begin(), exp_lower.end(), exp_lower.begin(), [](unsigned char c) { return std::tolower(c); });
    if (actual_sha_hex != exp_lower || !watch_audio::wake_model::validate_buffer(psram_buf, job->size)) {
        heap_caps_free(psram_buf);
        fail("唤醒词模型校验未通过，已安全中止");
        return;
    }

    show_wake_word_progress_ui(job->to_label, "正在写入唤醒词分区...", 90);
    emit_wake_word_progress("flashing", 90, "校验通过，正在写入 model 分区...", job->from_label, job->to_label);

    /* Stop music & agent/AFE pipeline cleanly before unmapping and erasing `model` partition.
     * AgentManager::TriggerGeneralAction(Stop) posts asynchronously and returns immediately,
     * so synchronously wait until the agent state machine reaches Ready/Activated and the
     * audio recorder/AFE handle is completely destroyed (never racing spi_flash_munmap!). */
    Display::get_instance().wake_screen("wake_word_flash");
    media::MusicSession::get_instance().control("stop");
    ai_agents_prepare_wake_word_flash();
    using AgentHelper = esp_brookesia::service::helper::AgentManager;
    if (AgentHelper::is_running()) {
        AgentHelper::call_function_sync(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Stop)
        );
    }
    auto &audio_dev = esp_brookesia::hal::AudioDevice::get_instance();
    const int64_t stop_t0 = esp_timer_get_time();
    constexpr int64_t kStopTimeoutUs = 5000000LL;
    bool agent_idle = false;
    while ((esp_timer_get_time() - stop_t0) < kStopTimeoutUs) {
        bool state_stopped = !AgentHelper::is_running();
        if (!state_stopped) {
            auto st = AgentHelper::call_function_sync<std::string>(AgentHelper::FunctionId::GetGeneralState);
            if (st) {
                const std::string &s = st.value();
                state_stopped = (s == "Ready" || s == "Activated" || s == "TimeSyncing" || s == "Activating");
            }
        }
        if (state_stopped && !ai_agents_is_started() && !audio_dev.is_encoder_started()) {
            if (audio_dev.has_recorder_handle()) {
                ESP_LOGW(TAG, "Agent stopped with parked recorder handle; force-closing before model flash");
                (void)audio_dev.force_close_recorder();
            }
            if (!audio_dev.has_recorder_handle()) {
                agent_idle = true;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    const long stop_ms = static_cast<long>((esp_timer_get_time() - stop_t0) / 1000LL);
    if (!agent_idle || audio_dev.has_recorder_handle()) {
        ESP_LOGE(TAG, "Timed out waiting for agent/recorder stop (%ld ms, started=%d, enc=%d, rec=%d); aborting flash",
                 stop_ms, (int)ai_agents_is_started(), (int)audio_dev.is_encoder_started(),
                 (int)audio_dev.has_recorder_handle());
        heap_caps_free(psram_buf);
        ai_agents_finish_wake_word_flash_abort();
        fail("语音引擎未停止，已安全取消写入");
        return;
    }
    ESP_LOGI(TAG, "Agent & recorder stopped cleanly in %ld ms; flashing model partition safely", stop_ms);

    std::string flash_err;
    const bool flashed = watch_audio::wake_model::flash_partition_cache_safe(psram_buf, job->size, exp_lower, flash_err);
    heap_caps_free(psram_buf);
    if (!flashed) {
        ai_agents_finish_wake_word_flash_abort();
        fail(flash_err.empty() ? "写入 model 分区失败" : flash_err);
        return;
    }

    show_wake_word_progress_ui(job->to_label, "更换完成 · 即将重启生效", 100);
    emit_wake_word_progress("rebooting", 100, "写入校验通过，手表正在重启生效", job->from_label, job->to_label);
    vTaskDelay(pdMS_TO_TICKS(750));
    esp_restart();
}

void confirm_requested_wake_word(uint32_t revision)
{
    WakeWordJobArgs req;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (revision != s_ww_request_rev) return;
        if (s_snap.bound && s_pending_unbind.load() < 0 && esp_timer_get_time() < s_requested_ww_expires_us) {
            req = s_requested_ww;
        }
    }
    if (req.url.empty()) {
        hide_ww_overlay_on_ui();
        emit_wake_word_progress("error", 0, "更换请求已过期，请在网页重新下发");
        return;
    }
    if (watch_intercom::busy() || !reserve_ota_operation(s_ww_busy)) {
        hide_ww_overlay_on_ui();
        emit_wake_word_progress("error", 0, "手表正在通话或执行其他更新，请稍后再试", req.from_label, req.to_label);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (revision != s_ww_request_rev || s_pending_unbind.load() >= 0 || !s_snap.bound ||
            esp_timer_get_time() >= s_requested_ww_expires_us) {
            s_ww_busy.store(false);
            return;
        }
        s_requested_ww = {};
        s_requested_ww_expires_us = 0;
    }
    show_wake_word_progress_ui(req.to_label, "准备下载唤醒词模型...", 2);
    auto *heap_job = new (std::nothrow) WakeWordJobArgs(std::move(req));
    if (!heap_job) {
        hide_ww_overlay_on_ui();
        emit_wake_word_progress("error", 0, "内存不足，请稍后重试", req.from_label, req.to_label);
        s_ww_busy.store(false);
        return;
    }
    if (!queue_ota_operation(download_and_flash_wake_word, heap_job)) {
        emit_wake_word_progress("error", 0, "更新队列忙碌，请稍后重试", heap_job->from_label, heap_job->to_label);
        delete heap_job;
        hide_ww_overlay_on_ui();
        s_ww_busy.store(false);
    }
}

void cancel_requested_wake_word(uint32_t revision)
{
    std::string from_lbl, to_lbl;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (revision != s_ww_request_rev) return;
        from_lbl = s_requested_ww.from_label;
        to_lbl = s_requested_ww.to_label;
        s_requested_ww = {};
        s_requested_ww_expires_us = 0;
    }
    if (!to_lbl.empty()) {
        emit_wake_word_progress("cancelled", 0, "手表端点击了稍后，已取消本次更换", from_lbl, to_lbl);
    }
}

/* ================= RFC-6455 TLS WEBSOCKET TRANSPORT (PSRAM STACK) ================= */
bool tls_write_all(esp_tls_t *tls, const uint8_t *data, size_t len)
{
    // Bound individual TLS writes so a JPEG does not try to fill the TCP queue at once.
    constexpr size_t record_bytes = 8192;
    const int64_t deadline = esp_timer_get_time() + 3000000;
    size_t sent = 0;
    while (sent < len && s_running.load()) {
        const int r = esp_tls_conn_write(tls, data + sent, std::min(len - sent, record_bytes));
        if (r > 0) {
            sent += static_cast<size_t>(r);
        } else if (r == ESP_TLS_ERR_SSL_WANT_WRITE || r == ESP_TLS_ERR_SSL_WANT_READ) {
            if (esp_timer_get_time() >= deadline) {
                ESP_LOGW(TAG, "TLS write stalled (%zu/%zu bytes)", sent, len);
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        } else {
            ESP_LOGW(TAG, "TLS write failed (%d at %zu/%zu bytes)", r, sent, len);
            return false;
        }
    }
    return sent == len;
}

bool tls_read_exact(esp_tls_t *tls, uint8_t *buf, size_t len, int timeout_ms)
{
    size_t got = 0;
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
    while (got < len && s_running.load()) {
        int r = esp_tls_conn_read(tls, reinterpret_cast<char *>(buf + got), len - got);
        if (r > 0) {
            got += static_cast<size_t>(r);
        } else if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (esp_timer_get_time() >= deadline) return false;
            vTaskDelay(pdMS_TO_TICKS(2));
        } else {
            return false;
        }
    }
    return got == len;
}

bool ws_send_frame(esp_tls_t *tls, uint8_t opcode, const uint8_t *payload, size_t len)
{
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = static_cast<uint8_t>(0x80 | (opcode & 0x0F));
    if (len < 126) {
        hdr[hlen++] = static_cast<uint8_t>(0x80 | len);
    } else if (len <= 65535) {
        hdr[hlen++] = static_cast<uint8_t>(0x80 | 126);
        hdr[hlen++] = static_cast<uint8_t>((len >> 8) & 0xFF);
        hdr[hlen++] = static_cast<uint8_t>(len & 0xFF);
    } else if (len <= kCloudCamMaxFrameBytes) {
        hdr[hlen++] = 0x80 | 127;
        for (int shift = 56; shift >= 0; shift -= 8) {
            hdr[hlen++] = static_cast<uint8_t>(static_cast<uint64_t>(len) >> shift);
        }
    } else {
        return false;
    }
    uint8_t mask[4];
    esp_fill_random(mask, 4);
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    if (len == 0) return tls_write_all(tls, hdr, hlen);

    const size_t wire_len = hlen + len;
    if (wire_len > s_ws_mask_cap) {
        uint8_t *nb = static_cast<uint8_t *>(
            heap_caps_realloc(s_ws_mask_buf, wire_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!nb) return false;
        s_ws_mask_buf = nb;
        s_ws_mask_cap = wire_len;
    }
    memcpy(s_ws_mask_buf, hdr, hlen);
    for (size_t i = 0; i < len; ++i) {
        s_ws_mask_buf[hlen + i] = payload[i] ^ mask[i & 3];
    }
    return tls_write_all(tls, s_ws_mask_buf, wire_len);
}

std::atomic<bool> s_doodle_sync_requested{false};

// Keep mailbox delivery separate from the bounded, best-effort telemetry queue.
// One frame per pass; failed read/delete writes remain pending across reconnect.
bool flush_doodle(esp_tls_t *tls, int64_t now_us)
{
    if (watch_doodle::expire_outgoing(now_us, false)) Display::get_instance().on_doodle_list_changed();
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!s_snap.connected || !s_snap.bound || s_pending_unbind.load() >= 0) return true;
    }
    watch_doodle::SyncItem item;
    if (!watch_doodle::next_sync(s_binding_generation.load(), now_us, item)) return true;
    const auto id = std::to_string(item.id);
    std::string out;
    if (item.kind == watch_doodle::SyncKind::Send) {
        // Only decimal IDs and locally encoded standard base64 enter this frame.
        out = "{\"type\":\"doodle_send\",\"req_id\":\"" + id + "\",\"data\":\"" + item.b64 + "\"}";
    } else {
        const char *type = item.kind == watch_doodle::SyncKind::Read ? "doodle_read" : "doodle_delete";
        out = std::string("{\"type\":\"") + type + "\",\"id\":" + id + "}";
    }
    if (!ws_send_frame(tls, 0x01, reinterpret_cast<const uint8_t *>(out.data()), out.size())) return false;
    watch_doodle::sync_transmitted(item);
    return true;
}

void reset_cloud_cam_locked(monitor_history::State reason, bool transfer = false)
{
    s_cam_streaming.store(false, std::memory_order_release);
    ++s_cam_generation;
    s_cam_frame_sent_us.store(0);
    s_cam_pending_jpeg.clear();
    if (s_remote_view.exchange(false)) {
        if (!transfer) watch_audio::set_owner(watch_audio::AudioOwner::Monitor, false);
        // Also covers a lost keepalive, a failed camera and a replacement viewer.
        watch_intercom::cancel_monitor();
        monitor_history::finish(reason);
    }
}

void stop_cloud_cam_stream(monitor_history::State reason = monitor_history::State::Finished)
{
    std::lock_guard<std::mutex> lock(s_cam_mu);
    reset_cloud_cam_locked(reason);
}

void run_cloud_cam_stream()
{
    std::vector<uint8_t> jpg;
    jpg.reserve(24 * 1024);
    while (s_running.load()) {
        uint32_t generation;
        uint32_t monitor_epoch;
        {
            std::lock_guard<std::mutex> lock(s_cam_mu);
            if (!s_cam_streaming.load()) break;
            generation = s_cam_generation.load();
            monitor_epoch = s_remote_view.load() ? s_monitor_epoch.load() : 0;
        }
        const auto current = [generation] {
            return s_running.load() && s_cam_streaming.load() && s_cam_generation.load() == generation;
        };
        const auto show_deadline = esp_timer_get_time() + 2500000;
        while (monitor_epoch && current() && !watch_intercom::monitor_notice_shown(monitor_epoch) &&
               esp_timer_get_time() < show_deadline) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (!current()) continue;
        // Report no images until the device has notified the user and background
        // playback has yielded. Never wait for audio while holding s_cam_mu.
        if (monitor_epoch && (!watch_intercom::monitor_notice_shown(monitor_epoch) || !watch_audio::sync_focus())) {
            CloudClient::get_instance().end_viewing("unavailable", monitor_epoch);
            continue;
        }
        if (!current()) continue;
        ESP_LOGI(TAG, "Cloud camera monitor starting (fps=%d q=%d)", s_cam_fps.load(), s_cam_quality.load());
        if (!camera_capture::acquire(camera_capture::Lease::CloudStream)) {
            ESP_LOGW(TAG, "Cloud camera acquire failed");
            if (monitor_epoch) {
                CloudClient::get_instance().end_viewing("unavailable", monitor_epoch);
            } else {
                std::lock_guard<std::mutex> lock(s_cam_mu);
                if (current()) reset_cloud_cam_locked(monitor_history::State::Unavailable);
            }
            continue;
        }
        uint32_t last_sequence = 0;
        const int64_t first_frame_start = esp_timer_get_time();
        while (current()) {
            const int64_t now_us = esp_timer_get_time();
            if (now_us - s_cam_last_ka_us.load(std::memory_order_acquire) > 18000000LL) {
                std::lock_guard<std::mutex> lock(s_cam_mu);
                if (!current()) break;
                if (now_us - s_cam_last_ka_us.load(std::memory_order_acquire) > 18000000LL) {
                    ESP_LOGI(TAG, "Cloud camera monitor keepalive timeout, stopping");
                    reset_cloud_cam_locked(monitor_history::State::Offline);
                    break;
                }
            }
            const bool touch_busy = Display::get_instance().is_interaction_busy();
            const bool calling = watch_intercom::video_call();
            const bool audio_live = watch_intercom::connected();
            const int fps = calling ? 10 : std::clamp(s_cam_fps.load(std::memory_order_acquire), 1,
                                                      touch_busy ? 5 : (audio_live ? 10 : 18));
            const uint32_t sequence = camera_capture::frame_count();
            if (sequence == last_sequence) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            const int q = std::clamp(s_cam_quality.load(std::memory_order_acquire), 30, 82);
            const int64_t t0 = esp_timer_get_time();
            jpg.clear();
            size_t frame_bytes = 0;
            if (camera_capture::capture_jpeg_frame(jpg, q, false) && !jpg.empty() &&
                jpg.size() <= kCloudCamMaxFrameBytes) {
                if (!last_sequence) ESP_LOGI(TAG, "First cloud JPEG after camera acquire: %lld ms, %u bytes",
                                             (esp_timer_get_time() - first_frame_start) / 1000, static_cast<unsigned>(jpg.size()));
                last_sequence = sequence;
                frame_bytes = jpg.size();
                std::lock_guard<std::mutex> lock(s_cam_mu);
                if (!current()) break;
                s_cam_pending_jpeg.swap(jpg);
            }
            const int elapsed_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000LL);
            // Leave nominal capacity on the 5 Mbps relay for TLS overhead, control traffic, and real-time voice audio.
            const int64_t budget = (calling || audio_live) ? 2'400'000 : kCloudCamVideoBitsPerSecond;
            const int bandwidth_ms = static_cast<int>((frame_bytes * 8000LL + budget - 1) / budget);
            const int target_ms = std::max(1000 / fps, bandwidth_ms);
            const int wait_ms = std::max(4, target_ms - elapsed_ms);
            vTaskDelay(pdMS_TO_TICKS(wait_ms));
        }

        camera_capture::release(camera_capture::Lease::CloudStream);
    }
    ai_agents_refresh_bt_emote_banner();
    ESP_LOGI(TAG, "Cloud camera monitor stopped");
}

void cloud_cam_worker(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (s_cam_streaming.load() && s_running.load()) run_cloud_cam_stream();
    }
}

void send_monitor_stopped(const std::string &id, const char *reason)
{
    auto *event = cJSON_CreateObject();
    cJSON_AddStringToObject(event, "type", "monitor_stopped");
    cJSON_AddStringToObject(event, "view_id", id.c_str());
    cJSON_AddStringToObject(event, "reason", reason);
    enqueue_tx(json_to_string_free(event));
}

bool start_cloud_cam_stream(int fps, int quality, bool remote, const std::string &id)
{
    bool is_bound = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        is_bound = s_snap.bound;
    }
    if (!is_bound) {
        ESP_LOGW(TAG, "Ignoring cloud cam start: device is not bound");
        return false;
    }
    std::lock_guard<std::mutex> lock(s_cam_mu);
    if (remote && !CloudClient::get_instance().monitoring_allowed()) return false;
    if (remote && !s_paused_view_id.empty() && id == s_paused_view_id) return false;
    if (remote && s_cam_streaming.load() && !s_remote_view.load()) return false;
    const bool new_stream = !s_cam_streaming.load() || s_remote_view.load() != remote || s_view_id != id;
    const bool new_view = remote && new_stream;
    if (new_stream) {
        reset_cloud_cam_locked(monitor_history::State::Finished, new_view);
    }
    const auto epoch = new_view ? ++s_monitor_epoch : s_monitor_epoch.load();
    s_view_id = id;
    s_remote_view.store(remote);
    s_cam_fps.store(std::clamp(fps, 1, 18), std::memory_order_release);
    s_cam_quality.store(std::clamp(quality, 30, 82), std::memory_order_release);
    s_cam_last_ka_us.store(esp_timer_get_time(), std::memory_order_release);
    s_cam_streaming.store(true, std::memory_order_release);
    if (s_cam_task == nullptr && xTaskCreatePinnedToCoreWithCaps(
            cloud_cam_worker, "cloud_cam", 8 * 1024, nullptr, 5, &s_cam_task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "Failed to spawn cloud_cam worker");
        s_cam_streaming.store(false, std::memory_order_release);
        s_remote_view.store(false);
        watch_audio::set_owner(watch_audio::AudioOwner::Monitor, false);
        return false;
    }
    if (new_view && !watch_intercom::monitor_started(epoch)) {
        s_cam_streaming.store(false);
        s_remote_view.store(false);
        watch_audio::set_owner(watch_audio::AudioOwner::Monitor, false);
        return false;
    }
    if (new_view) {
        watch_audio::set_owner(watch_audio::AudioOwner::Monitor, true);
        monitor_history::begin();
    }
    xTaskNotifyGive(s_cam_task);
    return true;
}

bool ws_handshake(esp_tls_t *tls)
{
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    unsigned char b64[32] = {};
    size_t olen = 0;
    mbedtls_base64_encode(b64, sizeof(b64), &olen, rnd, sizeof(rnd));

    char req[384];
    int n = snprintf(req, sizeof(req),
                     "GET /ws/device HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n\r\n",
                     kCloudHost, reinterpret_cast<const char *>(b64));
    if (!tls_write_all(tls, reinterpret_cast<const uint8_t *>(req), static_cast<size_t>(n))) {
        return false;
    }

    std::string resp;
    resp.reserve(512);
    char ch = 0;
    const int64_t deadline = esp_timer_get_time() + 8000000LL;
    while (resp.size() < 1024 && esp_timer_get_time() < deadline) {
        int r = esp_tls_conn_read(tls, &ch, 1);
        if (r == 1) {
            resp.push_back(ch);
            if (resp.size() >= 4 && resp.compare(resp.size() - 4, 4, "\r\n\r\n") == 0) {
                break;
            }
        } else if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            return false;
        }
    }
    return resp.find(" 101 ") != std::string::npos;
}

/* Returns: 1 = frame read, 0 = timeout (no data), -1 = error/closed */
int ws_poll_frame(esp_tls_t *tls, uint8_t &opcode, std::string &payload, int timeout_ms)
{
    if (esp_tls_get_bytes_avail(tls) <= 0) {
        int fd = -1;
        if (esp_tls_get_conn_sockfd(tls, &fd) != ESP_OK || fd < 0) return -1;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int sr = select(fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sr == 0) return 0;
        if (sr < 0) return -1;
    }

    uint8_t h[2] = {};
    if (!tls_read_exact(tls, h, 2, 3000)) return -1;
    opcode = h[0] & 0x0F;
    const bool masked = (h[1] & 0x80) != 0;
    uint64_t plen = h[1] & 0x7F;
    if (plen == 126) {
        uint8_t ext[2] = {};
        if (!tls_read_exact(tls, ext, 2, 3000)) return -1;
        plen = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
    } else if (plen == 127) {
        uint8_t ext[8] = {};
        if (!tls_read_exact(tls, ext, 8, 3000)) return -1;
        plen = 0;
        for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
    }
    uint8_t mask[4] = {};
    if (masked && !tls_read_exact(tls, mask, 4, 3000)) return -1;
    if (plen > 98304) return -1;

    payload.resize(static_cast<size_t>(plen));
    if (plen > 0) {
        if (!tls_read_exact(tls, reinterpret_cast<uint8_t *>(payload.data()), static_cast<size_t>(plen), 5000)) {
            return -1;
        }
        if (masked) {
            for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= mask[i & 3];
        }
    }
    return 1;
}

bool valid_doodle_id(const cJSON *id)
{
    return cJSON_IsNumber(id) && id->valuedouble >= 1 && id->valuedouble < 9000000000.0 &&
           static_cast<uint64_t>(id->valuedouble) == id->valuedouble;
}

uint32_t doodle_timestamp(const cJSON *ts)
{
    return cJSON_IsNumber(ts) && ts->valuedouble >= 0 && ts->valuedouble <= UINT32_MAX ?
        static_cast<uint32_t>(ts->valuedouble) : 0u;
}

void handle_server_json(const std::string &raw)
{
    cJSON *msg = cJSON_Parse(raw.c_str());
    if (!msg) return;

    const char *mtype_c = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "type"));
    const std::string mtype = mtype_c ? mtype_c : "";

    const auto *gen = cJSON_GetObjectItemCaseSensitive(msg, "binding_generation");
    const int32_t generation = cJSON_IsNumber(gen) && gen->valuedouble == gen->valueint && gen->valueint >= 0 ?
        gen->valueint : -1;
    const bool owner_event = mtype == "doodle_arrive" || mtype == "doodle_sent" || mtype == "doodle_deleted" ||
        mtype == "game_global_best" || mtype == "rpc" || mtype == "intercom_invite" || mtype == "cam_stream";
    if (owner_event) {
        std::lock_guard state(s_mu);
        if (!owner_session_locked() || (gen && generation != s_binding_generation.load())) {
            cJSON_Delete(msg);
            return;
        }
    }
    if ((mtype == "welcome" || mtype == "unbound" || mtype == "bind_ack") &&
        (generation < 0 || (mtype == "welcome" && !cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(msg, "bound"))))) {
        ESP_LOGW(TAG, "Invalid cloud binding frame; preserving local state");
        s_force_reconnect.store(true);
        cJSON_Delete(msg);
        return;
    }
    if (mtype == "reclaim_code" && !s_session_welcomed.load()) {
        const auto *code = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "code"));
        if (code && std::strlen(code) == 8 && std::strspn(code, "0123456789") == 8) {
            watch_game::set_global_best_binding(false);
            watch_doodle::reconcile_binding(-1);
            std::lock_guard<std::mutex> lock(s_mu);
            invalidate_owner_work_locked();
            s_binding_generation.store(-1);
            s_snap.reclaim_code = code;
            s_snap.bound = false;
            s_snap.owner.clear();
            s_snap.last_error.clear();
            s_auth_rejected.store(false);
            s_binding_verified.store(true, std::memory_order_release);
        }
    } else if (mtype == "welcome") {
        const bool bound = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "bound"));
        const char *owner = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "owner"));
        const char *ch = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "ota_channel"));
        if (cJSON *jts = cJSON_GetObjectItemCaseSensitive(msg, "ts"); cJSON_IsNumber(jts)) {
            watch_clock::apply_time(static_cast<std::time_t>(jts->valuedouble), watch_clock::Source::Cloud);
        }
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_snap.reclaim_code.clear();
            s_snap.internet_offline = false;
            if (ch && s_snap.ota_channel != ch) {
                s_snap.ota_channel = ch;
                s_next_ota_check_us.store(0);
            }
            s_snap.last_error.clear();
        }
        s_consec_offline_probes = 0;
        s_last_internet_ok_us.store(esp_timer_get_time(), std::memory_order_relaxed);
        s_user_probe_us.store(0, std::memory_order_relaxed);
        reconcile_unbind(bound, generation, owner, true);
        s_auth_rejected.store(false, std::memory_order_release);
        ESP_LOGI(TAG, "Cloud welcome: bound=%d owner=%s ch=%s", bound ? 1 : 0, owner ? owner : "", ch ? ch : "stable");
        if (!bound) {
            maybe_show_first_boot_guide();
        }
    } else if (mtype == "bind_request") {
        const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "req_id"));
        const char *uname = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "username"));
        const char *code = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "code"));
        cJSON *jexp = cJSON_GetObjectItemCaseSensitive(msg, "expires_in");
        const int exp = cJSON_IsNumber(jexp) ? jexp->valueint : 60;
        const bool reclaim = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "reclaim"));
        if (rid && *rid && uname && code) {
            bool allowed;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                allowed = reclaim ? !s_snap.reclaim_code.empty() : s_session_welcomed.load();
                if (allowed) {
                    s_bind_pending_id = rid;
                    s_bind_reply.clear();
                }
            }
            if (allowed) show_bind_confirm_overlay(rid, uname, code, exp, reclaim);
        }
    } else if (mtype == "bind_cancel") {
        const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "req_id"));
        std::string cancelled;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            if (!rid || s_bind_pending_id == rid) {
                cancelled.swap(s_bind_pending_id);
                s_bind_reply.clear();
            }
        }
        if (!cancelled.empty()) Display::get_instance().send_display_task([cancelled]() {
            if (s_bind_req_id == cancelled) hide_bind_overlay_on_ui();
        });
    } else if (mtype == "bind_ack") {
        const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "req_id"));
        {
            std::lock_guard<std::mutex> lock(s_mu);
            if (s_bind_pending_id.empty() || (rid && s_bind_pending_id != rid)) {
                cJSON_Delete(msg);
                return;
            }
            s_bind_pending_id.clear();
            s_bind_reply.clear();
            s_snap.reclaim_code.clear();
        }
        const char *st = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "status"));
        const char *owner = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "owner"));
        if (st && std::strcmp(st, "approved") == 0) {
            reconcile_unbind(true, generation, owner);
            watch_alarm::AlarmManager::get_instance().push_notification("云端绑定成功", "已绑定账号: " + std::string(owner ? owner : ""), "云端");
            watch_config::update_and_save([](watch_config::Config &c) { c.cloud_guide_seen = true; });
            Display::get_instance().send_display_task([]() {
                hide_guide_overlay_on_ui();
                if (!watch_intercom::foreground_call() &&
                    CloudClient::get_instance().snapshot().xiaozhi_state != "activated") {
                    Display::get_instance().open_binding_or_update(true);
                }
            });
        }
    } else if (mtype == "intercom_invite" || mtype == "intercom_cancel") {
        const char *token = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "token"));
        if (token && mtype == "intercom_cancel") watch_intercom::cancel(token);
        if (token && mtype == "intercom_invite" && CloudClient::get_instance().snapshot().bound) {
            const auto decline = [](const std::string &key, const char *reason) {
                cJSON *event = cJSON_CreateObject();
                cJSON_AddStringToObject(event, "type", "intercom_decline");
                cJSON_AddStringToObject(event, "token", key.c_str());
                cJSON_AddStringToObject(event, "reason", reason);
                enqueue_tx(json_to_string_free(event));
            };
            const auto snap = CloudClient::get_instance().snapshot();
            const bool monitor = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "monitor"));
            const bool video = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "video"));
            uint32_t monitor_epoch = 0;
            if (monitor && !video) {
                const auto *view = cJSON_GetObjectItemCaseSensitive(msg, "view_id");
                const char *id = cJSON_GetStringValue(view);
                std::lock_guard lock(s_cam_mu);
                // Older servers omit view_id. Even then, bind this invitation to
                // the current local view and never follow the next viewer.
                if (!view || (id && s_view_id == id)) monitor_epoch = CloudClient::get_instance().viewing_epoch();
            }
            if (monitor && (!monitor_epoch || !CloudClient::get_instance().monitoring_allowed())) decline(token, "watch_monitor_disabled");
            else if (s_pending_unbind.load() >= 0) decline(token, "watch_busy");
            else if (s_ota_installing.load() ||
                     (s_ota_busy.load() && (snap.ota_stage == OtaStage::Downloading ||
                                            snap.ota_stage == OtaStage::Verifying))) decline(token, "watch_ota_active");
            else watch_intercom::invite(token, video, monitor_epoch, decline, [](const std::string &key) {
                    cJSON *event = cJSON_CreateObject();
                    if (!event) return;
                    cJSON_AddStringToObject(event, "type", "intercom_answering");
                    cJSON_AddStringToObject(event, "token", key.c_str());
                    enqueue_tx(json_to_string_free(event));
                });
        }
    } else if (mtype == "unbound") {
        reconcile_unbind(false, generation);
        abort_cloud_upload();
        stop_cloud_cam_stream();
        watch_intercom::cancel();
        watch_alarm::AlarmManager::get_instance().push_notification("云端已解绑", "此手表已解除云端账号绑定", "云端");
    } else if (mtype == "cam_stream") {
        const char *act = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "action"));
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "view_id"));
        if (act && std::strcmp(act, "start") == 0 && s_pending_unbind.load() < 0 && CloudClient::get_instance().snapshot().bound) {
            cJSON *jfps = cJSON_GetObjectItemCaseSensitive(msg, "fps");
            cJSON *jq = cJSON_GetObjectItemCaseSensitive(msg, "quality");
            const auto *video = cJSON_GetObjectItemCaseSensitive(msg, "video_call");
            const bool regular = cJSON_IsBool(video) ? !cJSON_IsTrue(video) : !watch_intercom::video_call();
            auto &client = CloudClient::get_instance();
            if (regular && !client.monitoring_allowed()) send_monitor_stopped(id ? id : "", "permission_denied");
            else if (regular && (watch_intercom::foreground_call() || s_ota_installing.load() || s_ww_busy.load() ||
                     (!s_remote_view.load() && (s_ota_busy.load() || watch_audio::playback_focus.has(watch_audio::AudioOwner::Recording))))) send_monitor_stopped(id ? id : "", "busy");
            else if (regular || watch_intercom::video_camera_enabled()) {
                const bool started = start_cloud_cam_stream(cJSON_IsNumber(jfps) ? jfps->valueint : 5,
                    cJSON_IsNumber(jq) ? jq->valueint : 62, regular, id ? id : "");
                if (regular && !started) send_monitor_stopped(id ? id : "", "unavailable");
            }
        } else if (act) {
            std::lock_guard<std::mutex> lock(s_cam_mu);
            if (id && s_view_id != id) return;
            if (std::strcmp(act, "profile") == 0 && s_remote_view.load()) {
                auto *fps = cJSON_GetObjectItemCaseSensitive(msg, "fps");
                auto *q = cJSON_GetObjectItemCaseSensitive(msg, "quality");
                if (cJSON_IsNumber(fps) && cJSON_IsNumber(q)) {
                    s_cam_fps.store(std::clamp(fps->valueint, 1, 18));
                    s_cam_quality.store(std::clamp(q->valueint, 30, 82));
                }
            } else if (std::strcmp(act, "keepalive") == 0) {
                s_cam_last_ka_us.store(esp_timer_get_time(), std::memory_order_release);
            } else if (std::strcmp(act, "stop") == 0) {
                reset_cloud_cam_locked(monitor_history::State::Finished);
            }
        }
    } else if (mtype == "ota_channel") {
        const char *ch = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "channel"));
        if (ch && (std::strcmp(ch, "stable") == 0 || std::strcmp(ch, "beta") == 0)) {
            watch_config::update_and_save([ch](watch_config::Config &c) { c.ota_channel = ch; });
            std::lock_guard<std::mutex> lock(s_mu);
            s_snap.ota_channel = ch;
            s_next_ota_check_us.store(0);
        }
    } else if (mtype == "notify") {
        const char *title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "title"));
        const char *body = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "body"));
        watch_alarm::AlarmManager::get_instance().push_notification(
            title ? title : "云端公告", body ? body : "", "云端公告");
        Display::get_instance().open_notifications_for_alert();
    } else if (mtype == "game_global_best") {
        if (s_session_welcomed.load()) watch_game::set_global_best_from_json(msg);
    } else if (mtype == "doodle_arrive") {
        const auto *jid = cJSON_GetObjectItemCaseSensitive(msg, "id");
        const auto *jts = cJSON_GetObjectItemCaseSensitive(msg, "ts");
        const char *sender = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "sender"));
        const char *b64 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "data"));
        const bool queued = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "queued"));
        if (valid_doodle_id(jid) && b64 && *b64) {
            const uint64_t lid = static_cast<uint64_t>(jid->valuedouble);
            const uint32_t ts = doodle_timestamp(jts);
            if (watch_doodle::add_incoming(lid, ts, (sender && *sender) ? sender : "来自云端", b64,
                                           s_binding_generation.load())) {
                const bool busy = watch_intercom::foreground_call() || s_bind_overlay != nullptr ||
                                  s_ota_ready_overlay != nullptr || s_ww_busy.load() || s_ota_installing.load();
                Display::get_instance().on_doodle_arrived(lid, queued || busy);
            }
        }
    } else if (mtype == "doodle_sent") {
        const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "req_id"));
        const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg, "ok"));
        const auto *jid = cJSON_GetObjectItemCaseSensitive(msg, "id");
        const auto *jts = cJSON_GetObjectItemCaseSensitive(msg, "ts");
        char *end = nullptr;
        errno = 0;
        const uint64_t local_id = rid && *rid && std::strspn(rid, "0123456789") == std::strlen(rid) ?
            std::strtoull(rid, &end, 10) : 0ULL;
        if (!end || *end || errno || local_id < 9000000000ULL ||
            !cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(msg, "ok")) || (ok && !valid_doodle_id(jid))) {
            cJSON_Delete(msg);
            return;
        }
        const uint64_t server_id = ok ? static_cast<uint64_t>(jid->valuedouble) : 0ULL;
        const uint32_t ts = doodle_timestamp(jts);
        const bool accepted = ok;
        if (watch_doodle::confirm_outgoing(local_id, server_id, ts, accepted, s_binding_generation.load())) {
            Display::get_instance().on_doodle_sent(local_id, accepted);
        }
    } else if (mtype == "doodle_deleted") {
        const auto *jid = cJSON_GetObjectItemCaseSensitive(msg, "id");
        if (valid_doodle_id(jid)) {
            if (watch_doodle::remove(static_cast<uint64_t>(jid->valuedouble), true, s_binding_generation.load())) {
                Display::get_instance().on_doodle_list_changed();
            }
        }
    } else if (mtype == "rpc") {
        const char *rid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "req_id"));
        const char *cmd = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "cmd"));
        cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "params");
        if (rid && cmd) {
            if (s_pending_unbind.load() >= 0) send_rpc_reply(rid, false, nullptr, "正在解除云端绑定", "unbind_pending");
            else handle_rpc_command(rid, cmd, params);
        }
    } else if (mtype == "error") {
        const char *ecode = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "code"));
        const char *emsg = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(msg, "msg"));
        ESP_LOGW(TAG, "Cloud server error (%s): %s", ecode ? ecode : "unknown", emsg ? emsg : "云端鉴权异常");
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_snap.last_error = emsg ? emsg : "云端鉴权异常";
        }
        if (ecode && std::strcmp(ecode, "secret_mismatch") == 0) {
            s_auth_rejected.store(true, std::memory_order_release);
        }
    }

    cJSON_Delete(msg);
}

bool tcp_probe_ipv4(const char *ip_str, uint16_t port, int timeout_ms)
{
    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return false;

    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip_str, &addr.sin_addr) != 1) {
        close(fd);
        return false;
    }

    const int cr = connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    if (cr == 0) {
        close(fd);
        return true;
    }
    if (errno != EINPROGRESS && errno != EALREADY) {
        close(fd);
        return false;
    }

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int sr = select(fd + 1, nullptr, &wfds, nullptr, &tv);
    int so_err = -1;
    socklen_t slen = sizeof(so_err);
    const bool ok = (sr > 0 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0);
    close(fd);
    return ok;
}

void ensure_backup_dns()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return;
    esp_netif_dns_info_t dns{};
    if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_BACKUP, &dns) == ESP_OK &&
        dns.ip.type == ESP_IPADDR_TYPE_V4 && dns.ip.u_addr.ip4.addr != 0) {
        return;
    }
    esp_netif_dns_info_t backup{};
    backup.ip.type = ESP_IPADDR_TYPE_V4;
    IP4_ADDR(&backup.ip.u_addr.ip4, 223, 5, 5, 5);
    if (esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &backup) == ESP_OK) {
        ESP_LOGI(TAG, "Configured backup DNS 223.5.5.5");
    }
}

bool check_internet_reachability()
{
    const bool ok = tcp_probe_ipv4("223.5.5.5", 53, 2500) || tcp_probe_ipv4("114.114.114.114", 53, 2500);
    if (ok) {
        ensure_backup_dns();
    }
    return ok;
}

bool restore_sta_dns()
{
    auto *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return false;
    esp_netif_dns_info_t primary{};
    esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &primary);
    for (const char *address : {"223.5.5.5", "114.114.114.114"}) {
        esp_netif_dns_info_t fallback{};
        fallback.ip.type = ESP_IPADDR_TYPE_V4;
        if (inet_pton(AF_INET, address, &fallback.ip.u_addr.ip4.addr) != 1 ||
            (primary.ip.type == ESP_IPADDR_TYPE_V4 && primary.ip.u_addr.ip4.addr == fallback.ip.u_addr.ip4.addr) ||
            !tcp_probe_ipv4(address, 53, 900)) continue;
        if (esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &fallback) == ESP_OK) {
            ESP_LOGI(TAG, "DNS timeout; retrying with reachable resolver %s", address);
            return true;
        }
    }
    return false;
}

void run_cloud_connection()
{
    int backoff_ms = 2500;
    int64_t last_dns_recovery_us = 0;
    char last_cloud_peer[INET_ADDRSTRLEN]{};
    int64_t last_cloud_peer_us = 0;
    while (s_running.load()) {
        s_force_reconnect.store(false);
        s_probe_requested.store(false);

        /* Wait until STA actually has an IP address */
        if (web::WebConsole::current_ip().empty()) {
            last_dns_recovery_us = 0;
            s_consec_offline_probes = 0;
            s_last_internet_ok_us.store(0, std::memory_order_relaxed);
            s_user_probe_us.store(0, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(s_mu);
                s_snap.internet_offline = false;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        const auto device_id = watch_config::permanent_device_id();
        if (device_id.empty() || !watch_config::ensure_cloud_secret()) {
            ESP_LOGE(TAG, "Device identity unavailable, skipping cloud login");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        ensure_backup_dns();

        esp_tls_cfg_t tls_cfg{};
        tls_cfg.crt_bundle_attach = esp_crt_bundle_attach;
        tls_cfg.timeout_ms = 10000;
        tls_cfg.non_block = false;
#if CONFIG_MBEDTLS_CHACHAPOLY_C
        // Video records can outgrow the AES DMA bounce buffers in internal RAM.
        static constexpr int suites[] = {
            MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
            MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
            MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, 0,
        };
        tls_cfg.ciphersuites_list = suites;
#endif

        ESP_LOGI(TAG, "Connecting wss://%s:%d/ws/device ...", kCloudHost, kCloudPort);
        esp_tls_t *tls = esp_tls_init();
        bool conn_ok = false;
        bool dns_failed = false;
        bool tls_ok = tls && esp_tls_conn_new_sync(kCloudHost, std::strlen(kCloudHost), kCloudPort, &tls_cfg, tls) == 1;
        if (!tls_ok) {
            esp_tls_error_handle_t error = nullptr;
            int code = 0;
            int flags = 0;
            const auto result = (tls && esp_tls_get_error_handle(tls, &error) == ESP_OK)
                                ? esp_tls_get_and_clear_last_error(error, &code, &flags) : ESP_FAIL;
            dns_failed = result == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME;
            ESP_LOGW(TAG, "Cloud TLS connect failed (%s, tls=%d, flags=%d)", esp_err_to_name(result), code, flags);
            const int64_t now = esp_timer_get_time();
            if (dns_failed && last_cloud_peer[0] && now - last_cloud_peer_us < 30 * 60 * 1000000LL) {
                if (tls) esp_tls_conn_destroy(tls);
                tls = esp_tls_init();
                // Use the last verified peer for routing and still send SNI and verify the DNS name.
                tls_cfg.common_name = kCloudHost;
                tls_cfg.timeout_ms = 3500;
                tls_ok = tls && esp_tls_conn_new_sync(last_cloud_peer, std::strlen(last_cloud_peer),
                                                      kCloudPort, &tls_cfg, tls) == 1;
                ESP_LOGI(TAG, "Cloud DNS fallback using recent verified peer: %s", tls_ok ? "connected" : "unreachable");
            }
        }
        if (tls_ok) {
            CloudClient::get_instance().note_internet_available();
            int fd = -1;
            if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
                const int enabled = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
            }
            if (ws_handshake(tls)) {
                conn_ok = true;
                sockaddr_in peer{};
                socklen_t size = sizeof(peer);
                if (!dns_failed && fd >= 0 &&
                    getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &size) == 0 &&
                    peer.sin_family == AF_INET && inet_ntop(AF_INET, &peer.sin_addr, last_cloud_peer, sizeof(last_cloud_peer))) {
                    last_cloud_peer_us = esp_timer_get_time();
                }
            } else {
                ESP_LOGW(TAG, "WebSocket handshake failed");
            }
        }

        if (!conn_ok) {
            const auto user_probe = s_user_probe_us.load(std::memory_order_relaxed);
            if (tls) esp_tls_conn_destroy(tls);
            const bool has_ip = !web::WebConsole::current_ip().empty();
            const int64_t now_us = esp_timer_get_time();
            const bool retry_dns = has_ip && dns_failed &&
                (last_dns_recovery_us == 0 || now_us - last_dns_recovery_us >= 30000000LL);
            if (retry_dns) {
                last_dns_recovery_us = now_us;
                if (restore_sta_dns()) {
                    backoff_ms = 2500;
                    continue;
                }
            }
            const bool probed = has_ip && !tls_ok && check_internet_reachability();
            if (probed) CloudClient::get_instance().note_internet_available();
            int failures = 0;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                const int64_t last_ok = s_last_internet_ok_us.load(std::memory_order_relaxed);
                const bool net_ok = has_ip && last_ok > 0 && now_us - last_ok < 45000000LL;
                failures = has_ip && !net_ok ? s_consec_offline_probes.fetch_add(1) + 1 : 0;
                if (!failures) s_consec_offline_probes = 0;
                s_snap.connected = false;
                s_snap.internet_offline = failures >= 3;
                if (dns_failed) {
                    s_snap.last_error = "域名解析超时，正在重试";
                } else {
                    s_snap.last_error = s_snap.internet_offline ? "外网探测连续超时" : "暂时无法连接云端服务器";
                }
            }
            if (user_probe) {
                auto expected = user_probe;
                s_user_probe_us.compare_exchange_strong(expected, 0, std::memory_order_relaxed);
                ESP_LOGI(TAG, "Manual Wi-Fi check finished: misses=%d", failures);
            }
            if (failures >= 5) {
                const bool media_busy =
                    (media::MusicDownloader::get_instance().status().state == media::DownloadState::Downloading) ||
                    ai_agents_is_any_music_playing();
                wifi_ap_record_t ap{};
                if (!media_busy &&
                    (s_last_wifi_kick_us == 0 || now_us - s_last_wifi_kick_us >= 180000000LL) &&
                    esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                    ESP_LOGW(TAG, "Wi-Fi associated but internet unreachable; resetting STA link");
                    s_last_wifi_kick_us = now_us;
                    esp_wifi_disconnect();
                }
            }
            for (int slept = 0; slept < backoff_ms && s_running.load() &&
                                !s_force_reconnect.load() && !s_probe_requested.load(); slept += 250) {
                vTaskDelay(pdMS_TO_TICKS(250));
            }
            if (s_force_reconnect.load() || s_probe_requested.load()) {
                backoff_ms = 2500;
            } else {
                backoff_ms = std::min(backoff_ms * 2, 30000);
            }
            continue;
        }

        s_session_welcomed.store(false, std::memory_order_release);
        /* Send initial hello with immutable eFuse Device ID + NVS secret */
        {
            const auto cfg = watch_config::get();
            cJSON *hello = cJSON_CreateObject();
            cJSON_AddStringToObject(hello, "type", "hello");
            cJSON_AddNumberToObject(hello, "reclaim_revision", 1);
            cJSON_AddStringToObject(hello, "device_id", device_id.c_str());
            cJSON_AddStringToObject(hello, "secret", cfg.cloud_secret.c_str());
            cJSON_AddStringToObject(hello, "fw_version", watch_config::firmware_version().c_str());
            cJSON_AddStringToObject(hello, "ota_channel", cfg.ota_channel.c_str());
            cJSON_AddBoolToObject(hello, "intercom", true);
            cJSON_AddNumberToObject(hello, "intercom_revision", 3);
            cJSON_AddItemToObject(hello, "telemetry", build_telemetry_json(false, true));
            const std::string htxt = json_to_string_free(hello);
            ws_send_frame(tls, 0x01, reinterpret_cast<const uint8_t *>(htxt.data()), htxt.size());
        }

        int64_t last_ping_us = esp_timer_get_time();
        int64_t last_tel_us = last_ping_us;
        int64_t last_rx_us = last_ping_us;
        int64_t next_unbind_us = 0;
        int64_t next_doodle_us = 0;
        std::vector<uint8_t> camera_jpeg;

        while (s_running.load() && !s_force_reconnect.load()) {
            if (s_upload.fd >= 0 && (!storage::sd_ready() || s_pending_unbind.load() >= 0 ||
                esp_timer_get_time() - s_upload.last_progress_us > 120000000LL)) abort_cloud_upload();
            if (s_read_cache.fd >= 0 && !storage::sd_ready()) close_cloud_read_cache();
            maybe_idle_release_cloud_io();
            const auto pending = s_pending_unbind.load();
            if (pending >= 0 && s_session_welcomed.load() && pending == s_binding_generation.load() &&
                esp_timer_get_time() >= next_unbind_us) {
                const auto request = std::string("{\"type\":\"local_unbind\",\"binding_generation\":") +
                                     std::to_string(pending) + "}";
                if (!ws_send_frame(tls, 1, reinterpret_cast<const uint8_t *>(request.data()), request.size())) goto disconnect;
                next_unbind_us = esp_timer_get_time() + 5000000;
            }
            if (s_session_welcomed.load() && (s_doodle_sync_requested.exchange(false) ||
                                              esp_timer_get_time() >= next_doodle_us)) {
                const auto sync_now = esp_timer_get_time();
                next_doodle_us = sync_now + 500000LL;
                if (!flush_doodle(tls, sync_now)) goto disconnect;
            }
            /* 1. Flush outgoing messages */
            while (true) {
                std::string out;
                {
                    std::lock_guard<std::mutex> lock(s_mu);
                    if (!s_bind_reply.empty()) {
                        out.swap(s_bind_reply);
                    } else {
                        if (!owner_session_locked() || s_tx_queue.empty()) break;
                        out = std::move(s_tx_queue.front());
                        s_tx_queue.pop_front();
                    }
                }
                if (!ws_send_frame(tls, 0x01, reinterpret_cast<const uint8_t *>(out.data()), out.size())) {
                    goto disconnect;
                }
            }

            /* 1b. Flush latest cloud camera JPEG frame as binary WS frame (opcode 0x02) */
            if (s_cam_streaming.load(std::memory_order_acquire)) {
                camera_jpeg.clear();
                uint32_t generation = 0;
                uint32_t remote_epoch = 0;
                {
                    std::lock_guard<std::mutex> lock(s_cam_mu);
                    const bool can_send = s_cam_streaming.load() &&
                        (s_remote_view.load() ?
                            !s_monitor_blocked.load() && watch_intercom::monitor_notice_shown(s_monitor_epoch.load()) :
                            watch_intercom::video_camera_enabled());
                    if (can_send && !s_cam_pending_jpeg.empty()) {
                        generation = s_cam_generation.load();
                        if (s_remote_view.load()) remote_epoch = s_monitor_epoch.load();
                        camera_jpeg.swap(s_cam_pending_jpeg);
                    }
                }
                if (!camera_jpeg.empty() && s_cam_streaming.load() && s_cam_generation.load() == generation &&
                    (remote_epoch ? CloudClient::get_instance().viewing_epoch() == remote_epoch && !s_monitor_blocked.load() :
                                    watch_intercom::video_camera_enabled())) {
                    if (!ws_send_frame(tls, 0x02, camera_jpeg.data(), camera_jpeg.size())) {
                        ESP_LOGW(TAG, "Cloud camera transport failed (%zu bytes)", camera_jpeg.size());
                        goto disconnect;
                    }
                    std::lock_guard<std::mutex> lock(s_cam_mu);
                    if (s_cam_generation.load() == generation) s_cam_frame_sent_us.store(esp_timer_get_time());
                }
            }

            /* 2. Periodic keepalive ping & telemetry */
            const int64_t now = esp_timer_get_time();
            if (now - last_rx_us >= 75000000LL) {
                ESP_LOGW(TAG, "Cloud WSS pong timeout, reconnecting");
                goto disconnect;
            }
            if (s_session_welcomed.load() && now >= s_next_ota_check_us.load()) {
                s_next_ota_check_us.store(now + 30 * 1000000LL);
                CloudClient::get_instance().check_ota_async();
            }
            if (now - last_ping_us >= 25000000LL) {
                last_ping_us = now;
                if (s_session_welcomed.load()) maybe_show_first_boot_guide();
                const char *p = "{\"type\":\"ping\"}";
                if (!ws_send_frame(tls, 0x01, reinterpret_cast<const uint8_t *>(p), std::strlen(p))) goto disconnect;
            }
            if (s_session_welcomed.load() &&
                (s_telemetry_requested.exchange(false) || now - last_tel_us >= 45000000LL)) {
                last_tel_us = now;
                const auto snap = CloudClient::get_instance().snapshot();
                if (snap.connected && snap.bound && !snap.unbind_pending) {
                    cJSON *ev = cJSON_CreateObject();
                    cJSON_AddStringToObject(ev, "type", "telemetry");
                    cJSON_AddItemToObject(ev, "data", build_telemetry_json(false));
                    const std::string txt = json_to_string_free(ev);
                    if (s_pending_unbind.load() < 0 &&
                        !ws_send_frame(tls, 0x01, reinterpret_cast<const uint8_t *>(txt.data()), txt.size())) goto disconnect;
                }
            }

            /* 3. Poll incoming frame (shorter slice during live camera stream for low latency) */
            uint8_t op = 0;
            std::string payload;
            const int poll_ms = s_cam_streaming.load(std::memory_order_acquire) ? 10 : 200;
            int pr = ws_poll_frame(tls, op, payload, poll_ms);
            if (pr < 0) {
                ESP_LOGW(TAG, "Cloud control frame read failed");
                goto disconnect;
            }
            if (pr == 0) {
                maybe_idle_release_cloud_io();
                continue;
            }
            last_rx_us = esp_timer_get_time();

            if (op == 0x01) {
                handle_server_json(payload);
            } else if (op == 0x09) {
                ws_send_frame(tls, 0x0A, reinterpret_cast<const uint8_t *>(payload.data()), payload.size());
            } else if (op == 0x08) {
                goto disconnect;
            }
        }

disconnect:
        const bool was_welcomed = s_session_welcomed.exchange(false);
        watch_doodle::reconcile_binding(-1);
        if (watch_doodle::expire_outgoing(esp_timer_get_time(), true)) {
            Display::get_instance().on_doodle_list_changed();
        }
        abort_cloud_upload();
        close_cloud_read_cache();
        s_cloud_boost_until_us = 0;
        media::MusicDownloader::get_instance().set_cloud_transfer_boost(false);
        stop_cloud_cam_stream(monitor_history::State::Offline);
        watch_intercom::cancel();
        esp_tls_conn_destroy(tls);
        {
            std::string cancelled;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                s_snap.connected = false;
                s_tx_queue.clear();
                s_telemetry_requested.store(false);
                s_snap.reclaim_code.clear();
                cancelled.swap(s_bind_pending_id);
                s_bind_reply.clear();
            }
            if (!cancelled.empty()) Display::get_instance().send_display_task([cancelled]() {
                if (s_bind_req_id == cancelled) hide_bind_overlay_on_ui();
            });
        }
        if (was_welcomed) {
            backoff_ms = 2500;
        } else if (s_auth_rejected.load(std::memory_order_acquire)) {
            /* Gentle 10s poll on secret_mismatch: avoids hammering WSS while auto-recovering once owner resets secret */
            backoff_ms = 10000;
        }
        ESP_LOGW(TAG, "Cloud WSS disconnected, reconnecting in %d ms", backoff_ms);
        for (int slept = 0; slept < backoff_ms && s_running.load() &&
                            !s_force_reconnect.load() && !s_probe_requested.load(); slept += 250) {
            vTaskDelay(pdMS_TO_TICKS(250));
        }
        if (s_force_reconnect.load() || s_probe_requested.load()) {
            backoff_ms = 2500;
        } else if (!s_auth_rejected.load(std::memory_order_acquire)) {
            backoff_ms = std::min(backoff_ms * 2, 30000);
        }
    }

}

void cloud_wss_task(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        run_cloud_connection();
    }
}

bool sha256_raw(const void *data, size_t len, uint8_t out[32])
{
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) return false;
    if (len > 0 && psa_hash_update(&op, static_cast<const uint8_t *>(data), len) != PSA_SUCCESS) {
        psa_hash_abort(&op);
        return false;
    }
    size_t out_len = 0;
    const bool ok = (psa_hash_finish(&op, out, 32, &out_len) == PSA_SUCCESS && out_len == 32);
    if (!ok) psa_hash_abort(&op);
    return ok;
}

std::string bytes_lower_hex(const uint8_t *in, size_t len)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(in[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[in[i] & 0x0F];
    }
    return out;
}

std::string hmac_sha256_lower_hex(const std::string &key, const std::string &msg)
{
    uint8_t key_block[64]{};
    if (key.size() > sizeof(key_block)) {
        uint8_t kh[32]{};
        if (!sha256_raw(key.data(), key.size(), kh)) return {};
        std::memcpy(key_block, kh, 32);
    } else {
        std::memcpy(key_block, key.data(), key.size());
    }

    uint8_t ipad[64]{};
    uint8_t opad[64]{};
    for (size_t i = 0; i < 64; ++i) {
        ipad[i] = key_block[i] ^ 0x36;
        opad[i] = key_block[i] ^ 0x5c;
    }

    uint8_t inner_digest[32]{};
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) return {};
    size_t dig_len = 0;
    bool ok = (psa_hash_update(&op, ipad, sizeof(ipad)) == PSA_SUCCESS) &&
              (msg.empty() || psa_hash_update(&op, reinterpret_cast<const uint8_t *>(msg.data()), msg.size()) == PSA_SUCCESS) &&
              (psa_hash_finish(&op, inner_digest, sizeof(inner_digest), &dig_len) == PSA_SUCCESS && dig_len == 32);
    if (!ok) {
        psa_hash_abort(&op);
        return {};
    }

    uint8_t outer_digest[32]{};
    op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) return {};
    dig_len = 0;
    ok = (psa_hash_update(&op, opad, sizeof(opad)) == PSA_SUCCESS) &&
         (psa_hash_update(&op, inner_digest, sizeof(inner_digest)) == PSA_SUCCESS) &&
         (psa_hash_finish(&op, outer_digest, sizeof(outer_digest), &dig_len) == PSA_SUCCESS && dig_len == 32);
    if (!ok) {
        psa_hash_abort(&op);
        return {};
    }
    return bytes_lower_hex(outer_digest, sizeof(outer_digest));
}

std::string url_encode_query(const std::string &in)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 32);
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

} // namespace

bool CloudClient::viewing() const
{
    return s_remote_view.load() && s_cam_streaming.load();
}

bool CloudClient::viewing_live() const
{
    const auto sent = s_cam_frame_sent_us.load();
    return viewing() && sent != 0 && esp_timer_get_time() - sent < 2500000;
}

bool CloudClient::wake_word_busy() const
{
    return s_ww_busy.load(std::memory_order_acquire);
}

void CloudClient::stop_call_camera()
{
    std::lock_guard lock(s_cam_mu);
    if (s_remote_view.load()) return;
    reset_cloud_cam_locked(monitor_history::State::Finished);
}

bool CloudClient::monitoring_allowed() const
{
    return !s_monitor_blocked.load() && watch_config::remote_monitor_allowed();
}

void CloudClient::push_telemetry_now()
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (owner_session_locked()) s_telemetry_requested.store(true);
}

bool CloudClient::send_doodle_b64(uint64_t local_id, const std::string &b64)
{
    // Queue the stored drawing (same request ID); callers must wait for doodle_sent.
    return !b64.empty() && b64.size() <= 6400 && retry_doodle(local_id);
}

bool CloudClient::retry_doodle(uint64_t local_id)
{
    const auto snap = snapshot();
    if (!snap.connected || !snap.bound || snap.unbind_pending || !s_session_welcomed.load()) return false;
    if (!watch_doodle::queue_outgoing(local_id, snap.binding_generation)) return false;
    s_doodle_sync_requested.store(true);
    return true;
}

void CloudClient::send_doodle_read(uint64_t id)
{
    // mark_read already journaled this idempotent operation, even when offline.
    if (id) s_doodle_sync_requested.store(true);
}

void CloudClient::send_doodle_delete(uint64_t id)
{
    // remove keeps a tombstone until the connected session writes the frame.
    if (id) s_doodle_sync_requested.store(true);
}

bool CloudClient::set_monitoring_allowed(bool allowed)
{
    if (!allowed) {
        s_monitor_blocked.store(true);
        end_viewing("permission_denied");
    }
    const auto result = watch_config::update_and_save([allowed](watch_config::Config &cfg) {
        cfg.remote_monitor_allowed = allowed;
    });
    if (result) s_monitor_blocked.store(!allowed);
    auto *event = cJSON_CreateObject();
    cJSON_AddStringToObject(event, "type", "telemetry");
    cJSON_AddItemToObject(event, "data", build_telemetry_json(false));
    enqueue_tx(json_to_string_free(event));
    return result;
}

uint32_t CloudClient::viewing_epoch() const
{
    return viewing() ? s_monitor_epoch.load() : 0;
}

void CloudClient::end_viewing(const char *reason, uint32_t expected_epoch)
{
    std::string id;
    {
        std::lock_guard lock(s_cam_mu);
        if (!s_remote_view.load() || (expected_epoch && s_monitor_epoch.load() != expected_epoch)) return;
        id = s_view_id;
        auto state = monitor_history::State::Finished;
        if (std::strcmp(reason, "paused") == 0) {
            s_paused_view_id = id;
            state = monitor_history::State::Paused;
        } else if (std::strcmp(reason, "permission_denied") == 0) {
            state = monitor_history::State::PermissionClosed;
        } else if (std::strcmp(reason, "unavailable") == 0) {
            state = monitor_history::State::Unavailable;
        }
        reset_cloud_cam_locked(state);
    }
    send_monitor_stopped(id, reason);
}

CloudClient &CloudClient::get_instance()
{
    static CloudClient inst;
    return inst;
}

void CloudClient::start()
{
    cleanup_stale_ota_files();
    std::lock_guard lock(s_wss_mu);
    if (s_running.exchange(true)) {
        s_force_reconnect.store(true);
        return;
    }
    s_pending_unbind.store(watch_config::get().pending_unbind_generation);
    if (!s_wss_task) {
        const BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
            cloud_wss_task, "cloud_wss", 10 * 1024, nullptr, 4, &s_wss_task, 0, MALLOC_CAP_SPIRAM);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to start cloud_wss task in PSRAM");
            s_running.store(false);
            return;
        }
    }
    xTaskNotifyGive(s_wss_task);
}

void CloudClient::stop()
{
    std::lock_guard worker_lock(s_wss_mu);
    s_running.store(false);
    s_force_reconnect.store(true);
    s_probe_requested.store(false);
    s_user_probe_us.store(0, std::memory_order_relaxed);
    s_consec_offline_probes = 0;
    s_last_internet_ok_us.store(0, std::memory_order_relaxed);
    stop_cloud_cam_stream();
    std::lock_guard<std::mutex> lock(s_mu);
    s_snap.connected = false;
    s_snap.internet_offline = false;
}

void CloudClient::reconnect_now()
{
    if (!s_running.load()) {
        start();
    } else {
        s_force_reconnect.store(true);
    }
}

void CloudClient::note_internet_available()
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_last_internet_ok_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    s_consec_offline_probes.store(0, std::memory_order_relaxed);
    s_snap.internet_offline = false;
}

void CloudClient::probe_internet_now()
{
    if (snapshot().connected) return;
    s_user_probe_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    s_probe_requested.store(true);
    ESP_LOGI(TAG, "Manual Wi-Fi check requested");
    reconnect_now();
}

CloudSnapshot CloudClient::snapshot() const
{
    const auto ignored = watch_config::get().ignored_ota_release;
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_snap.ota_ready_to_install && !s_ota_installing.load() &&
        storage::sd_generation() != s_verified_sd_generation) {
        s_snap.ota_ready_to_install = false;
        s_snap.ota_stage = OtaStage::Error;
        s_snap.ota_status = storage::sd_ready() ? "SD 卡已更换，请重新下载" : storage::sd_unavailable_message();
        s_verified_ota_flag.clear();
    }
    auto result = s_snap;
    result.unbind_pending = s_pending_unbind.load() >= 0;
    result.binding_generation = s_binding_generation.load();
    result.binding_verified = s_binding_verified.load(std::memory_order_acquire);
    const int64_t ttl = (s_xiaozhi_expires_us - esp_timer_get_time()) / 1000000;
    if (ttl <= 0) result.xiaozhi_code.clear();
    result.xiaozhi_ttl = ttl > 0 ? static_cast<int>(ttl) : 0;
    result.ota_notice = result.ota_stage == OtaStage::Available &&
        ignored != result.ota_channel + "/" + result.latest_version;
    const auto now = esp_timer_get_time();
    const auto checking_since = s_user_probe_us.load(std::memory_order_relaxed);
    result.internet_checking = checking_since > 0 && now - checking_since < 20000000LL;
    if (s_snap.bound && !result.unbind_pending && now < s_requested_ota_expires_us &&
        !s_ota_busy.load() && !result.ota_ready_to_install) {
        result.ota_requested_version = s_requested_ota.version;
    }
    const auto completed = s_ota_completed_us.load();
    if (completed > 0 && now - completed < 60 * 1000000LL &&
        !s_ota_busy.load() && result.ota_requested_version.empty() && !result.ota_ready_to_install) {
        result.ota_stage = OtaStage::Installed;
    }
    return result;
}

void CloudClient::ignore_ota_notice()
{
    const auto current = snapshot();
    watch_config::update_and_save([&](watch_config::Config &cfg) {
        cfg.ignored_ota_release = current.ota_channel + "/" + current.latest_version;
    });
}

void CloudClient::show_requested_ota()
{
    std::string version;
    uint32_t revision = 0;
    size_t size = 0;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.bound && s_pending_unbind.load() < 0 && esp_timer_get_time() < s_requested_ota_expires_us) {
            version = s_requested_ota.version;
            size = s_requested_ota.size;
            revision = s_ota_request_rev;
        }
    }
    if (!version.empty()) show_ota_ready_modal(version, size, true, revision);
}

void CloudClient::confirm_requested_ota(uint32_t revision)
{
    OtaJobArgs request;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (revision != s_ota_request_rev) return;
        if (s_snap.bound && s_pending_unbind.load() < 0 && esp_timer_get_time() < s_requested_ota_expires_us) {
            request = s_requested_ota;
        }
    }
    if (request.version.empty()) {
        report_ota_progress("error", 0, "升级请求已过期，请在网页重新发送", OtaStage::Error);
        Display::get_instance().open_binding_or_update(false);
        return;
    }
    const auto result = start_ota_async(request.version, request.url, request.sha256, request.size);
    if (result == OtaStartResult::Busy) {
        emit_ota_progress("awaiting_confirmation", 0, "请在通话或系统任务结束后开始下载");
    }
    Display::get_instance().open_binding_or_update(false);
}

namespace {
bool update_xiaozhi_binding_locked(const std::string &code, bool activated)
{
    const bool valid = code.size() == 6 && code.find_first_not_of("0123456789") == std::string::npos;
    const char *state = activated ? "activated" : "pending";
    const bool changed = s_snap.xiaozhi_state != state;
    ++s_xiaozhi_binding_revision;
    s_snap.xiaozhi_state = state;
    s_snap.xiaozhi_code = valid && !activated ? code : "";
    s_xiaozhi_expires_us = esp_timer_get_time() + 30 * 1000000LL;
    return changed;
}
} // namespace

void CloudClient::set_xiaozhi_binding(const std::string &code, bool activated)
{
    bool changed;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        changed = update_xiaozhi_binding_locked(code, activated);
        s_xiaozhi_last_query_us = esp_timer_get_time();
    }
    if (changed) ai_agents_refresh_bt_emote_banner();
}

void CloudClient::clear_xiaozhi_binding()
{
    std::lock_guard<std::mutex> lock(s_mu);
    ++s_xiaozhi_binding_revision;
    s_xiaozhi_last_query_us = -15 * 1000000LL;
    s_snap.xiaozhi_code.clear();
    s_snap.xiaozhi_state = s_snap.xiaozhi_state.starts_with("pending") ? "pending_offline" : "offline";
    s_xiaozhi_expires_us = 0;
}

void CloudClient::refresh_xiaozhi_binding(bool immediate)
{
    using XiaoZhi = esp_brookesia::service::helper::XiaoZhi;
    using esp_brookesia::service::FunctionResult;
    wifi_ap_record_t ap{};
    if (!XiaoZhi::is_available() || watch_intercom::busy() || ai_agents_conversation_active() ||
        esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return;

    uint32_t revision;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.xiaozhi_checking ||
            (!immediate && esp_timer_get_time() - s_xiaozhi_last_query_us < 15 * 1000000LL)) return;
        s_snap.xiaozhi_checking = true;
        revision = s_xiaozhi_binding_revision;
    }
    const auto on_result = [revision](FunctionResult &&result) {
        std::unique_lock<std::mutex> lock(s_mu);
        s_snap.xiaozhi_checking = false;
        if (revision != s_xiaozhi_binding_revision) return;
        s_xiaozhi_last_query_us = esp_timer_get_time();
        if (result.success && result.has_data()) {
            const auto &info = result.get_data<boost::json::object>();
            const bool activated = info.at("state").as_string() == "activated";
            const auto *code = info.if_contains("code");
            const bool changed = update_xiaozhi_binding_locked(code ? std::string(code->as_string()) : "", activated);
            ESP_LOGI(TAG, "XiaoZhi binding checked: %s, code available=%d",
                     s_snap.xiaozhi_state.c_str(), !s_snap.xiaozhi_code.empty());
            lock.unlock();
            if (changed) ai_agents_refresh_bt_emote_banner();
        } else if (s_snap.xiaozhi_state != "pending") {
            s_snap.xiaozhi_state = "unknown";
            s_snap.xiaozhi_code.clear();
            s_xiaozhi_expires_us = 0;
            ESP_LOGW(TAG, "XiaoZhi binding check unavailable");
        }
    };
    if (!XiaoZhi::call_function_async(XiaoZhi::FunctionId::QueryBinding, on_result)) {
        std::lock_guard<std::mutex> lock(s_mu);
        s_snap.xiaozhi_checking = false;
    }
}

void CloudClient::request_local_unbind(int32_t expected_generation)
{
    {
        std::lock_guard lock(s_unbind_mu);
        const auto gen = s_binding_generation.load();
        if (s_pending_unbind.load() >= 0) return;
        if (gen != expected_generation) {
            watch_alarm::AlarmManager::get_instance().push_notification("绑定状态已更新", "请重新确认是否解绑", "云端");
            return;
        }
        if (gen < 0 || !watch_config::update_and_save([gen](watch_config::Config &cfg) {
            cfg.pending_unbind_generation = gen;
        })) {
            watch_alarm::AlarmManager::get_instance().push_notification("解绑未提交", "请连接云端后重试", "云端");
            return;
        }
        {
            std::lock_guard state(s_mu);
            s_pending_unbind.store(gen);
            invalidate_owner_work_locked();
        }
        watch_doodle::reconcile_binding(-1);
        watch_game::set_global_best_binding(false);
    }
    stop_cloud_cam_stream();
    watch_intercom::cancel();
}

void CloudClient::check_ota_async(bool download)
{
    if (watch_intercom::busy() || !reserve_ota_operation(s_ota_busy)) return;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.ota_ready_to_install || esp_timer_get_time() < s_requested_ota_expires_us) {
            s_ota_busy.store(false);
            return;
        }
        s_snap.ota_stage = OtaStage::Checking;
        s_snap.ota_transfer_version.clear();
        s_snap.ota_status = "正在检测更新…";
        s_snap.ota_progress = 0;
    }
    if (!queue_ota_operation(ota_check_worker, download ? this : nullptr)) {
        std::lock_guard<std::mutex> lock(s_mu);
        s_snap.ota_stage = OtaStage::Error;
        s_snap.ota_status = "内存不足";
        s_ota_busy.store(false);
    }
}

OtaStartResult CloudClient::start_ota_async(const std::string &version, const std::string &url,
                                  const std::string &sha256, size_t expected_size,
                                  bool auto_reboot)
{
    // The worker mounts and checks the card. A missing or slow card must not
    // stall the LVGL event that starts a download or reset another job's UI.
    if (watch_intercom::busy() || !reserve_ota_operation(s_ota_busy)) return OtaStartResult::Busy;
    auto *job = new (std::nothrow) OtaJobArgs();
    if (!job) { s_ota_busy.store(false); return OtaStartResult::Failed; }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.ota_ready_to_install) {
            delete job;
            s_ota_busy.store(false);
            return OtaStartResult::Busy;
        }
        job->version = version.empty() ? s_snap.latest_version : version;
        job->url = url.empty() ? s_ota_url : url;
        job->sha256 = sha256.empty() ? s_ota_sha256 : sha256;
        job->size = expected_size > 0 ? expected_size : s_ota_size;
        job->auto_reboot = auto_reboot;
    }
    if (!job->url.starts_with("https://") || !watch_ota::valid_release(job->version, job->sha256, job->size)) {
        delete job;
        report_ota_progress("error", 0, "请先点击检查更新获取下载地址", OtaStage::Error);
        s_ota_busy.store(false);
        return OtaStartResult::Failed;
    }
    const auto *slot = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
    if (!watch_ota::layout_accepts(job->version, watch_ota::has_expanded_layout())) {
        delete job;
        report_ota_progress("error", 0, "固件与本机分区不兼容", OtaStage::Error);
        s_ota_busy.store(false);
        return OtaStartResult::Failed;
    }
    if (!slot || job->size > slot->size) {
        delete job;
        report_ota_progress("error", 0, "固件超过本机更新分区容量", OtaStage::Error);
        s_ota_busy.store(false);
        return OtaStartResult::Failed;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_snap.ota_transfer_version = job->version;
        s_snap.ota_total_bytes = job->size;
        s_snap.ota_downloaded_bytes = 0;
    }
    report_ota_progress("downloading", 0, "正在连接固件服务器…", OtaStage::Downloading);
    if (!queue_ota_operation(download_ota, job)) {
        delete job;
        report_ota_progress("error", 0, "启动下载任务失败", OtaStage::Error);
        s_ota_busy.store(false);
        return OtaStartResult::Failed;
    }
    return OtaStartResult::Accepted;
}

bool CloudClient::confirm_and_install_ota()
{
    if (watch_intercom::busy() || !reserve_ota_operation(s_ota_installing)) return false;
    const auto batt = battery::get();
    if (batt.valid && batt.percent >= 0 && batt.percent < 15 && !batt.charging && !batt.charge_notice) {
        report_ota_progress("error", 0, "电量过低，请连接电源后再安装", OtaStage::Error);
        s_ota_installing.store(false);
        return false;
    }
    const esp_partition_t *loader = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *ota0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
    if (!loader || !ota0 || !running || running->address != ota0->address) {
        report_ota_progress("error", 0, "请先USB刷新完整出厂包启用无线升级", OtaStage::Error);
        s_ota_installing.store(false);
        return false;
    }
    auto worker = [](void *arg) {
        const auto *ldr = static_cast<const esp_partition_t *>(arg);
        // Run filesystem checks off the UI thread. A new mount may contain
        // a different pending.flag even when both filenames still exist.
        storage::SdAccess sd;
        size_t expected = 0;
        std::string expected_flag;
        {
            std::lock_guard lock(s_mu);
            if (sd && s_snap.ota_ready_to_install && s_verified_sd_generation == storage::sd_generation()) {
                expected = s_snap.ota_total_bytes;
                expected_flag = s_verified_ota_flag;
            }
        }
        char marker[160];
        bool same_flag = false;
        if (expected && !expected_flag.empty()) {
            if (auto *fp = fopen(kOtaFlagPath, "rb")) {
                const size_t n = fread(marker, 1, sizeof(marker), fp);
                same_flag = !ferror(fp) && n == expected_flag.size() && !memcmp(marker, expected_flag.data(), n);
                fclose(fp);
            }
        }
        struct stat st{};
        if (!same_flag ||
            stat(kOtaBinPath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != static_cast<off_t>(expected) ||
            !storage::sd_ready()) {
            {
                std::lock_guard lock(s_mu);
                s_snap.ota_ready_to_install = false;
            }
            report_ota_progress("error", 0, storage::sd_ready() ? "SD 卡已更换或升级包不完整，请重新下载" :
                                storage::sd_unavailable_message(), OtaStage::Error);
            s_ota_installing.store(false);
            return;
        }
        report_ota_progress("rebooting", 100, "即将重启安装 · 请保持供电", OtaStage::Installing);
        const bool ok = watch_config::run_on_internal_stack([ldr]() -> bool {
            return storage::sd_ready() && esp_ota_set_boot_partition(ldr) == ESP_OK;
        });
        if (ok) {
            vTaskDelay(pdMS_TO_TICKS(600));
            esp_restart();
        } else {
            report_ota_progress("error", 0, storage::sd_ready() ? "切换恢复升级分区失败" :
                                storage::sd_unavailable_message(), OtaStage::Error);
            s_ota_installing.store(false);
        }
    };
    const bool started = queue_ota_operation(worker, const_cast<esp_partition_t *>(loader));
    if (!started) {
        s_ota_installing.store(false);
        report_ota_progress("error", 0, "无法启动安装，请稍后重试", OtaStage::Error);
    }
    return started;
}

static bool make_device_hmac_params(const std::string &sign_payload,
                                    std::string &out_did,
                                    std::string &out_ts,
                                    std::string &out_sig)
{
    if (!CloudClient::get_instance().snapshot().bound) return false;
    out_did = watch_config::permanent_device_id();
    const std::string secret = watch_config::get().cloud_secret;
    if (out_did.empty() || secret.empty()) return false;

    const time_t now = std::time(nullptr);
    if (now < 1700000000) {
        ESP_LOGW(TAG, "Clock not synced, skipping signed cloud request");
        return false;
    }

    uint8_t sec_digest[32]{};
    if (!sha256_raw(secret.data(), secret.size(), sec_digest)) return false;
    const std::string secret_hash_hex = bytes_lower_hex(sec_digest, sizeof(sec_digest));
    out_ts = std::to_string(static_cast<long long>(now));
    out_sig = hmac_sha256_lower_hex(secret_hash_hex, out_did + "|" + out_ts + "|" + sign_payload);
    return out_sig.size() == 64;
}

std::string build_music_proxy_url(const std::string &upstream_url, bool for_download)
{
    if (!(upstream_url.starts_with("http://") || upstream_url.starts_with("https://"))) return {};
    if (upstream_url.find('\r') != std::string::npos || upstream_url.find('\n') != std::string::npos ||
            upstream_url.find('\0') != std::string::npos) {
        return {};
    }
    if (upstream_url.find("/api/device/music/") != std::string::npos) return {};

    std::string did, ts_str, sig_hex;
    if (!make_device_hmac_params(upstream_url, did, ts_str, sig_hex)) return {};

    const char *endpoint = for_download ? "/api/device/music/download.mp3?did=" : "/api/device/music/stream.mp3?did=";
    std::string out = "https://" + std::string(kCloudHost) + endpoint +
                      url_encode_query(did) + "&ts=" + ts_str + "&sig=" + sig_hex +
                      "&url=" + url_encode_query(upstream_url);
    if (out.size() > 960) {
        ESP_LOGW(TAG, "Music proxy URL too long (%u B), using direct stream", static_cast<unsigned>(out.size()));
        return {};
    }
    return out;
}

std::string build_signed_device_url(const std::string &path,
                                    const std::string &extra_query,
                                    const std::string &sign_payload)
{
    if (path.empty() || path.front() != '/') return {};
    std::string did, ts_str, sig_hex;
    const std::string &payload = sign_payload.empty() ? path : sign_payload;
    if (!make_device_hmac_params(payload, did, ts_str, sig_hex)) return {};

    std::string out = "https://" + std::string(kCloudHost) + path +
                      "?did=" + url_encode_query(did) + "&ts=" + ts_str + "&sig=" + sig_hex;
    if (!extra_query.empty()) {
        out += '&';
        out += extra_query;
    }
    return out;
}

} // namespace watch_cloud
