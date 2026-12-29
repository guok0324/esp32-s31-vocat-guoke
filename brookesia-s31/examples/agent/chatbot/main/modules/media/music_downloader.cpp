#include "music_downloader.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "modules/alarm/alarm_manager.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/cloud/ota_transfer.hpp"
#include "modules/display/display.hpp"
#include "modules/media/music_session.hpp"
#include "modules/media/netease_cache.hpp"
#include "modules/storage/storage_manager.hpp"

namespace media {
namespace {

constexpr const char *TAG = "MusicDL";
constexpr size_t kHttpReadBufSize = 16 * 1024;
constexpr size_t kSdWriteBufSize = 32 * 1024;

std::mutex s_mu;
DownloadStatus s_st{};
std::atomic<bool> s_pause_req{false};
std::atomic<bool> s_cancel_req{false};
std::atomic<bool> s_worker_running{false};
TaskHandle_t s_worker_task = nullptr;
bool s_stream_boost = false;
bool s_bluetooth_audio_connected = false;
bool s_lan_upload_boost = false;
bool s_cloud_transfer_boost = false;
bool s_prefer_direct = false;
std::string s_download_meta;
std::vector<netease_cache::QualityUpgrade> s_quality_jobs;
size_t s_quality_failures = 0;
int64_t s_upgrade_id = 0;
std::string s_resume_etag;
uint32_t s_download_sd_generation = 0;

bool is_generic_artist(std::string_view artist)
{
    while (!artist.empty() && artist.front() == ' ') artist.remove_prefix(1);
    while (!artist.empty() && artist.back() == ' ') artist.remove_suffix(1);
    return artist.empty() || artist == "在线曲库" || artist == "在线音乐" ||
           artist == "SD卡音乐" || artist == "SD音乐" || artist == "SD卡" ||
           artist == "本地音乐" || artist == "网易云音乐";
}

std::string sanitize_fname_part(const std::string &raw, size_t max_len)
{
    std::string trimmed = raw;
    while (!trimmed.empty() && trimmed.front() == ' ') trimmed.erase(trimmed.begin());
    std::string out;
    out.reserve(std::min(trimmed.size(), max_len) + 4);
    size_t length = std::min(trimmed.size(), max_len);
    while (length < trimmed.size() && length > 0 && (static_cast<unsigned char>(trimmed[length]) & 0xc0) == 0x80) {
        --length;
    }
    for (unsigned char c : std::string_view(trimmed).substr(0, length)) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|' || c < 0x20) {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '.')) {
        out.erase(out.begin());
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    return out;
}

std::string make_clean_final_path(const std::string &song_name, const std::string &artist,
                                  const std::string &subdir = "")
{
    const std::string base_dir = (subdir == "netease") ? "/sdcard/music/netease/" : "/sdcard/music/";
    if (!is_generic_artist(artist)) {
        const std::string clean_artist = sanitize_fname_part(artist, 28);
        if (!clean_artist.empty()) {
            std::string clean_title = sanitize_fname_part(song_name, 36);
            if (clean_title.empty()) clean_title = "online_song";
            return base_dir + clean_title + " - " + clean_artist + ".mp3";
        }
    }
    std::string clean_title = sanitize_fname_part(song_name, 48);
    if (clean_title.empty()) clean_title = "online_song";
    return base_dir + clean_title + ".mp3";
}

std::string make_legacy_final_path(const std::string &song_name, const std::string &url)
{
    uint64_t fingerprint = 14695981039346656037ULL;
    for (unsigned char byte : url) {
        fingerprint = (fingerprint ^ byte) * 1099511628211ULL;
    }
    std::string clean_title = sanitize_fname_part(song_name, 48);
    if (clean_title.empty()) clean_title = "online_song";
    char suffix[24];
    snprintf(suffix, sizeof(suffix), "-%016llx.mp3", static_cast<unsigned long long>(fingerprint));
    return "/sdcard/music/" + clean_title + suffix;
}

struct ResponseHeaders {
    std::string etag;
    std::string content_range;
    std::string location;
};

esp_err_t read_response_header(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_HEADER || !event->header_key || !event->header_value) {
        return ESP_OK;
    }
    auto &headers = *static_cast<ResponseHeaders *>(event->user_data);
    const std::string_view value(event->header_value);
    if (strcasecmp(event->header_key, "ETag") == 0 && value.size() <= 192) {
        headers.etag = value;
    } else if (strcasecmp(event->header_key, "Content-Range") == 0 && value.size() <= 96) {
        headers.content_range = value;
    } else if (strcasecmp(event->header_key, "Location") == 0 && value.size() <= 512) {
        headers.location = value;
    }
    return ESP_OK;
}

std::string url_host_for_log(std::string_view url)
{
    const size_t scheme = url.find("://");
    const size_t start = (scheme == std::string_view::npos) ? 0 : (scheme + 3);
    const size_t end = url.find_first_of("/?", start);
    return std::string(url.substr(0, end));
}

std::string resolve_redirect_url(std::string_view base, std::string_view loc)
{
    while (!loc.empty() && (loc.front() == ' ' || loc.front() == '\t')) loc.remove_prefix(1);
    while (!loc.empty() && (loc.back() == ' ' || loc.back() == '\t' || loc.back() == '\r' || loc.back() == '\n')) {
        loc.remove_suffix(1);
    }
    if (loc.empty()) return {};
    if (loc.starts_with("http://") || loc.starts_with("https://")) {
        return std::string(loc);
    }
    const size_t scheme_end = base.find("://");
    if (scheme_end == std::string_view::npos) return std::string(loc);
    const std::string_view scheme = base.substr(0, scheme_end);
    const size_t auth_start = scheme_end + 3;
    const size_t path_start = base.find('/', auth_start);
    const std::string_view origin = (path_start == std::string_view::npos) ? base : base.substr(0, path_start);
    if (loc.starts_with("//")) {
        return std::string(scheme) + ":" + std::string(loc);
    }
    if (loc.starts_with("/")) {
        return std::string(origin) + std::string(loc);
    }
    const size_t q = base.find('?', auth_start);
    const std::string_view no_query = (q == std::string_view::npos) ? base : base.substr(0, q);
    const size_t last_slash = no_query.rfind('/');
    if (last_slash != std::string_view::npos && last_slash >= auth_start) {
        return std::string(no_query.substr(0, last_slash + 1)) + std::string(loc);
    }
    return std::string(origin) + "/" + std::string(loc);
}

bool strong_etag(std::string_view tag)
{
    if (tag.size() < 2 || tag.front() != '"' || tag.back() != '"') {
        return false;
    }
    tag.remove_prefix(1);
    tag.remove_suffix(1);
    return std::all_of(tag.begin(), tag.end(), [](unsigned char c) {
        return c > 0x20 && c != '"' && c != 0x7f;
    });
}

int64_t remainder_total(std::string_view range, int64_t offset, int64_t response_len)
{
    constexpr std::string_view prefix = "bytes ";
    if (range.substr(0, prefix.size()) != prefix || offset <= 0) {
        return 0;
    }
    const char *limit = range.data() + range.size();
    int64_t start = 0, end = 0, total = 0;
    const auto first = std::from_chars(range.data() + prefix.size(), limit, start);
    if (first.ec != std::errc{} || first.ptr == limit || *first.ptr != '-' || start != offset) {
        return 0;
    }
    const auto last = std::from_chars(first.ptr + 1, limit, end);
    if (last.ec != std::errc{} || last.ptr == limit || *last.ptr != '/' || end < start) {
        return 0;
    }
    const auto size = std::from_chars(last.ptr + 1, limit, total);
    if (size.ec != std::errc{} || size.ptr != limit || total <= end || end != total - 1 ||
        (response_len > 0 && response_len != total - start)) {
        return 0;
    }
    return total;
}

}  // namespace

MusicDownloader &MusicDownloader::get_instance()
{
    static MusicDownloader inst;
    return inst;
}

void MusicDownloader::update_wifi_ps_locked()
{
    const bool downloading = s_st.state == DownloadState::Downloading;
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE && CONFIG_BT_ENABLED
    // Keep modem sleep during an A2DP connection so both radios get their coexistence slots.
    const wifi_ps_type_t requested = s_stream_boost && !s_bluetooth_audio_connected
                                     ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
#else
    const wifi_ps_type_t requested = (s_stream_boost || downloading || s_lan_upload_boost || s_cloud_transfer_boost) ?
                                     WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
#endif
    wifi_ps_type_t current;
    if (esp_wifi_get_ps(&current) != ESP_OK || current == requested) {
        return;
    }
    const esp_err_t err = esp_wifi_set_ps(requested);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi power save=%s (music=%d download=%d lan=%d cloud=%d)",
                 requested == WIFI_PS_NONE ? "off" : "modem", s_stream_boost, downloading,
                 s_lan_upload_boost, s_cloud_transfer_boost);
    } else {
        ESP_LOGW(TAG, "Failed to set Wi-Fi power save: %s", esp_err_to_name(err));
    }
}

void MusicDownloader::set_stream_boost(bool enable)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_stream_boost == enable) {
        return;
    }
    s_stream_boost = enable;
    update_wifi_ps_locked();
}

void MusicDownloader::set_bluetooth_audio_connected(bool connected)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_bluetooth_audio_connected == connected) return;
    s_bluetooth_audio_connected = connected;
    update_wifi_ps_locked();
}

void MusicDownloader::set_lan_upload_boost(bool enable)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_lan_upload_boost == enable) return;
    s_lan_upload_boost = enable;
    update_wifi_ps_locked();
}

void MusicDownloader::set_cloud_transfer_boost(bool enable)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_cloud_transfer_boost == enable) return;
    s_cloud_transfer_boost = enable;
    update_wifi_ps_locked();
}

std::string MusicDownloader::find_downloaded_url(const std::string &song_name, const std::string &url,
                                                 const std::string &artist, const std::string &subdir) const
{
    storage::SdAccess sd;
    if (!sd || song_name.empty()) {
        return {};
    }
    auto check_file = [](const std::string &full) -> std::string {
        if (full.empty()) return {};
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            return "file://" + full.substr(1);
        }
        return {};
    };
    if (subdir == "netease") {
        netease_cache::recover_download(make_clean_final_path(song_name, artist, "netease"));
        if (std::string u = check_file(make_clean_final_path(song_name, artist, "netease")); !u.empty()) {
            return u;
        }
        if (!is_generic_artist(artist)) {
            if (std::string u = check_file(make_clean_final_path(song_name, "", "netease")); !u.empty()) {
                return u;
            }
        }
        return {};
    }
    if (std::string u = check_file(make_clean_final_path(song_name, artist)); !u.empty()) {
        return u;
    }
    if (!is_generic_artist(artist)) {
        if (std::string u = check_file(make_clean_final_path(song_name, "")); !u.empty()) {
            return u;
        }
    }
    if (!url.empty()) {
        if (std::string u = check_file(make_legacy_final_path(song_name, url)); !u.empty()) {
            return u;
        }
    }
    return {};
}

DownloadStatus MusicDownloader::status() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_st;
}

void MusicDownloader::pause()
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_st.state == DownloadState::Downloading) {
        s_pause_req.store(true, std::memory_order_release);
        s_st.message = "正在暂停...";
    }
}

void MusicDownloader::cancel()
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_cancel_req.store(true, std::memory_order_release);
    if (!s_worker_running.load(std::memory_order_acquire)) {
        storage::SdAccess sd;
        if (sd && storage::sd_generation() == s_download_sd_generation && !s_st.final_path.empty()) {
            remove((s_st.final_path + ".part").c_str());
        }
        s_st = DownloadStatus{};
        s_resume_etag.clear();
        update_wifi_ps_locked();
    }
}

void MusicDownloader::toggle_or_start(const std::string &song_name, const std::string &url,
                                      const std::string &artist, const std::string &subdir, bool prefer_direct)
{
    std::lock_guard<std::mutex> lock(s_mu);
    const bool same_song = (s_st.song_name == song_name && s_st.url == url);
    if (same_song && s_st.state == DownloadState::Downloading) {
        s_pause_req.store(true, std::memory_order_release);
        s_st.message = "已暂停";
        return;
    }

    if (s_worker_running.load(std::memory_order_acquire)) {
        /* Another download is active; request pause so user can switch shortly. */
        s_pause_req.store(true, std::memory_order_release);
        return;
    }

    start_locked(song_name, url, artist, subdir, prefer_direct);
}

DownloadStatus MusicDownloader::start_or_resume(const std::string &song_name, const std::string &url,
                                                const std::string &artist, const std::string &subdir, bool prefer_direct,
                                                std::string download_meta)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_worker_running.load(std::memory_order_acquire)) {
        if (s_st.state == DownloadState::Downloading && s_st.url == url &&
            !s_pause_req.load(std::memory_order_acquire) && !s_cancel_req.load(std::memory_order_acquire)) return s_st;
        DownloadStatus busy;
        busy.message = "已有音乐下载任务，请稍后再试";
        return busy;
    }
    start_locked(song_name, url, artist, subdir, prefer_direct, std::move(download_meta));
    return s_st;
}

void MusicDownloader::start_locked(const std::string &song_name, const std::string &url,
                                   const std::string &artist, const std::string &subdir, bool prefer_direct,
                                   std::string download_meta, std::string destination, int64_t upgrade_id)
{
    storage::SdAccess sd;
    if (!sd || song_name.empty() || url.empty()) {
        s_st = DownloadStatus{};
        s_st.state = DownloadState::Error;
        s_st.song_name = song_name;
        s_st.url = url;
        s_st.message = !sd ? storage::sd_unavailable_message() : "歌曲下载地址无效";
        return;
    }
    const auto generation = storage::sd_generation();
    const bool same_card = generation == s_download_sd_generation;
    s_download_sd_generation = generation;
    const bool same_song = same_card && s_st.song_name == song_name && s_st.url == url;
    if (!same_song || !download_meta.empty()) s_download_meta = std::move(download_meta);
    s_upgrade_id = upgrade_id;
    const std::string final_path = upgrade_id ? std::move(destination) : make_clean_final_path(song_name, artist, subdir);
    if (const std::string existing = upgrade_id ? std::string{} : find_downloaded_url(song_name, url, artist, subdir);
        !existing.empty()) {
        s_st = DownloadStatus{};
        s_st.state = DownloadState::Done;
        s_st.song_name = song_name;
        s_st.url = url;
        s_st.final_path = "/" + existing.substr(7);
        s_st.percent = 100;
        s_st.message = "已下载";
        s_resume_etag.clear();
        return;
    }
    s_prefer_direct = prefer_direct;
    if (same_song && s_st.state == DownloadState::Paused && s_st.final_path == final_path) {
        /* Resume from existing .part file */
        s_st.url = url;
        s_st.state = DownloadState::Downloading;
        s_st.message = "继续下载...";
    } else {
        /* Fresh download */
        if (same_card && !s_st.final_path.empty() && s_st.final_path != final_path) {
            remove((s_st.final_path + ".part").c_str());
        }
        remove((final_path + ".part").c_str());
        s_resume_etag.clear();
        s_st = DownloadStatus{};
        s_st.state = DownloadState::Downloading;
        s_st.song_name = song_name;
        s_st.url = url;
        s_st.final_path = final_path;
        s_st.message = "连接中...";
    }
    s_pause_req.store(false, std::memory_order_release);
    s_cancel_req.store(false, std::memory_order_release);
    watch_alarm::AlarmManager::get_instance().update_activity(
        "music_dl", "音乐下载", s_st.song_name, s_st.percent, 0);
    update_wifi_ps_locked();
    launch_worker_locked();
}

bool MusicDownloader::upgrade_netease_quality(std::vector<netease_cache::QualityUpgrade> jobs)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (jobs.empty() || s_worker_running.load()) return false;
    std::reverse(jobs.begin(), jobs.end());
    s_quality_failures = 0;
    s_quality_jobs = std::move(jobs);
    start_next_quality_upgrade_locked();
    return s_worker_running.load();
}

void MusicDownloader::start_next_quality_upgrade_locked()
{
    if (s_quality_jobs.empty()) return;
    storage::SdAccess sd;
    auto job = std::move(s_quality_jobs.back());
    s_quality_jobs.pop_back();
    const bool same_card = sd && job.sd_generation == storage::sd_generation();
    const auto url = same_card ? netease_cache::signed_offline_audio_url(job.id, true) : std::string{};
    if (url.empty()) {
        s_st = DownloadStatus{};
        s_st.state = DownloadState::Error;
        s_st.song_name = job.title;
        s_st.message = same_card ? "歌曲下载地址无效" : "SD卡已移除";
    } else {
        start_locked(job.title, url, {}, "netease", true, {}, std::move(job.destination), job.id);
    }
    // Failed task allocation must not cause a tight loop over the entire queue.
    if (!s_worker_running.load()) s_quality_jobs.clear();
}

void MusicDownloader::launch_worker_locked()
{
    if (s_worker_running.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!s_worker_task && xTaskCreatePinnedToCoreWithCaps(worker_entry, "music_dl", 8192,
            this, 5, &s_worker_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_worker_running.store(false, std::memory_order_release);
        s_st.state = DownloadState::Error;
        s_st.message = "任务创建失败";
        watch_alarm::AlarmManager::get_instance().finish_activity("music_dl");
        update_wifi_ps_locked();
        return;
    }
    xTaskNotifyGive(s_worker_task);
}

void MusicDownloader::worker_entry(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        static_cast<MusicDownloader *>(arg)->worker_loop();
    }
}

void MusicDownloader::worker_loop()
{
    storage::SdAccess sd;
    const auto fail_start_locked = [this](const char *message) {
        s_st.state = DownloadState::Error;
        s_st.message = message;
        s_quality_jobs.clear();
        s_worker_running.store(false, std::memory_order_release);
        watch_alarm::AlarmManager::get_instance().finish_activity("music_dl");
        update_wifi_ps_locked();
    };
    std::string url, final_path, part_path, resume_etag, download_meta;
    int64_t resume_offset = 0;
    bool prefer_direct = false;
    int64_t upgrade_id = 0;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!sd || s_download_sd_generation != storage::sd_generation()) {
            fail_start_locked("SD卡已移除");
            return;
        }
        url = s_st.url;
        final_path = s_st.final_path;
        part_path = final_path + ".part";
        prefer_direct = s_prefer_direct;
        download_meta = s_download_meta;
        upgrade_id = s_upgrade_id;
        struct stat pst{};
        resume_etag = s_resume_etag;
        if (strong_etag(resume_etag) && stat(part_path.c_str(), &pst) == 0 && pst.st_size > 0) {
            resume_offset = static_cast<int64_t>(pst.st_size);
        }
        s_st.downloaded_bytes = resume_offset;
    }

    const bool quality_upgrade = upgrade_id > 0;
    mkdir("/sdcard/music", 0755);
    if (final_path.starts_with("/sdcard/music/netease/")) {
        mkdir("/sdcard/music/netease", 0755);
    }

    auto *net_buf = static_cast<uint8_t *>(heap_caps_malloc(kHttpReadBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto *wr_buf = storage::allocate_sd_io_buffer(kSdWriteBufSize);
    if (net_buf == nullptr || wr_buf == nullptr) {
        if (net_buf) heap_caps_free(net_buf);
        if (wr_buf) heap_caps_free(wr_buf);
        std::lock_guard<std::mutex> lock(s_mu);
        fail_start_locked("内存不足");
        return;
    }

    ResponseHeaders headers;
    bool finished = false;
    bool metadata_failed = false;
    bool paused = false;
    bool canceled = false;
    std::string err_msg = "网络中断";

    /* Bound devices download through the signed buffered Cloud MP3 endpoint (exact Content-Length,
       same 96 kbps mono optimization as live playback), falling back to direct URL if needed. */
    const bool signed_offline = url.find("/api/device/netease/offline.mp3?") != std::string::npos;
    const std::string proxy_url = signed_offline ? std::string{} : watch_cloud::build_music_proxy_url(url, true);
    struct AttemptPlan {
        std::string fetch_url;
        bool via_proxy;
    };
    AttemptPlan plans[2];
    int plan_count = 0;
    if (prefer_direct) {
        plans[plan_count++] = {url, false};
        if (!proxy_url.empty()) {
            plans[plan_count++] = {proxy_url, true};
        }
    } else {
        if (!proxy_url.empty()) {
            plans[plan_count++] = {proxy_url, true};
        }
        plans[plan_count++] = {url, false};
    }

    for (int pi = 0; pi < plan_count && !finished && !paused && !canceled; ++pi) {
        const bool via_proxy = plans[pi].via_proxy;
        if (pi > 0) {
            ESP_LOGW(TAG, "Primary download attempt failed (%s), switching to %s",
                     err_msg.c_str(), via_proxy ? "cloud proxy" : "direct URL");
            remove(part_path.c_str());
            resume_offset = 0;
            resume_etag.clear();
            err_msg = "网络中断";
        }
        if (via_proxy) {
            ESP_LOGI(TAG, "Starting cloud-proxy download for %s (resume=%lld B)",
                     s_st.song_name.c_str(), static_cast<long long>(resume_offset));
        }

        watch_ota::AudioPriority audio_priority{};
        bool yielded = false;
        int err_tries = 0;
        while (err_tries < 4 && !finished && !paused && !canceled) {
            if (err_tries > 0 && !yielded) {
                ESP_LOGW(TAG, "Auto-resuming download attempt %d at offset %lld B (%s)",
                         err_tries + 1, static_cast<long long>(resume_offset), err_msg.c_str());
                vTaskDelay(pdMS_TO_TICKS(450));
                err_msg = "网络中断";
            }

            /* Never sleep on an open TCP window; instead give a buffering/recovering online audio
               stream a clean head start before opening (or Range-resuming) the download socket. */
            const int wait_limit = yielded ? 40 : 16;
            for (int poll = 0; poll <= wait_limit; ++poll) {
                if (s_cancel_req.load(std::memory_order_acquire) ||
                    s_pause_req.load(std::memory_order_acquire) || !storage::sd_ready()) {
                    break;
                }
                const auto music = MusicSession::get_instance().snapshot(false);
                const bool net_music = music.can_pause &&
                    (music.play_url.starts_with("https://") || music.play_url.starts_with("http://"));
                const bool recovering = yielded && (poll < 8 || music.buffer_bytes < 64 * 1024);
                if (!net_music || (!music.buffering && !recovering) || poll == wait_limit) break;
                vTaskDelay(pdMS_TO_TICKS(250));
            }
            yielded = false;

            std::string active_url = plans[pi].fetch_url;
            esp_http_client_handle_t client = nullptr;
            int64_t content_len = -1;
            int status_code = 0;
            bool connected_ok = false;
            bool can_retry_resume = false;

            for (int hop = 0; hop < 5 && !s_cancel_req.load(std::memory_order_acquire) &&
                                  !s_pause_req.load(std::memory_order_acquire); ++hop) {
                bool opened = false;
                for (int attempt = 0; attempt < 2 && !s_cancel_req.load(std::memory_order_acquire) &&
                                          !s_pause_req.load(std::memory_order_acquire); ++attempt) {
                    headers = ResponseHeaders{};
                    esp_http_client_config_t cfg = {};
                    cfg.url = active_url.c_str();
                    cfg.timeout_ms = (via_proxy || signed_offline) ? 45000 : 20000;
                    cfg.user_agent = "Mozilla/5.0 (Linux; Android 13) AppleWebKit/537.36";
                    cfg.crt_bundle_attach = esp_crt_bundle_attach;
                    cfg.buffer_size = static_cast<int>(kHttpReadBufSize);
                    cfg.buffer_size_tx = 2048;
                    cfg.event_handler = read_response_header;
                    cfg.user_data = &headers;

                    client = esp_http_client_init(&cfg);
                    if (!client) {
                        err_msg = "内存不足";
                        break;
                    }
                    bool request_ready = true;
                    if (resume_offset > 0 && strong_etag(resume_etag)) {
                        char rhdr[48];
                        snprintf(rhdr, sizeof(rhdr), "bytes=%lld-", static_cast<long long>(resume_offset));
                        request_ready = esp_http_client_set_header(client, "Range", rhdr) == ESP_OK &&
                                        esp_http_client_set_header(client, "If-Range", resume_etag.c_str()) == ESP_OK;
                    }
                    const esp_err_t open_err = request_ready ? esp_http_client_open(client, 0) : ESP_FAIL;
                    if (open_err == ESP_OK) {
                        opened = true;
                        break;
                    }
                    ESP_LOGW(TAG, "Download open failed (%s) host=%s proxy=%d attempt=%d",
                             esp_err_to_name(open_err), url_host_for_log(active_url).c_str(),
                             via_proxy ? 1 : 0, attempt + 1);
                    esp_http_client_cleanup(client);
                    client = nullptr;
                    if (attempt == 0) {
                        vTaskDelay(pdMS_TO_TICKS(600));
                    }
                }
                if (!opened) {
                    if (!via_proxy) {
                        watch_cloud::CloudClient::get_instance().probe_internet_now();
                    }
                    break;
                }

                content_len = esp_http_client_fetch_headers(client);
                status_code = esp_http_client_get_status_code(client);
                const bool is_redirect = (status_code == 301 || status_code == 302 || status_code == 303 ||
                                          status_code == 307 || status_code == 308);
                if (is_redirect && !headers.location.empty()) {
                    std::string next_url = resolve_redirect_url(active_url, headers.location);
                    ESP_LOGI(TAG, "Download redirect (%d) -> %s", status_code, url_host_for_log(next_url).c_str());
                    esp_http_client_close(client);
                    esp_http_client_cleanup(client);
                    client = nullptr;
                    if (!next_url.empty()) {
                        active_url = std::move(next_url);
                        continue;
                    }
                    err_msg = "重定向无效";
                    break;
                }
                connected_ok = true;
                break;
            }

            if (s_cancel_req.load(std::memory_order_acquire)) {
                canceled = true;
            } else if (s_pause_req.load(std::memory_order_acquire)) {
                paused = true;
            }

            if (client != nullptr) {
                if (connected_ok && !canceled && !paused) {
                    const bool chunked = esp_http_client_is_chunked_response(client);
                    const int64_t range_total = (status_code == 206 && headers.etag == resume_etag)
                                                ? remainder_total(headers.content_range, resume_offset, content_len) : 0;
                    if ((status_code == 200 && (content_len > 0 || chunked)) || range_total > 0) {
                        const bool server_resumed = range_total > 0;
                        if (resume_offset > 0 && !server_resumed) {
                            audio_priority.range_supported = false;
                        }
                        if (!server_resumed) {
                            resume_offset = 0;
                        }
                        const int64_t total_bytes = server_resumed ? range_total : std::max<int64_t>(0, content_len);
                        FILE *fp = netease_cache::open_partial(part_path, resume_offset);
                        if (fp != nullptr) {
                            int64_t written = resume_offset;
                            size_t wr_fill = 0;
                            const int64_t dl_started_us = esp_timer_get_time();
                            int64_t last_speed_us = dl_started_us;
                            int64_t last_speed_bytes = written;
                            int smooth_kbps = 0;
                            {
                                std::lock_guard<std::mutex> lock(s_mu);
                                const int init_pct = (total_bytes > 0)
                                                     ? std::clamp<int>(static_cast<int>((written * 100) / total_bytes), 0, 99)
                                                     : -1;
                                s_st.downloaded_bytes = written;
                                s_st.total_bytes = total_bytes;
                                s_st.percent = init_pct;
                                s_st.message = via_proxy ? "代理下载中" : "下载中";
                                watch_alarm::AlarmManager::get_instance().update_activity(
                                    "music_dl", via_proxy ? "代理下载" : "音乐下载", s_st.song_name, init_pct, 0);
                            }

                            auto flush_wr = [&]() -> bool {
                                if (wr_fill == 0) return true;
                                const size_t w = fwrite(wr_buf, 1, wr_fill, fp);
                                const bool ok = (w == wr_fill);
                                wr_fill = 0;
                                return ok;
                            };

                            bool io_ok = true;
                            int64_t next_audio_check_us = 0;
                            size_t read_chunk = kHttpReadBufSize;
                            while (true) {
                                if (!storage::sd_ready()) {
                                    io_ok = false;
                                    err_msg = "SD卡已移除";
                                    break;
                                }
                                if (s_cancel_req.load(std::memory_order_acquire)) {
                                    canceled = true;
                                    break;
                                }
                                if (s_pause_req.load(std::memory_order_acquire)) {
                                    paused = true;
                                    break;
                                }
                                const int r = esp_http_client_read(client, reinterpret_cast<char *>(net_buf),
                                                                   static_cast<int>(read_chunk));
                                if (r < 0) {
                                    io_ok = false;
                                    err_msg = "读取超时";
                                    break;
                                }
                                if (r == 0) {
                                    break;
                                }
                                if (total_bytes > 0 && r > total_bytes - written) {
                                    io_ok = false;
                                    err_msg = "下载大小不符";
                                    break;
                                }

                                /* Coalesce reads into 32 KB SD writes to avoid FATFS cluster stalls */
                                size_t off = 0;
                                size_t rem = static_cast<size_t>(r);
                                while (rem > 0) {
                                    const size_t space = kSdWriteBufSize - wr_fill;
                                    const size_t chunk = std::min(rem, space);
                                    memcpy(wr_buf + wr_fill, net_buf + off, chunk);
                                    wr_fill += chunk;
                                    off += chunk;
                                    rem -= chunk;
                                    if (wr_fill == kSdWriteBufSize) {
                                        if (!flush_wr()) {
                                            io_ok = false;
                                            err_msg = "SD写入失败";
                                            break;
                                        }
                                    }
                                }
                                if (!io_ok) break;

                                written += r;
                                const int64_t now_us = esp_timer_get_time();
                                if (now_us >= next_audio_check_us) {
                                    next_audio_check_us = now_us + 500000;
                                    const auto music = MusicSession::get_instance().snapshot(false);
                                    const bool streaming = music.can_pause && music.buffer_capacity &&
                                        (music.play_url.starts_with("https://") || music.play_url.starts_with("http://")) &&
                                        (!music.duration_ms || music.elapsed_ms + 8000ULL < music.duration_ms);
                                    read_chunk = streaming ? 4096 : kHttpReadBufSize;
                                    const size_t rem_bytes = (total_bytes > written)
                                        ? static_cast<size_t>(total_bytes - written) : 0;
                                    if (strong_etag(headers.etag) &&
                                        audio_priority.sample(music.session_epoch, streaming, music.buffer_bytes,
                                                              music.buffer_speed_kbps, rem_bytes)) {
                                        ESP_LOGW(TAG, "MusicDL yielding at %lld B for audio (buf=%u speed=%u kbps)",
                                                 static_cast<long long>(written),
                                                 static_cast<unsigned>(music.buffer_bytes),
                                                 static_cast<unsigned>(music.buffer_speed_kbps));
                                        yielded = true;
                                        break;
                                    }
                                }
                                if ((now_us - last_speed_us) >= 600000) {
                                    const int64_t dt_ms = std::max<int64_t>(1, (now_us - last_speed_us) / 1000);
                                    const int inst_kbps = static_cast<int>(((written - last_speed_bytes) * 1000) / (dt_ms * 1024));
                                    smooth_kbps = (smooth_kbps == 0) ? inst_kbps : ((smooth_kbps * 6 + inst_kbps * 4 + 5) / 10);
                                    const int kbps = smooth_kbps;
                                    const int pct = (total_bytes > 0)
                                                    ? std::clamp<int>(static_cast<int>((written * 100) / total_bytes), 0, 99)
                                                    : -1;
                                    {
                                        std::lock_guard<std::mutex> lock(s_mu);
                                        s_st.downloaded_bytes = written;
                                        s_st.percent = pct;
                                        s_st.speed_kbps = kbps;
                                        std::string detail = s_st.song_name;
                                        if (pct < 0) {
                                            char sz[32];
                                            if (written >= 1024 * 1024) {
                                                snprintf(sz, sizeof(sz), " · %.1fMB", static_cast<double>(written) / (1024.0 * 1024.0));
                                            } else {
                                                snprintf(sz, sizeof(sz), " · %lldKB", static_cast<long long>(written / 1024));
                                            }
                                            detail += sz;
                                        }
                                        watch_alarm::AlarmManager::get_instance().update_activity(
                                            "music_dl", via_proxy ? "代理下载" : "音乐下载", detail, pct, kbps);
                                    }
                                    last_speed_us = now_us;
                                    last_speed_bytes = written;
                                }
                            }

                            const bool flushed_ok = flush_wr();
                            if (io_ok && !flushed_ok) {
                                io_ok = false;
                                err_msg = "SD写入失败";
                            }
                            const bool closed_ok = netease_cache::close_partial(fp, part_path);
                            if (!closed_ok) {
                                io_ok = false;
                                err_msg = "SD写入失败";
                            }

                            if (!canceled && paused && io_ok) {
                                // Only the response whose bytes are on disk can identify this prefix.
                                resume_etag = headers.etag;
                                std::lock_guard<std::mutex> lock(s_mu);
                                s_st.downloaded_bytes = written;
                                s_st.speed_kbps = 0;
                                if (total_bytes > 0) {
                                    s_st.percent = std::clamp<int>(static_cast<int>((written * 100) / total_bytes), 0, 99);
                                } else {
                                    s_st.percent = -1;
                                }
                            } else if (!canceled && !paused && yielded && io_ok && flushed_ok && closed_ok &&
                                       written > resume_offset && strong_etag(headers.etag) &&
                                       (total_bytes == 0 || written < total_bytes)) {
                                resume_offset = written;
                                resume_etag = headers.etag;
                                can_retry_resume = true;
                                std::lock_guard<std::mutex> lock(s_mu);
                                s_st.downloaded_bytes = written;
                                s_st.speed_kbps = 0;
                                if (total_bytes > 0) {
                                    s_st.percent = std::clamp<int>(static_cast<int>((written * 100) / total_bytes), 0, 99);
                                }
                                s_st.message = "优先缓冲音乐...";
                            } else if (!canceled && !paused && io_ok && written > (via_proxy || signed_offline ? 4096 : 0) &&
                                       (total_bytes == 0 || written == total_bytes) &&
                                       esp_http_client_is_complete_data_received(client)) {
                                const bool committed = quality_upgrade ?
                                    netease_cache::commit_audio(part_path, final_path, upgrade_id) :
                                    storage::publish_new_file(part_path, final_path, static_cast<size_t>(written)) ==
                                        storage::PublishResult::Saved;
                                if (committed) {
                                    if (!quality_upgrade && final_path.starts_with("/sdcard/music/netease/")) {
                                        metadata_failed = !netease_cache::save_download_info(final_path, download_meta);
                                        if (metadata_failed) ESP_LOGW(TAG, "MP3 saved without metadata");
                                    }
                                    finished = true;
                                    const int64_t elapsed_ms = std::max<int64_t>(1, (esp_timer_get_time() - dl_started_us) / 1000);
                                    const int avg_kbps = static_cast<int>((written * 1000LL) / (elapsed_ms * 1024LL));
                                    ESP_LOGI(TAG, "Downloaded %s (%lld B in %lld ms, ~%d KB/s, proxy=%d)",
                                             final_path.c_str(), static_cast<long long>(written),
                                             static_cast<long long>(elapsed_ms), avg_kbps, via_proxy ? 1 : 0);
                                } else {
                                    err_msg = "保存失败";
                                }
                            } else if (!canceled) {
                                if (io_ok) {
                                    err_msg = "下载不完整";
                                }
                                if (flushed_ok && closed_ok && written > resume_offset &&
                                    (total_bytes == 0 || written < total_bytes) &&
                                    strong_etag(headers.etag) &&
                                    (err_msg == "读取超时" || err_msg == "下载不完整")) {
                                    resume_offset = written;
                                    resume_etag = headers.etag;
                                    can_retry_resume = true;
                                }
                            }
                            if (!io_ok) {
                                paused = false;
                            }
                        } else {
                            err_msg = "无法创建文件";
                        }
                    } else {
                        ESP_LOGW(TAG, "HTTP status=%d host=%s proxy=%d", status_code,
                                 url_host_for_log(active_url).c_str(), via_proxy ? 1 : 0);
                        if (status_code == 206 || status_code == 416) {
                            err_msg = "续传失败，请重试";
                        } else if (status_code == 503) {
                            err_msg = "代理繁忙，请稍后重试";
                        } else if (status_code == 504) {
                            err_msg = "代理超时，请重试";
                        } else if (status_code == 502 || status_code >= 500) {
                            err_msg = "代理异常，请重试";
                        } else if (status_code == 429) {
                            err_msg = "请求频繁，请稍候";
                        } else {
                            err_msg = "链接失效";
                        }
                    }
                }
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
            }

            if (!can_retry_resume) {
                break;
            }
            if (!yielded) {
                ++err_tries;
            }
        }

        /* Stop immediately on SD removal/write failure rather than retrying direct URL. */
        if (err_msg == "SD卡已移除" || err_msg == "SD写入失败" || err_msg == "无法创建文件" || err_msg == "保存失败") {
            break;
        }
    }

    heap_caps_free(net_buf);
    heap_caps_free(wr_buf);

    auto &am = watch_alarm::AlarmManager::get_instance();
    std::string notify_song;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        notify_song = s_st.song_name;
        if (!finished && s_cancel_req.load(std::memory_order_acquire)) canceled = true;
        s_resume_etag = paused && !canceled && strong_etag(resume_etag) ? resume_etag : std::string{};
        if (canceled) {
            if (storage::sd_generation() == s_download_sd_generation) remove(part_path.c_str());
            s_st = DownloadStatus{};
        } else if (finished) {
            s_st.state = DownloadState::Done;
            s_st.percent = 100;
            s_st.speed_kbps = 0;
            s_st.message = quality_upgrade ? "已升级高音质" :
                metadata_failed ? "已下载，歌曲信息保存失败" : "已下载";
        } else if (paused) {
            s_st.state = DownloadState::Paused;
            s_st.speed_kbps = 0;
            s_st.message = "已暂停";
        } else {
            s_st.state = DownloadState::Error;
            s_st.speed_kbps = 0;
            s_st.message = err_msg;
        }
        s_worker_running.store(false, std::memory_order_release);
        update_wifi_ps_locked();
        am.finish_activity("music_dl");
        if (s_cancel_req.load() || s_pause_req.load() || canceled || paused ||
            err_msg == "SD卡已移除" || err_msg == "SD写入失败" || err_msg == "无法创建文件") {
            s_quality_jobs.clear();
        }
        if (quality_upgrade && !finished && !canceled && !paused) ++s_quality_failures;
        if (quality_upgrade && !s_quality_jobs.empty()) {
            start_next_quality_upgrade_locked();
            if (s_worker_running.load()) return;
            // The next job failed to start. Report it instead of the previous song's success.
            finished = false;
            notify_song = s_st.song_name;
            err_msg = s_st.message;
            ++s_quality_failures;
        }
        if (quality_upgrade && !canceled && !paused && (s_quality_failures > 1 || (finished && s_quality_failures))) {
            notify_song = "批量升级";
            err_msg = std::to_string(s_quality_failures) + " 首失败";
            s_st.message = err_msg;
            s_st.state = DownloadState::Error;
            finished = false;
        }
    }
    if (!canceled && !paused && !notify_song.empty()) {
        if (finished) {
            Display::get_instance().send_storage_task([]() {
                MusicSession::get_instance().scan_local_tracks();
            });
            am.push_notification(quality_upgrade ? "音质升级完成" : "音乐下载完成",
                                 metadata_failed ? notify_song + " · 歌曲信息保存失败" : notify_song, "音乐");
        } else {
            am.push_notification(quality_upgrade ? "音质升级失败" : "音乐下载失败", notify_song + " · " + err_msg, "音乐");
        }
    }
}

}  // namespace media
