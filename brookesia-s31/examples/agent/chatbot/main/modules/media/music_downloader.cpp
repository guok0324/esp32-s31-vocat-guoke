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
bool s_lan_upload_boost = false;
std::string s_resume_etag;

std::string sanitize_fname(const std::string &raw)
{
    std::string out;
    out.reserve(64);
    size_t length = std::min(raw.size(), size_t{48});
    while (length < raw.size() && length > 0 && (static_cast<unsigned char>(raw[length]) & 0xc0) == 0x80) {
        --length;
    }
    for (unsigned char c : std::string_view(raw).substr(0, length)) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|' || c < 0x20) {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    return out.empty() ? std::string("online_song") : out;
}

std::string make_final_path(const std::string &song_name, const std::string &url)
{
    uint64_t fingerprint = 14695981039346656037ULL;
    for (unsigned char byte : url) {
        fingerprint = (fingerprint ^ byte) * 1099511628211ULL;
    }
    char suffix[24];
    snprintf(suffix, sizeof(suffix), "-%016llx.mp3", static_cast<unsigned long long>(fingerprint));
    return "/sdcard/music/" + sanitize_fname(song_name) + suffix;
}

struct ResponseHeaders {
    std::string etag;
    std::string content_range;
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
    }
    return ESP_OK;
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
    const wifi_ps_type_t requested = (s_stream_boost || downloading || s_lan_upload_boost) ?
                                     WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
    wifi_ps_type_t current;
    if (esp_wifi_get_ps(&current) != ESP_OK || current == requested) {
        return;
    }
    const esp_err_t err = esp_wifi_set_ps(requested);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi power save=%s (music=%d download=%d lan_upload=%d)",
                 requested == WIFI_PS_NONE ? "off" : "modem", s_stream_boost, downloading, s_lan_upload_boost);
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

void MusicDownloader::set_lan_upload_boost(bool enable)
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_lan_upload_boost = enable;
    update_wifi_ps_locked();
}

std::string MusicDownloader::find_downloaded_url(const std::string &song_name, const std::string &url) const
{
    storage::SdAccess sd;
    if (!sd || song_name.empty() || url.empty()) {
        return {};
    }
    const std::string full = make_final_path(song_name, url);
    struct stat st{};
    if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        return "file://" + full.substr(1);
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
        if (sd && !s_st.final_path.empty()) {
            remove((s_st.final_path + ".part").c_str());
        }
        s_st = DownloadStatus{};
        s_resume_etag.clear();
        update_wifi_ps_locked();
    }
}

void MusicDownloader::toggle_or_start(const std::string &song_name, const std::string &url)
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

    start_locked(song_name, url);
}

DownloadStatus MusicDownloader::start_or_resume(const std::string &song_name, const std::string &url)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_worker_running.load(std::memory_order_acquire)) {
        if (s_st.state == DownloadState::Downloading && s_st.url == url &&
            !s_pause_req.load(std::memory_order_acquire) && !s_cancel_req.load(std::memory_order_acquire)) return s_st;
        DownloadStatus busy;
        busy.message = "已有音乐下载任务，请稍后再试";
        return busy;
    }
    start_locked(song_name, url);
    return s_st;
}

void MusicDownloader::start_locked(const std::string &song_name, const std::string &url)
{
    storage::SdAccess sd;
    if (!sd || song_name.empty() || url.empty()) {
        s_st = DownloadStatus{};
        s_st.state = DownloadState::Error;
        s_st.song_name = song_name;
        s_st.url = url;
        s_st.message = !sd ? "未检测到SD卡" : "歌曲下载地址无效";
        return;
    }
    const bool same_song = (s_st.song_name == song_name && s_st.url == url);
    const std::string final_path = make_final_path(song_name, url);
    if (!find_downloaded_url(song_name, url).empty()) {
        s_st = DownloadStatus{};
        s_st.state = DownloadState::Done;
        s_st.song_name = song_name;
        s_st.url = url;
        s_st.final_path = final_path;
        s_st.percent = 100;
        s_st.message = "已下载";
        s_resume_etag.clear();
        return;
    }
    if (same_song && s_st.state == DownloadState::Paused) {
        /* Resume from existing .part file */
        s_st.url = url;
        s_st.final_path = final_path;
        s_st.state = DownloadState::Downloading;
        s_st.message = "继续下载...";
    } else {
        /* Fresh download */
        if (!s_st.final_path.empty() && s_st.final_path != final_path) {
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
    update_wifi_ps_locked();
    launch_worker_locked();
}

void MusicDownloader::launch_worker_locked()
{
    if (s_worker_running.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!s_worker_task && xTaskCreatePinnedToCoreWithCaps(worker_entry, "music_dl", 8192,
            this, 4, &s_worker_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_worker_running.store(false, std::memory_order_release);
        s_st.state = DownloadState::Error;
        s_st.message = "任务创建失败";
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
    if (!sd) {
        std::lock_guard<std::mutex> lock(s_mu);
        s_st.state = DownloadState::Error;
        s_st.message = "SD卡已移除";
        s_worker_running.store(false, std::memory_order_release);
        update_wifi_ps_locked();
        return;
    }
    std::string url, final_path, part_path, resume_etag;
    int64_t resume_offset = 0;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        url = s_st.url;
        final_path = s_st.final_path;
        part_path = final_path + ".part";
        struct stat pst{};
        resume_etag = s_resume_etag;
        if (strong_etag(resume_etag) && stat(part_path.c_str(), &pst) == 0 && pst.st_size > 0) {
            resume_offset = static_cast<int64_t>(pst.st_size);
        }
        s_st.downloaded_bytes = resume_offset;
    }

    mkdir("/sdcard/music", 0755);

    auto *net_buf = static_cast<uint8_t *>(heap_caps_malloc(kHttpReadBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto *wr_buf = static_cast<uint8_t *>(heap_caps_malloc(kSdWriteBufSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (net_buf == nullptr || wr_buf == nullptr) {
        if (net_buf) heap_caps_free(net_buf);
        if (wr_buf) heap_caps_free(wr_buf);
        std::lock_guard<std::mutex> lock(s_mu);
        s_st.state = DownloadState::Error;
        s_st.message = "内存不足";
        s_worker_running.store(false, std::memory_order_release);
        update_wifi_ps_locked();
        return;
    }

    ResponseHeaders headers;
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 15000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = static_cast<int>(kHttpReadBufSize);
    cfg.buffer_size_tx = 2048;
    cfg.event_handler = read_response_header;
    cfg.user_data = &headers;

    bool finished = false;
    bool paused = false;
    bool canceled = false;
    std::string err_msg = "网络中断";

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client != nullptr) {
        bool request_ready = true;
        if (resume_offset > 0) {
            char rhdr[48];
            snprintf(rhdr, sizeof(rhdr), "bytes=%lld-", static_cast<long long>(resume_offset));
            request_ready = esp_http_client_set_header(client, "Range", rhdr) == ESP_OK &&
                            esp_http_client_set_header(client, "If-Range", resume_etag.c_str()) == ESP_OK;
        }

        if (request_ready && esp_http_client_open(client, 0) == ESP_OK) {
            const int64_t content_len = esp_http_client_fetch_headers(client);
            const int status_code = esp_http_client_get_status_code(client);

            const bool chunked = esp_http_client_is_chunked_response(client);
            const int64_t range_total = status_code == 206 && headers.etag == resume_etag
                                        ? remainder_total(headers.content_range, resume_offset, content_len) : 0;
            if ((status_code == 200 && (content_len > 0 || chunked)) || range_total > 0) {
                const bool server_resumed = range_total > 0;
                if (!server_resumed) {
                    resume_offset = 0;
                }
                const int64_t total_bytes = server_resumed ? range_total : std::max<int64_t>(0, content_len);
                FILE *fp = fopen(part_path.c_str(), server_resumed ? "ab" : "wb");
                if (fp != nullptr) {
                    int64_t written = resume_offset;
                    size_t wr_fill = 0;
                    int64_t last_speed_us = esp_timer_get_time();
                    int64_t last_speed_bytes = written;
                    {
                        std::lock_guard<std::mutex> lock(s_mu);
                        s_st.downloaded_bytes = written;
                        s_st.total_bytes = total_bytes;
                        s_st.message = "下载中";
                    }

                    auto flush_wr = [&]() -> bool {
                        if (wr_fill == 0) return true;
                        const size_t w = fwrite(wr_buf, 1, wr_fill, fp);
                        const bool ok = (w == wr_fill);
                        wr_fill = 0;
                        return ok;
                    };

                    bool io_ok = true;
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
                        const int r = esp_http_client_read(client, reinterpret_cast<char *>(net_buf), kHttpReadBufSize);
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
                        if ((now_us - last_speed_us) >= 350000) {
                            const int64_t dt_ms = std::max<int64_t>(1, (now_us - last_speed_us) / 1000);
                            const int kbps = static_cast<int>(((written - last_speed_bytes) * 1000) / (dt_ms * 1024));
                            const int pct = (total_bytes > 0)
                                            ? std::clamp<int>(static_cast<int>((written * 100) / total_bytes), 0, 99)
                                            : 0;
                            {
                                std::lock_guard<std::mutex> lock(s_mu);
                                s_st.downloaded_bytes = written;
                                s_st.percent = pct;
                                s_st.speed_kbps = kbps;
                            }
                            last_speed_us = now_us;
                            last_speed_bytes = written;
                        }
                    }

                    if (io_ok && !flush_wr()) {
                        io_ok = false;
                        err_msg = "SD写入失败";
                    }
                    if (fclose(fp) != 0) {
                        io_ok = false;
                        err_msg = "SD写入失败";
                    }

                    if (canceled) {
                        remove(part_path.c_str());
                    } else if (paused && io_ok) {
                        std::lock_guard<std::mutex> lock(s_mu);
                        s_st.downloaded_bytes = written;
                        s_st.speed_kbps = 0;
                        if (total_bytes > 0) {
                            s_st.percent = std::clamp<int>(static_cast<int>((written * 100) / total_bytes), 0, 99);
                        }
                    } else if (!paused && io_ok && written > 0 &&
                               (total_bytes == 0 || written == total_bytes) &&
                               esp_http_client_is_complete_data_received(client)) {
                        if (rename(part_path.c_str(), final_path.c_str()) == 0) {
                            finished = true;
                            ESP_LOGI(TAG, "Downloaded %s (%lld B)", final_path.c_str(), static_cast<long long>(written));
                        } else {
                            err_msg = "保存失败";
                        }
                    } else if (io_ok) {
                        err_msg = "下载不完整";
                    }
                    if (!io_ok) {
                        paused = false;
                    }
                } else {
                    err_msg = "无法创建文件";
                }
            } else {
                ESP_LOGW(TAG, "HTTP status=%d", status_code);
                err_msg = status_code == 206 || status_code == 416 ? "续传失败，请重试" : "链接失效";
            }
            esp_http_client_close(client);
        }
        esp_http_client_cleanup(client);
    }

    heap_caps_free(net_buf);
    heap_caps_free(wr_buf);

    std::lock_guard<std::mutex> lock(s_mu);
    s_resume_etag = paused && strong_etag(headers.etag) ? headers.etag : std::string{};
    if (canceled) {
        s_st = DownloadStatus{};
    } else if (finished) {
        s_st.state = DownloadState::Done;
        s_st.percent = 100;
        s_st.speed_kbps = 0;
        s_st.message = "已下载";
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
}

}  // namespace media
