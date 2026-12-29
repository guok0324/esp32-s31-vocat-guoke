#include "modules/audio/media_focus.hpp"
/*
 * Unified device-side music session shared by ScreenMusic UI, XiaoZhi MCP tools,
 * and background playback/download orchestration.
 */
#include "music_session.hpp"
#include "music_sleep_timer.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <unordered_map>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/service_helper.hpp"
#include "modules/ai_agents.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/general_services.hpp"
#include "modules/media/netease_cache.hpp"
#include "modules/storage/storage_manager.hpp"

extern void ai_agents_set_local_music_status(bool playing, bool paused, const std::string &title, const std::string &url);
extern void ai_agents_invalidate_music_resume();

extern "C" {
typedef struct {
    bool active;
    bool buffering;
    uint32_t filled_bytes;
    uint32_t capacity_bytes;
    uint32_t target_bytes;
    uint32_t underrun_count;
    uint32_t speed_kbps;
} esp_asp_http_buffer_stats_t;

__attribute__((weak)) void esp_asp_http_buffer_get_stats(esp_asp_http_buffer_stats_t *out, const char *)
{
    if (out) {
        std::memset(out, 0, sizeof(*out));
    }
}
}

namespace media {
namespace {

using namespace esp_brookesia;
using AudioHelper = service::helper::Audio;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using BtSpeakerHelper = service::helper::BtSpeaker;

constexpr const char *TAG = "MusicSession";

// A single sample at track transitions, never in the decoder loop.
static void log_track_memory(const char *phase)
{
    multi_heap_info_t ram{};
    heap_caps_get_info(&ram, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "%s sram_free=%u largest=%u boot_min=%u", phase,
             static_cast<unsigned>(ram.total_free_bytes), static_cast<unsigned>(ram.largest_free_block),
             static_cast<unsigned>(ram.minimum_free_bytes));
}
constexpr size_t kMaxCatalogEntries = 96;
constexpr size_t kMaxOnlineResponseBytes = 8192;

std::mutex s_mu;
std::atomic<uint32_t> s_request_seq{0};
uint32_t s_session_epoch = 1;
uint32_t s_stopping_epoch = 0;
uint32_t s_manual_stop_generation = 0;
uint32_t s_unavailable_epoch = 0;
detail::MusicSleepTimer s_sleep;
bool s_sleep_worker_running = false;
unsigned s_sleep_retries = 0;

bool sleep_stop_pending_locked()
{
    return s_sleep.pending(s_session_epoch) || s_sleep.due(esp_timer_get_time());
}

std::vector<TrackItem> s_local_tracks;
std::vector<TrackItem> s_catalog;
TrackItem s_active_watch_track{};
std::vector<std::string> s_local_play_queue;
TrackItem s_last_online_track{};
std::string s_active_play_url;
std::string s_watch_state = "Idle";
uint32_t s_watch_elapsed_ms = 0;
uint32_t s_watch_duration_ms = 0;
int64_t s_watch_paused_since_us = 0;
int64_t s_watch_selection_us = 0;
std::string s_last_error;
int64_t s_netease_song_id = 0;
bool s_netease_liked = false;
std::string s_netease_lyric_line;
uint32_t s_netease_lyric_duration_ms = 0;
std::function<bool(const std::string &)> s_netease_ctrl;

bool s_bt_connected = false;
bool s_bt_playing = false;
int64_t s_bt_paused_since_us = 0;
std::string s_bt_peer;
std::string s_bt_title;
std::string s_bt_artist;
std::string s_bt_album;
uint32_t s_bt_duration_ms = 0;
uint32_t s_bt_elapsed_ms = 0;

uint32_t s_download_req_id = 0;
std::string s_download_track_id;
std::mutex s_download_request_mu;
std::string s_download_title;
std::string s_download_url;

bool s_proxy_fb_active = false;
std::string s_proxy_fb_proxy_url;
std::string s_proxy_fb_direct_url;
int64_t s_proxy_fb_started_us = 0;
std::once_flag s_proxy_conn_once;
std::optional<service::EventRegistry::SignalConnection> s_proxy_play_state_conn;

bool is_cloud_stream_proxy(const std::string &url)
{
    return url.find("/api/device/music/stream.mp3") != std::string::npos;
}

bool is_http_url(const std::string &url);

// A status poll and the previous track's Idle event can both beat an
// asynchronous Play to the audio service. Neither proves a start failure.
// Called with s_mu held. Explicit service rejections skip the grace period.
bool pending_network_start_locked(const std::string &state, bool rejected)
{
    return !rejected && state == "Idle" && s_watch_state == "Starting" &&
           s_watch_selection_us && is_http_url(s_active_play_url) &&
           esp_timer_get_time() - s_watch_selection_us < 1500000;
}

bool maybe_trigger_proxy_fallback(const std::string &url, const std::string &state,
                                  uint32_t elapsed_ms, bool repeated_underrun = false, bool rejected = false)
{
    std::string direct_url;
    std::string title;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!watch_audio::can_start_music() || !s_proxy_fb_active || s_unavailable_epoch == s_session_epoch ||
            s_stopping_epoch == s_session_epoch || sleep_stop_pending_locked() ||
            pending_network_start_locked(state, rejected)) return false;
        const bool netease = s_active_watch_track.source == MusicSource::Netease;
        const bool same_stream = url == s_proxy_fb_proxy_url || (url.empty() && s_active_play_url == s_proxy_fb_proxy_url);
        if (!same_stream) return false;
        const int64_t route_age_us = esp_timer_get_time() - s_proxy_fb_started_us;
        const bool too_late = route_age_us > 25000000LL;
        const bool online_or_ne = netease || s_active_watch_track.source == MusicSource::Online;
        const bool high_quality = netease && s_proxy_fb_proxy_url.find("&quality=high") != std::string::npos;
        const bool starved = online_or_ne && (high_quality || !is_cloud_stream_proxy(s_proxy_fb_proxy_url)) &&
                             state == "Playing" && repeated_underrun &&
                             route_age_us >= 8000000LL && elapsed_ms < 7000;
        if (too_late || (!starved && state == "Playing" && elapsed_ms >= (netease ? 7000u : 1500u))) {
            s_proxy_fb_active = false;
            s_proxy_fb_proxy_url.clear();
            s_proxy_fb_direct_url.clear();
            return false;
        }
        if (state != "Idle" && !starved) return false;
        if (!starved && elapsed_ms >= 1500) {
            s_proxy_fb_active = false;
            s_proxy_fb_proxy_url.clear();
            s_proxy_fb_direct_url.clear();
            return false;
        }
        if (s_proxy_fb_direct_url.empty()) return false;

        s_proxy_fb_active = false;
        direct_url = std::move(s_proxy_fb_direct_url);
        s_proxy_fb_proxy_url.clear();
        s_proxy_fb_direct_url.clear();
        s_active_play_url = direct_url;
        s_watch_selection_us = esp_timer_get_time();
        s_watch_state = "Starting";
        s_watch_elapsed_ms = 0;
        s_watch_duration_ms = 0;
        ++s_session_epoch;
        title = s_active_watch_track.title;
    }

    if (!AudioPlaybackHelper::is_running()) return false;
    ESP_LOGW(TAG, "Switching music stream after %s to %s",
             repeated_underrun ? "repeated buffer underruns" : "startup failure",
             is_cloud_stream_proxy(direct_url) ? "cloud proxy" : "direct source");
    MusicDownloader::get_instance().set_stream_boost(true);
    AudioHelper::PlayUrlConfig cfg{};
    cfg.interrupt = true;
    if (!AudioPlaybackHelper::call_function_async(
            AudioPlaybackHelper::FunctionId::Play, direct_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object())) {
        MusicDownloader::get_instance().set_stream_boost(false);
        return false;
    }
    ai_agents_set_local_music_status(true, false, title, direct_url);
    return true;
}

void ensure_proxy_state_listener()
{
    std::call_once(s_proxy_conn_once, []() {
        if (!AudioPlaybackHelper::is_available()) return;
        s_proxy_play_state_conn = AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::PlayStateChanged,
            [](const std::string &, const std::string &state_str) {
                if (state_str != "Idle") return;
                bool armed = false;
                {
                    std::lock_guard<std::mutex> lock(s_mu);
                    armed = s_proxy_fb_active;
                }
                if (!armed || !AudioPlaybackHelper::is_running()) return;
                AudioPlaybackHelper::call_function_async(
                    AudioPlaybackHelper::FunctionId::GetPlaybackStatus,
                    [](service::FunctionResult &&res) {
                        if (!res.success || !res.has_data()) return;
                        const auto &obj = res.get_data<boost::json::object>();
                        if (!obj.contains("url") || !obj.contains("state") || !obj.contains("elapsed_ms")) return;
                        const std::string u(obj.at("url").as_string());
                        const std::string st(obj.at("state").as_string());
                        const uint32_t el = static_cast<uint32_t>(std::max<int64_t>(0, obj.at("elapsed_ms").as_int64()));
                        (void)maybe_trigger_proxy_fallback(u, st, el);
                    });
            });
    });
}

uint64_t fnv1a64(std::string_view sv)
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        h = (h ^ c) * 1099511628211ULL;
    }
    return h;
}

std::string make_track_id(const char *prefix, std::string_view key)
{
    char buf[36];
    snprintf(buf, sizeof(buf), "%s:%016llx", prefix, static_cast<unsigned long long>(fnv1a64(key)));
    return buf;
}

bool has_audio_ext(const char *name)
{
    if (!name) return false;
    const size_t len = strlen(name);
    static const char *const kExts[] = {".mp3", ".wav", ".aac", ".flac", ".ogg", ".m4a"};
    for (const char *ext : kExts) {
        const size_t elen = strlen(ext);
        if (len > elen && strcasecmp(name + len - elen, ext) == 0) return true;
    }
    return false;
}

std::string strip_audio_ext(const std::string &name)
{
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0 && has_audio_ext(name.c_str())) {
        return name.substr(0, dot);
    }
    return name;
}

std::string to_lower_ascii(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c));
    }
    return out;
}

std::string trim_copy(std::string_view sv)
{
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

std::string strip_legacy_hash_suffix(std::string stem)
{
    if (stem.size() > 17 && stem[stem.size() - 17] == '-') {
        bool all_hex = true;
        for (size_t i = stem.size() - 16; i < stem.size(); ++i) {
            if (!std::isxdigit(static_cast<unsigned char>(stem[i]))) {
                all_hex = false;
                break;
            }
        }
        if (all_hex) {
            stem.resize(stem.size() - 17);
        }
    }
    return trim_copy(stem);
}

void split_title_artist_filename(const std::string &stem, std::string &out_title, std::string &out_artist)
{
    const size_t sep = stem.find(" - ");
    if (sep != std::string::npos) {
        std::string left = trim_copy(std::string_view(stem).substr(0, sep));
        std::string right = trim_copy(std::string_view(stem).substr(sep + 3));
        if (!left.empty() && !right.empty()) {
            out_title = std::move(left);
            out_artist = std::move(right);
            return;
        }
    }
    out_title = stem;
    out_artist.clear();
}

bool is_valid_utf8_text(std::string_view s)
{
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x20 || c == 0x7F) {
            if (c != ' ' && c != '\t') return false;
            ++i;
            continue;
        }
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t cont = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) {
            cont = 1;
            cp = c & 0x1F;
            if (cp < 2) return false;
        } else if ((c & 0xF0) == 0xE0) {
            cont = 2;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            cont = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + cont >= s.size()) return false;
        for (size_t k = 1; k <= cont; ++k) {
            const uint8_t b = static_cast<uint8_t>(s[i + k]);
            if ((b & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (b & 0x3F);
        }
        if ((cont == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
            (cont == 3 && (cp < 0x10000 || cp > 0x10FFFF))) {
            return false;
        }
        i += cont + 1;
    }
    return true;
}

void append_utf8_cp(uint32_t cp, std::string &out)
{
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
    if (cp < 0x80) {
        if (cp >= 0x20 && cp != 0x7F) out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string decode_id3_text(const uint8_t *data, size_t len)
{
    if (!data || len < 2) return {};
    const uint8_t enc = data[0];
    const uint8_t *p = data + 1;
    size_t rem = len - 1;
    if (enc == 0 || enc == 3) {
        size_t n = 0;
        while (n < rem && p[n] != 0) ++n;
        std::string s = trim_copy(std::string_view(reinterpret_cast<const char *>(p), n));
        return (!s.empty() && is_valid_utf8_text(s)) ? s : std::string{};
    }
    if (enc == 1 || enc == 2) {
        bool little_endian = false;
        if (enc == 1) {
            if (rem < 2) return {};
            if (p[0] == 0xFF && p[1] == 0xFE) little_endian = true;
            else if (p[0] == 0xFE && p[1] == 0xFF) little_endian = false;
            else return {};
            p += 2;
            rem -= 2;
        }
        std::string out;
        out.reserve(rem);
        for (size_t i = 0; i + 1 < rem; i += 2) {
            const uint16_t u = little_endian ? static_cast<uint16_t>(p[i] | (p[i + 1] << 8))
                                             : static_cast<uint16_t>((p[i] << 8) | p[i + 1]);
            if (u == 0) break;
            if (u >= 0xD800 && u <= 0xDBFF && i + 3 < rem) {
                const uint16_t u2 = little_endian ? static_cast<uint16_t>(p[i + 2] | (p[i + 3] << 8))
                                                  : static_cast<uint16_t>((p[i + 2] << 8) | p[i + 3]);
                if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                    const uint32_t cp = 0x10000u + ((static_cast<uint32_t>(u - 0xD800) << 10) | (u2 - 0xDC00));
                    append_utf8_cp(cp, out);
                    i += 2;
                    continue;
                }
            }
            append_utf8_cp(u, out);
        }
        return trim_copy(out);
    }
    return {};
}

void parse_mp3_tags(const std::string &full_path, std::string &out_title, std::string &out_artist)
{
    out_title.clear();
    out_artist.clear();
    if (full_path.size() <= 4 || strcasecmp(full_path.c_str() + full_path.size() - 4, ".mp3") != 0) {
        return;
    }
    FILE *fp = fopen(full_path.c_str(), "rb");
    if (!fp) return;

    uint8_t hdr[10]{};
    if (fread(hdr, 1, 10, fp) == 10 && hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3' &&
        (hdr[3] == 3 || hdr[3] == 4) && (hdr[5] & 0x80) == 0) {
        const uint8_t ver = hdr[3];
        const uint32_t tag_size = (static_cast<uint32_t>(hdr[6] & 0x7F) << 21) |
                                  (static_cast<uint32_t>(hdr[7] & 0x7F) << 14) |
                                  (static_cast<uint32_t>(hdr[8] & 0x7F) << 7) |
                                  static_cast<uint32_t>(hdr[9] & 0x7F);
        const long tag_end = 10L + static_cast<long>(std::min<uint32_t>(tag_size, 524288u));
        long pos = 10L;
        for (int frames = 0; frames < 64 && pos + 10L <= tag_end && (out_title.empty() || out_artist.empty()); ++frames) {
            uint8_t fhdr[10]{};
            if (fread(fhdr, 1, 10, fp) != 10) break;
            pos += 10L;
            if (fhdr[0] == 0) break;
            uint32_t fsize = 0;
            if (ver == 4) {
                if ((fhdr[4] & 0x80) || (fhdr[5] & 0x80) || (fhdr[6] & 0x80) || (fhdr[7] & 0x80)) break;
                fsize = (static_cast<uint32_t>(fhdr[4]) << 21) | (static_cast<uint32_t>(fhdr[5]) << 14) |
                        (static_cast<uint32_t>(fhdr[6]) << 7) | static_cast<uint32_t>(fhdr[7]);
            } else {
                fsize = (static_cast<uint32_t>(fhdr[4]) << 24) | (static_cast<uint32_t>(fhdr[5]) << 16) |
                        (static_cast<uint32_t>(fhdr[6]) << 8) | static_cast<uint32_t>(fhdr[7]);
            }
            if (fsize == 0 || pos + static_cast<long>(fsize) > tag_end) break;

            const bool want_title = (std::memcmp(fhdr, "TIT2", 4) == 0 && out_title.empty());
            const bool want_artist = (std::memcmp(fhdr, "TPE1", 4) == 0 && out_artist.empty());
            if ((want_title || want_artist) && fsize >= 2 && fsize <= 512) {
                uint8_t fbuf[512];
                if (fread(fbuf, 1, fsize, fp) != fsize) break;
                std::string val = decode_id3_text(fbuf, fsize);
                if (!val.empty()) {
                    if (want_title) out_title = std::move(val);
                    else out_artist = std::move(val);
                }
            } else {
                if (fseek(fp, static_cast<long>(fsize), SEEK_CUR) != 0) break;
            }
            pos += static_cast<long>(fsize);
        }
    }

    if (out_title.empty() || out_artist.empty()) {
        if (fseek(fp, 0, SEEK_END) == 0) {
            const long sz = ftell(fp);
            if (sz >= 128 && fseek(fp, sz - 128, SEEK_SET) == 0) {
                uint8_t tag1[128]{};
                if (fread(tag1, 1, 128, fp) == 128 && std::memcmp(tag1, "TAG", 3) == 0) {
                    auto read_v1 = [](const uint8_t *src, size_t cap) -> std::string {
                        size_t n = 0;
                        while (n < cap && src[n] != 0) ++n;
                        std::string s = trim_copy(std::string_view(reinterpret_cast<const char *>(src), n));
                        return (!s.empty() && is_valid_utf8_text(s)) ? s : std::string{};
                    };
                    if (out_title.empty()) out_title = read_v1(tag1 + 3, 30);
                    if (out_artist.empty()) out_artist = read_v1(tag1 + 33, 30);
                }
            }
        }
    }
    fclose(fp);
}

std::string url_encode(const std::string &s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

bool read_http_body_bounded(esp_http_client_handle_t client, std::string &body, size_t limit)
{
    char buffer[512];
    while (true) {
        const int bytes = esp_http_client_read(client, buffer, sizeof(buffer));
        if (bytes == 0) {
            return esp_http_client_is_complete_data_received(client) || !body.empty();
        }
        if (bytes < 0 || static_cast<size_t>(bytes) > limit - body.size()) {
            return false;
        }
        body.append(buffer, static_cast<size_t>(bytes));
    }
}

bool is_http_url(const std::string &url)
{
    return url.starts_with("http://") || url.starts_with("https://");
}

void persist_last_local_track(const std::string &url)
{
    if (url.empty() || url.size() > 224) return;
    if (watch_config::get().last_music_url == url) return;
    Display::get_instance().post_backend_task([url]() {
        watch_config::update_and_save([&url](watch_config::Config &c) {
            c.last_music_url = url;
        });
    });
}

}  // namespace

// Called from the audio service immediately before automatic resume, including
// the interval between a timer deadline and its periodic stop worker.
extern "C" bool vocat_music_stop_due()
{
    std::lock_guard lock(s_mu);
    return sleep_stop_pending_locked();
}

// The song-id endpoint tries standard quality before returning a source
// refusal. A validation error or a transport failure must still allow fallback.
extern "C" void vocat_music_source_refused(const char *url, const char *body)
{
    if (!url || !body) return;
    cJSON *root = cJSON_ParseWithOpts(body, nullptr, true);
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "detail"));
    const std::string_view detail = text ? text : "";
    const bool unavailable = detail == "版权受限或需要VIP" || detail == "VIP试听片段" || detail == "无完整音源";
    cJSON_Delete(root);
    if (!unavailable) return;
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_active_watch_track.source != MusicSource::Netease || s_active_play_url != url ||
        s_stopping_epoch == s_session_epoch) return;
    s_unavailable_epoch = s_session_epoch;
    s_last_error = "暂无完整音源";
    s_proxy_fb_active = false;
    ESP_LOGW(TAG, "No full NetEase source for current selection, epoch=%lu",
             static_cast<unsigned long>(s_session_epoch));
}

const char *music_source_name(MusicSource src)
{
    switch (src) {
    case MusicSource::Local: return "local";
    case MusicSource::Online: return "online";
    case MusicSource::Bluetooth: return "bluetooth";
    case MusicSource::Netease: return "netease";
    default: return "none";
    }
}

const char *play_status_name(PlayStatus st)
{
    switch (st) {
    case PlayStatus::Buffering: return "buffering";
    case PlayStatus::Playing: return "playing";
    case PlayStatus::Paused: return "paused";
    case PlayStatus::Error: return "error";
    default: return "idle";
    }
}

MusicSession &MusicSession::get_instance()
{
    static MusicSession inst;
    return inst;
}

void MusicSession::set_sleep_timer(unsigned minutes)
{
    // Reuse a single backend timer even when the user changes the duration
    // repeatedly. Neither the player page nor an LVGL timer has to stay alive.
    std::lock_guard lock(s_mu);
    s_sleep.set(minutes, esp_timer_get_time());
    if (!minutes || s_sleep_worker_running) return;
    auto scheduler = GeneralServices::get_instance().task_scheduler();
    s_sleep_worker_running = scheduler && scheduler->post_periodic(tick_sleep_timer, 1000);
    if (!s_sleep_worker_running) {
        s_sleep.set(0, 0);
        ESP_LOGW(TAG, "Unable to schedule music sleep timer");
    }
}

unsigned MusicSession::sleep_remaining_seconds() const
{
    std::lock_guard lock(s_mu);
    return s_sleep.remaining(esp_timer_get_time());
}

uint32_t MusicSession::playback_stop_generation() const
{
    std::lock_guard lock(s_mu);
    return s_sleep.generation() + s_manual_stop_generation;
}

bool MusicSession::tick_sleep_timer()
{
    uint32_t epoch;
    std::string url;
    {
        std::lock_guard lock(s_mu);
        const auto now = esp_timer_get_time();
        if (s_sleep.due(now)) {
            // Even between songs, invalidate any in-flight online resolver.
            s_sleep.expire(now, s_session_epoch);
            s_sleep_retries = 0;
        }
        if (s_sleep.armed()) return true;
        epoch = s_session_epoch;
        if (!s_sleep.pending(epoch) || s_active_watch_track.track_id.empty() ||
                s_active_play_url.empty() || s_stopping_epoch == epoch) {
            s_sleep.set(0, 0);
            s_sleep_worker_running = false;
            return false;
        }
        // A just-selected track submits Play asynchronously. Give its status
        // one poll to replace the previous URL before testing ownership.
        if (s_watch_selection_us && now - s_watch_selection_us < 1000000) return true;
        url = s_active_play_url;
    }
    // Calls and alarms have their own speaker lifecycle. Wait for them to
    // release it, but suppress an automatic music resume in the meantime.
    if (watch_audio::high_priority() ||
            watch_alarm::AlarmManager::get_instance().is_ringing()) return true;

    bool done = !AudioPlaybackHelper::is_running();
    if (!done) {
        auto status = AudioPlaybackHelper::call_function_sync<boost::json::object>(
            AudioPlaybackHelper::FunctionId::GetPlaybackStatus);
        if (status && status->contains("url") && status->at("url").is_string() &&
                status->contains("state") && status->at("state").is_string()) {
            // A file preview, alarm or memo can take over the shared player
            // without changing the music catalog. Never stop that new owner.
            done = std::string_view(status->at("url").as_string()) != url ||
                   status->at("state").as_string() == "Idle" ||
                   stop_watch_session(epoch, &url);
        }
    }
    std::function<bool(const std::string &)> sync;
    {
        std::lock_guard lock(s_mu);
        if (s_sleep.armed()) return true;
        if (s_sleep.pending(epoch) && epoch == s_session_epoch && url == s_active_play_url) {
            if (!done && ++s_sleep_retries < 3) return true;
            if (!done) ESP_LOGW(TAG, "Timed music stop failed");
            // Natural EOF may already have occurred while the service status
            // was in flight. Keep suppressing that epoch's delayed Idle event.
            else s_stopping_epoch = epoch;
            if (s_active_watch_track.source == MusicSource::Netease) sync = s_netease_ctrl;
        }
        s_sleep.set(0, 0);
        s_sleep_worker_running = false;
    }
    if (sync) sync("sync");
    return false;
}

bool MusicSession::has_online_api_key() const
{
    return watch_config::has_music_api_key();
}

void MusicSession::remember_track_locked(const TrackItem &item)
{
    if (item.track_id.empty()) return;
    // The signed stream address is short-lived. Keep only the active one,
    // not a second copy of every resolved URL in the 96-entry catalog.
    if (item.source == MusicSource::Netease && is_http_url(item.url)) return;
    for (auto &existing : s_catalog) {
        if (existing.track_id == item.track_id) {
            existing = item;
            return;
        }
    }
    if (s_catalog.size() >= kMaxCatalogEntries) {
        s_catalog.erase(s_catalog.begin());
    }
    s_catalog.push_back(item);
}

bool MusicSession::is_indexed_sd_track(const std::string &path)
{
    constexpr std::string_view root = "/sdcard";
    constexpr std::string_view music = "/sdcard/music";
    constexpr std::string_view netease = "/sdcard/music/netease";
    const auto slash = path.rfind('/');
    const bool in_library = (slash == root.size() && strncasecmp(path.c_str(), root.data(), slash) == 0) ||
                            (slash == music.size() && strncasecmp(path.c_str(), music.data(), slash) == 0) ||
                            (slash == netease.size() && strncasecmp(path.c_str(), netease.data(), slash) == 0);
    return in_library && path[slash + 1] != '.' && has_audio_ext(path.c_str() + slash + 1);
}

static void collect_tracks_in_dir(std::vector<TrackItem> &tracks, size_t max_sd,
                                  const std::string &dir_path, const char *url_prefix, const char *src_label)
{
    if (tracks.size() >= max_sd) return;
    const size_t remaining = max_sd - tracks.size();
    DIR *dir = opendir(dir_path.c_str());
    if (!dir) return;
    std::vector<std::string> names;
    std::vector<std::string> pending_recovery;
    const auto consider = [&](std::string_view name) {
        if (names.size() < remaining) {
            names.emplace_back(name);
            std::push_heap(names.begin(), names.end());
        } else if (name < names.front()) {
            std::pop_heap(names.begin(), names.end());
            names.back() = name;
            std::push_heap(names.begin(), names.end());
        }
    };
    while (const auto *ent = readdir(dir)) {
        const std::string_view filename(ent->d_name);
        if (dir_path == "/sdcard/music/netease" && !filename.starts_with('.') && filename.ends_with(".mp3.quality.bak")) {
            pending_recovery.emplace_back(filename.substr(0, filename.size() - sizeof(".quality.bak") + 1));
        }
        if (ent->d_name[0] == '.' || !has_audio_ext(ent->d_name)) continue;
        consider(filename);
    }
    closedir(dir);
    for (const auto &name : pending_recovery) {
        const auto path = dir_path + "/" + name;
        netease_cache::recover_download(path);
        struct stat st{};
        if (stat(path.c_str(), &st) == 0 && std::find(names.begin(), names.end(), name) == names.end()) consider(name);
    }
    std::sort_heap(names.begin(), names.end());
    for (const auto &name : names) {
        TrackItem item;
        item.url = std::string(url_prefix) + name;
        item.local_url = item.url;
        item.track_id = make_track_id("sd", item.url);
        std::string fn_title, fn_artist, id3_title, id3_artist;
        split_title_artist_filename(strip_legacy_hash_suffix(strip_audio_ext(name)), fn_title, fn_artist);
        parse_mp3_tags(dir_path + "/" + name, id3_title, id3_artist);
        item.title = !id3_title.empty() ? id3_title : fn_title;
        if (item.title.empty()) item.title = strip_audio_ext(name);
        item.artist = !id3_artist.empty() ? id3_artist : fn_artist;
        item.source_label = src_label;
        item.source = MusicSource::Local;
        item.downloaded = true;
        tracks.push_back(std::move(item));
    }
}

std::vector<TrackItem> MusicSession::scan_netease_local_tracks(size_t max_sd)
{
    std::vector<TrackItem> tracks;
    storage::mount();
    storage::SdAccess sd;
    if (sd) {
        collect_tracks_in_dir(tracks, max_sd, "/sdcard/music/netease", "file://sdcard/music/netease/", "网易云音乐");
    }
    if (!tracks.empty()) {
        std::lock_guard<std::mutex> lock(s_mu);
        for (const auto &t : tracks) {
            remember_track_locked(t);
        }
    }
    return tracks;
}

std::vector<TrackItem> MusicSession::scan_local_tracks(size_t max_sd)
{
    std::vector<TrackItem> tracks;
    storage::mount();
    storage::SdAccess sd;
    if (sd) {
        collect_tracks_in_dir(tracks, max_sd, "/sdcard/music", "file://sdcard/music/", "SD卡音乐");
        collect_tracks_in_dir(tracks, max_sd, "/sdcard/music/netease", "file://sdcard/music/netease/", "网易云音乐");
        collect_tracks_in_dir(tracks, max_sd, "/sdcard", "file://sdcard/", "SD卡音乐");
    }

    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_local_tracks = tracks;
        for (const auto &t : s_local_tracks) {
            remember_track_locked(t);
        }
    }
    return tracks;
}

std::vector<TrackItem> MusicSession::cached_local_tracks() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_local_tracks;
}

std::optional<TrackItem> MusicSession::find_track_by_id(const std::string &track_id) const
{
    if (track_id.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_active_watch_track.source == MusicSource::Netease && s_active_watch_track.track_id == track_id)
        return s_active_watch_track;
    for (const auto &t : s_catalog) {
        if (t.track_id == track_id) return t;
    }
    for (const auto &t : s_local_tracks) {
        if (t.track_id == track_id) return t;
    }
    return std::nullopt;
}

std::optional<TrackItem> MusicSession::find_track_by_url(const std::string &url) const
{
    if (url.empty()) return std::nullopt;
    std::lock_guard<std::mutex> lock(s_mu);
    if (!s_active_watch_track.track_id.empty() &&
            (s_active_watch_track.url == url || s_active_watch_track.local_url == url || s_active_play_url == url)) {
        return s_active_watch_track;
    }
    for (const auto &t : s_catalog) {
        if (t.url == url || t.local_url == url) return t;
    }
    for (const auto &t : s_local_tracks) {
        if (t.url == url || t.local_url == url) return t;
    }
    return std::nullopt;
}

std::string music_title_key(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == ' ' || c == '\t' || c == '-' || c == '_' || c == '.' || c == ',' || c == ':' ||
            c == '\'' || c == '"' || c == '(' || c == ')' || c == '[' || c == ']') {
            ++i;
            continue;
        }
        /* Strip common Chinese punctuation/filler delimiters: 《 》 、 ， 。 ： 的 */
        if (i + 3 <= s.size()) {
            const std::string_view sv(s.data() + i, 3);
            const auto ascii_digit = [](unsigned char d) { return d >= '0' && d <= '9'; };
            const bool spoken_time_separator = (sv == "点" || sv == "點") && !out.empty() &&
                ascii_digit(out.back()) && i + 3 < s.size() && ascii_digit(s[i + 3]);
            const bool spoken_minute_suffix = (sv == "分") && !out.empty() && ascii_digit(out.back()) &&
                (i + 3 == s.size() || (i + 4 < s.size() && (s[i + 3] == 'A' || s[i + 3] == 'a' ||
                 s[i + 3] == 'P' || s[i + 3] == 'p') && (s[i + 4] == 'M' || s[i + 4] == 'm')));
            if (sv == "《" || sv == "》" || sv == "、" || sv == "，" ||
                sv == "。" || sv == "：" || sv == "—" || sv == "的" || sv == "　" ||
                spoken_time_separator || spoken_minute_suffix) {
                i += 3;
                continue;
            }
        }
        out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c));
        ++i;
    }
    return out;
}

SearchResponse MusicSession::search_sync(const std::string &raw_query, const std::string &raw_source)
{
    SearchResponse resp{};
    resp.request_id = ++s_request_seq;

    const std::string query = trim_copy(raw_query);
    if (query.empty() || query.size() > 64) {
        resp.error = query.empty() ? "关键词不能为空" : "关键词过长";
        return resp;
    }

    const std::string source = to_lower_ascii(trim_copy(raw_source));
    if (!source.empty() && source != "auto" && source != "local" && source != "online") {
        resp.error = "无效音源，仅支持 local / online / auto";
        return resp;
    }
    const bool want_local = (source.empty() || source == "auto" || source == "local");
    const bool want_online = (source.empty() || source == "auto" || source == "online");

    if (want_local) {
        auto locals = scan_local_tracks();
        const std::string qlow = to_lower_ascii(query);
        const std::string qcomp = music_title_key(query);
        const auto query_chars = std::count_if(qcomp.begin(), qcomp.end(),
            [](unsigned char byte) { return (byte & 0xc0) != 0x80; });
        const bool has_chinese = std::any_of(qcomp.begin(), qcomp.end(),
            [](unsigned char byte) { return byte >= 0x80; });
        std::vector<TrackItem> exact;
        std::vector<TrackItem> strong_partial;
        std::vector<TrackItem> partial;
        for (const auto &t : locals) {
            const std::string tlow = to_lower_ascii(t.title);
            const std::string alow = to_lower_ascii(t.artist);
            const std::string ulow = to_lower_ascii(t.url);
            const std::string tcomp = music_title_key(t.title);
            const std::string comb_comp = t.artist.empty() ? tcomp : music_title_key(t.title + t.artist);
            const std::string comb_rev = t.artist.empty() ? tcomp : music_title_key(t.artist + t.title);
            if (tlow == qlow || (!qcomp.empty() && (tcomp == qcomp || comb_comp == qcomp || comb_rev == qcomp))) {
                exact.push_back(t);
            } else if (query_chars >= (has_chinese ? 3 : 4) && qcomp.size() * 2 >= tcomp.size() &&
                        tcomp.find(qcomp) != std::string::npos) {
                strong_partial.push_back(t);
            } else if (tlow.find(qlow) != std::string::npos || (!alow.empty() && alow.find(qlow) != std::string::npos) ||
                       ulow.find(qlow) != std::string::npos ||
                       (!qcomp.empty() && !tcomp.empty() &&
                        (comb_comp.find(qcomp) != std::string::npos || comb_rev.find(qcomp) != std::string::npos ||
                         (tcomp.size() >= 4 && qcomp.find(tcomp) != std::string::npos)))) {
                partial.push_back(t);
            }
        }
        resp.unique_local_match = exact.size() == 1 ||
                                  (exact.empty() && strong_partial.size() == 1 && partial.empty());
        for (auto *matches : {&exact, &strong_partial, &partial}) {
            for (auto &t : *matches) {
                if (resp.candidates.size() == 10) break;
                resp.candidates.push_back(std::move(t));
            }
        }
        if (source == "local") {
            resp.ok = !resp.candidates.empty();
            if (!resp.ok) resp.error = storage::sd_ready() ? "SD卡中未找到匹配歌曲" : storage::sd_unavailable_message();
            return resp;
        }
        if (!resp.candidates.empty() && source != "online") {
            resp.ok = true;
            return resp;
        }
    }

    if (want_online) {
        const auto wcfg = watch_config::get();
        const std::string api_key = watch_config::effective_music_api_key();
        if (api_key.empty()) {
            resp.error = "请在 VoCat 控制台的设备设置中配置在线音乐密钥。本地音乐可继续使用。";
            return resp;
        }
        const std::string sep = (wcfg.music_api_url.find('?') == std::string::npos) ? "?" : "&";
        const std::string url = wcfg.music_api_url + sep + "plat=" + url_encode(wcfg.music_platform) +
                                "&type=json&apiKey=" + url_encode(api_key) + "&name=" + url_encode(query);
        resp.error = "搜索失败";
        const int64_t search_t0 = esp_timer_get_time();

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt > 0) {
                vTaskDelay(pdMS_TO_TICKS(350));
            }
            std::string body;
            esp_http_client_config_t cfg = {};
            cfg.url = url.c_str();
            cfg.timeout_ms = 7500;
            cfg.crt_bundle_attach = esp_crt_bundle_attach;
            cfg.buffer_size = 4096;
            cfg.buffer_size_tx = 1024;
            cfg.user_agent = "Mozilla/5.0 (Linux; Android 13) VoCat/4.2";
            cfg.max_redirection_count = 2;

            esp_http_client_handle_t client = esp_http_client_init(&cfg);
            if (client == nullptr) {
                resp.error = "网络初始化失败";
                break;
            }
            esp_http_client_set_header(client, "Accept", "application/json,*/*");

            esp_err_t open_err = ESP_FAIL;
            int64_t hdr_len = -1;
            int status = 0;
            for (int redir = 0; redir < 3; ++redir) {
                open_err = esp_http_client_open(client, 0);
                if (open_err != ESP_OK) break;
                hdr_len = esp_http_client_fetch_headers(client);
                if (hdr_len < 0) break;
                status = esp_http_client_get_status_code(client);
                if ((status == 301 || status == 302 || status == 307 || status == 308) &&
                    esp_http_client_set_redirection(client) == ESP_OK) {
                    esp_http_client_close(client);
                    continue;
                }
                break;
            }

            bool retryable = false;
            if (open_err != ESP_OK || hdr_len < 0) {
                ESP_LOGW(TAG, "Online search request failed (attempt %d): err=%s hdr=%lld",
                         attempt + 1, esp_err_to_name(open_err), static_cast<long long>(hdr_len));
                resp.error = "网络连接超时";
                retryable = true;
            } else if (status == 200) {
                cJSON *root = read_http_body_bounded(client, body, kMaxOnlineResponseBytes)
                              ? cJSON_ParseWithOpts(body.c_str(), nullptr, true)
                              : nullptr;
                if (root != nullptr) {
                    resp.error = "未找到歌曲";
                    cJSON *jc = cJSON_GetObjectItemCaseSensitive(root, "code");
                    cJSON *ju = cJSON_GetObjectItemCaseSensitive(root, "music_url");
                    cJSON *jn = cJSON_GetObjectItemCaseSensitive(root, "name");
                    cJSON *ja = cJSON_GetObjectItemCaseSensitive(root, "artist");
                    cJSON *jb = cJSON_GetObjectItemCaseSensitive(root, "album");
                    cJSON *jm = cJSON_GetObjectItemCaseSensitive(root, "msg");
                    if (cJSON_IsNumber(jc) && jc->valueint == 1 &&
                            cJSON_IsString(ju) && ju->valuestring[0]) {
                        TrackItem item;
                        item.url = ju->valuestring;
                        item.title = (cJSON_IsString(jn) && jn->valuestring[0]) ? jn->valuestring : query;
                        item.artist = (cJSON_IsString(ja) && ja->valuestring[0]) ? ja->valuestring : "在线曲库";
                        item.album = (cJSON_IsString(jb) && jb->valuestring[0]) ? jb->valuestring : "";
                        item.source_label = "在线曲库";
                        item.source = MusicSource::Online;
                        item.track_id = make_track_id("online", item.url);
                        item.local_url = MusicDownloader::get_instance().find_downloaded_url(item.title, item.url, item.artist);
                        item.downloaded = !item.local_url.empty();

                        {
                            std::lock_guard<std::mutex> lock(s_mu);
                            remember_track_locked(item);
                            s_last_online_track = item;
                        }
                        resp.candidates.push_back(std::move(item));
                        resp.ok = true;
                        resp.error.clear();
                    } else if (cJSON_IsString(jm) && jm->valuestring[0]) {
                        ESP_LOGW(TAG, "Online search API returned code=%d msg=%s",
                                 cJSON_IsNumber(jc) ? jc->valueint : -1, jm->valuestring);
                        resp.error = jm->valuestring;
                    }
                    cJSON_Delete(root);
                } else {
                    ESP_LOGW(TAG, "Online search invalid JSON body (len=%u)", static_cast<unsigned>(body.size()));
                    resp.error = "曲库返回异常";
                    retryable = true;
                }
            } else {
                ESP_LOGW(TAG, "Online search HTTP status=%d (attempt %d)", status, attempt + 1);
                if (status >= 500) {
                    char ebuf[32];
                    std::snprintf(ebuf, sizeof(ebuf), "曲库接口异常(%d)", status);
                    resp.error = ebuf;
                    retryable = true;
                } else if (status == 401 || status == 403) {
                    resp.error = "曲库密钥无效或受限";
                } else if (status == 429) {
                    resp.error = "搜索过于频繁，请稍候";
                } else {
                    char ebuf[32];
                    std::snprintf(ebuf, sizeof(ebuf), "曲库请求失败(%d)", status);
                    resp.error = ebuf;
                }
            }

            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            if (resp.ok || !retryable || (esp_timer_get_time() - search_t0) >= 4500000LL) break;
        }
    }

    return resp;
}

PlayCommandResult MusicSession::play_track_id(const std::string &track_id, bool open_ui, std::vector<std::string> local_queue)
{
    return play_track_impl(track_id, open_ui, std::move(local_queue), 0);
}

PlayCommandResult MusicSession::play_track_impl(const std::string &track_id, bool open_ui,
                                               std::vector<std::string> local_queue, uint32_t keep_queue_epoch)
{
    PlayCommandResult out{};
    if (!AudioPlaybackHelper::is_running()) {
        out.status = "error";
        out.error = "音频播放服务未启动";
        out.snapshot = snapshot(false);
        return out;
    }

    log_track_memory("select");
    auto found = find_track_by_id(track_id);
    if (!found.has_value()) {
        /* Refresh local catalog once in case SD was mounted/updated recently. */
        (void)scan_local_tracks();
        found = find_track_by_id(track_id);
    }
    if (!found.has_value()) {
        out.status = "error";
        out.error = track_id.starts_with("sd:") && !storage::sd_ready()
                  ? storage::sd_unavailable_message() : "未找到对应的曲目编号";
        out.snapshot = snapshot(false);
        return out;
    }

    TrackItem &item = *found;
    if (item.source == MusicSource::Online) {
        item.local_url = MusicDownloader::get_instance().find_downloaded_url(item.title, item.url, item.artist);
        item.downloaded = !item.local_url.empty();
    }

    std::string play_url = !item.local_url.empty() ? item.local_url : item.url;
    if (item.source != MusicSource::Online && play_url.starts_with("file://sdcard/") && !storage::sd_ready()) {
        out.status = "error";
        out.error = storage::sd_unavailable_message();
        out.snapshot = snapshot(false);
        return out;
    }
    if (play_url.empty()) {
        out.status = "error";
        out.error = "曲目播放地址无效";
        out.snapshot = snapshot(false);
        return out;
    }

    if (keep_queue_epoch) {
        std::lock_guard lock(s_mu);
        if (keep_queue_epoch != s_session_epoch || sleep_stop_pending_locked()) {
            out.status = "error";
            out.error = "播放状态已变化";
            return out;
        }
    }
    clear_proxy_fallback();
    bool proxied = false;
    if (item.source == MusicSource::Online && item.local_url.empty()) {
        play_url = resolve_online_stream_url(item.url, &proxied);
        if (proxied) {
            arm_proxy_fallback(play_url, item.url);
        }
    }

    if (!watch_audio::can_start_music()) {
        out.status = "error";
        out.error = "音频正在使用";
        return out;
    }
    /* Single active speaker owner: pause BT speaker before taking over the shared DAC. */
    if (BtSpeakerHelper::is_available()) {
        bool need_pause_bt = false;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            need_pause_bt = s_bt_connected && s_bt_playing;
        }
        if (need_pause_bt) {
            (void)BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
        }
    }

    const bool uses_network = is_http_url(play_url);
    MusicDownloader::get_instance().set_stream_boost(uses_network);
    ai_agents_invalidate_music_resume();

    AudioHelper::PlayUrlConfig cfg{};
    cfg.interrupt = true;
    bool submitted = false;
    if (proxied) {
        submitted = AudioPlaybackHelper::call_function_async(
            AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object(),
            [proxy_u = play_url](service::FunctionResult &&result) {
                if (!result.success) {
                    (void)maybe_trigger_proxy_fallback(proxy_u, "Idle", 0, false, true);
                }
            });
        if (!submitted) {
            clear_proxy_fallback();
            play_url = item.url;
            proxied = false;
            submitted = AudioPlaybackHelper::call_function_async(
                AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
        }
    } else {
        submitted = AudioPlaybackHelper::call_function_async(
            AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
    }
    if (!submitted) {
        if (uses_network) {
            MusicDownloader::get_instance().set_stream_boost(false);
        }
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_last_error = "播放命令提交失败";
        }
        out.status = "error";
        out.error = "播放命令提交失败";
        out.snapshot = snapshot(false);
        return out;
    }

    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_active_watch_track = item;
        if (!keep_queue_epoch || keep_queue_epoch != s_session_epoch) s_local_play_queue = std::move(local_queue);
        if (item.source == MusicSource::Online) {
            s_last_online_track = item;
        }
        s_active_play_url = play_url;
        s_watch_selection_us = esp_timer_get_time();
        s_watch_state = uses_network ? "Starting" : "Playing";
        s_watch_elapsed_ms = 0;
        s_watch_duration_ms = 0;
        ++s_session_epoch;
        s_last_error.clear();
        remember_track_locked(item);
    }

    ai_agents_set_local_music_status(true, false, item.title, play_url);
    if (item.source == MusicSource::Local) {
        persist_last_local_track(item.url);
    }

    if (open_ui) {
        std::string active_app, err;
        (void)Display::get_instance().open_app("music", active_app, err, true);
    }

    out.ok = true;
    out.status = "playing";
    ESP_LOGI(TAG, "Playing track [%s] \"%s\" (%s)", item.track_id.c_str(), item.title.c_str(),
             uses_network ? "http-buffered" : "local");
    log_track_memory("queued");
    out.track = std::move(item);
    out.snapshot = snapshot(false);
    return out;
}

PlayCommandResult MusicSession::play_query(const std::string &query, const std::string &source, bool open_ui)
{
    auto sr = search_sync(query, source);
    PlayCommandResult out{};
    if (!sr.ok || sr.candidates.empty()) {
        out.status = "error";
        out.error = sr.error.empty() ? "未找到歌曲" : sr.error;
        out.snapshot = snapshot(false);
        return out;
    }

    if (sr.unique_local_match ||
            (sr.candidates.size() == 1 && sr.candidates.front().source != MusicSource::Local)) {
        return play_track_id(sr.candidates.front().track_id, open_ui);
    }

    out.ok = true;
    out.status = "choose";
    out.candidates = std::move(sr.candidates);
    out.snapshot = snapshot(false);
    return out;
}

bool MusicSession::has_local_queue() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_active_watch_track.source == MusicSource::Local &&
           std::find(s_local_play_queue.begin(), s_local_play_queue.end(), s_active_watch_track.track_id) != s_local_play_queue.end();
}

PlayCommandResult MusicSession::resume_native()
{
    const auto current = snapshot(false);
    if (current.source == MusicSource::Local || current.source == MusicSource::Online) return control("play");
    return step_local_track(0, true);
}

PlayCommandResult MusicSession::step_local_track(int delta, bool from_saved)
{
    // Select by id under the lock. Copying all TrackItem strings here used to
    // keep a second library alive throughout the next decoder startup.
    std::string id;
    std::string current_url;
    uint32_t keep_queue_epoch = 0;
    bool scan = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        const auto current = std::find(s_local_play_queue.begin(), s_local_play_queue.end(), s_active_watch_track.track_id);
        if (!from_saved && current != s_local_play_queue.end()) {
            const int position = static_cast<int>(current - s_local_play_queue.begin());
            const int count = static_cast<int>(s_local_play_queue.size());
            id = s_local_play_queue[(position + delta + count) % count];
            keep_queue_epoch = s_session_epoch;
        } else {
            if (!from_saved) current_url = s_active_play_url;
            scan = s_local_tracks.empty();
        }
    }
    if (!keep_queue_epoch) {
        if (scan) (void)scan_local_tracks();
        if (current_url.empty()) current_url = watch_config::get().last_music_url;
        std::lock_guard lock(s_mu);
        const int count = static_cast<int>(s_local_tracks.size());
        if (count) {
            const auto current = std::find_if(s_local_tracks.begin(), s_local_tracks.end(),
                [&](const auto &track) { return track.url == current_url; });
            const int index = current == s_local_tracks.end() ? 0 : static_cast<int>(current - s_local_tracks.begin());
            id = s_local_tracks[(index + delta + count) % count].track_id;
        }
    }
    if (id.empty()) {
        PlayCommandResult error{};
        error.status = "error";
        error.error = storage::sd_ready() ? "本地歌单为空" : storage::sd_unavailable_message();
        error.snapshot = snapshot(false);
        return error;
    }
    return play_track_impl(id, false, {}, keep_queue_epoch);
}

bool MusicSession::stop_watch_session(uint32_t epoch, const std::string *timer_url)
{
    if (timer_url && (watch_audio::high_priority() ||
                  watch_alarm::AlarmManager::get_instance().is_ringing())) return false;
    // Idle may be published inside Stop. Mark intent first so an observer
    // cannot interpret it as the natural end of a song.
    {
        std::lock_guard lock(s_mu);
        if (epoch != s_session_epoch || (timer_url && (!s_sleep.pending(epoch) ||
                *timer_url != s_active_play_url || s_active_watch_track.track_id.empty()))) return false;
        s_stopping_epoch = epoch;
        if (!timer_url) ++s_manual_stop_generation;
        s_proxy_fb_active = false;
        s_proxy_fb_proxy_url.clear();
        s_proxy_fb_direct_url.clear();
    }
    if (timer_url) ai_agents_invalidate_music_resume();
    auto stopped = AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Stop);
    {
        std::lock_guard lock(s_mu);
        if (!stopped || epoch != s_session_epoch) {
            if (s_stopping_epoch == epoch) s_stopping_epoch = 0;
            return false;
        }
        s_watch_state = "Idle";
        s_watch_elapsed_ms = 0;
        s_watch_selection_us = 0;
    }
    MusicDownloader::get_instance().set_stream_boost(false);
    ai_agents_set_local_music_status(false, false, "", "");
    return true;
}

PlayCommandResult MusicSession::control(const std::string &raw_action, uint32_t expected_epoch)
{
    PlayCommandResult out{};
    std::string action = to_lower_ascii(trim_copy(raw_action));
    if (action != "toggle" && action != "pause" && action != "resume" && action != "play" &&
            action != "stop" && action != "next" && action != "previous" && action != "prev" && action != "like") {
        out.status = "error";
        out.error = "不支持的控制动作，请使用 pause / resume / stop / next / previous";
        out.snapshot = snapshot(false);
        return out;
    }

    out.snapshot = snapshot(true);
    const auto &snap = out.snapshot;
    const bool was_netease = snap.source == MusicSource::Netease;
    if (action != "stop" && action != "pause" && action != "like" && !watch_audio::can_start_music()) {
        out.status = "error";
        out.error = "音频正在使用";
        return out;
    }
    if ((action == "resume" || action == "play" || action == "toggle") && snap.source != MusicSource::Bluetooth) {
        std::lock_guard lock(s_mu);
        if (sleep_stop_pending_locked()) {
            out.status = "stopped";
            return out;
        }
    }
    // A queued player tap belongs to the session shown at touch time. Never
    // turn a stale resume into a new selection after a stop or a source switch.
    if (expected_epoch && (snap.session_epoch != expected_epoch || snap.explicitly_stopped ||
            (action == "resume" && snap.state != PlayStatus::Paused) ||
            (action == "pause" && !snap.can_pause))) {
        out.status = "error";
        out.error = "播放状态已变化";
        return out;
    }
    if (action != "like") ai_agents_invalidate_music_resume();
    if (snap.source == MusicSource::Netease &&
            (action == "next" || action == "previous" || action == "prev" || action == "like")) {
        std::function<bool(const std::string &)> ctrl;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            ctrl = s_netease_ctrl;
        }
        if (ctrl && ctrl(action)) {
            out.ok = true;
            out.status = (action == "like") ? "liked" : "playing";
            out.snapshot = snapshot(false);
            return out;
        }
        out.status = "error";
        out.error = "网易云操作暂时不可用";
        return out;
    }
    if (action == "toggle") {
        action = snap.can_pause ? "pause" : "resume";
    }

    /* Route to Bluetooth speaker when BT is the active audio owner. */
    if (snap.source == MusicSource::Bluetooth && BtSpeakerHelper::is_available()) {
        auto command = BtSpeakerHelper::FunctionId::Pause;
        if (action == "resume" || action == "play") command = BtSpeakerHelper::FunctionId::Resume;
        if (action == "next") command = BtSpeakerHelper::FunctionId::Next;
        if (action == "prev" || action == "previous") command = BtSpeakerHelper::FunctionId::Previous;
        out.ok = BtSpeakerHelper::call_function_async(command);
        out.snapshot = snapshot(false);
        out.status = out.ok ? play_status_name(out.snapshot.state) : "error";
        if (!out.ok) out.error = "蓝牙播放命令提交失败";
        return out;
    }

    if (!AudioPlaybackHelper::is_running()) {
        out.status = "error";
        out.error = "音频播放服务未启动";
        return out;
    }

    if (action == "pause") {
        if (snap.state == PlayStatus::Playing || snap.state == PlayStatus::Buffering) {
            auto r = AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Pause);
            if (!r) {
                out.status = "error";
                out.error = "暂停失败";
            } else {
                note_watch_playback(snap.play_url, "Paused", snap.elapsed_ms, snap.duration_ms);
                ai_agents_set_local_music_status(false, true, snap.title, snap.play_url);
                out.ok = true;
                out.status = "paused";
            }
        } else {
            out.ok = true;
            out.status = "paused";
        }
    } else if (action == "resume" || action == "play") {
        if (snap.state == PlayStatus::Paused) {
            if (snap.play_url.starts_with("file://sdcard/") && !storage::sd_ready()) {
                out.status = "error";
                out.error = storage::sd_unavailable_message();
                return out;
            }
            auto r = AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Resume);
            if (!r) {
                out.status = "error";
                out.error = "继续播放失败";
            } else {
                note_watch_playback(snap.play_url, "Playing", snap.elapsed_ms, snap.duration_ms);
                ai_agents_set_local_music_status(true, false, snap.title, snap.play_url);
                out.ok = true;
                out.status = "playing";
            }
        } else if (snap.state == PlayStatus::Playing || snap.state == PlayStatus::Buffering) {
            out.ok = true;
            out.status = "playing";
        } else if (snap.source == MusicSource::Netease ||
                   (snap.source == MusicSource::None &&
                    watch_config::get().default_music_app == watch_config::MusicApp::Netease)) {
            std::function<bool(const std::string &)> ctrl;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                ctrl = s_netease_ctrl;
            }
            if (ctrl && ctrl("play")) {
                out.ok = true;
                out.status = "playing";
                out.snapshot = snapshot(false);
                return out;
            }
            return step_local_track(0);
        } else if (!snap.track_id.empty()) {
            return play_track_id(snap.track_id, false);
        } else {
            return step_local_track(0);
        }
    } else if (action == "stop") {
        if (!stop_watch_session(snap.session_epoch)) {
            out.status = "error";
            out.error = "停止播放失败";
            return out;
        }
        out.ok = true;
        out.status = "stopped";
    } else if (action == "next") {
        return step_local_track(+1);
    } else {
        return step_local_track(-1);
    }

    out.snapshot = snapshot(false);
    // The notification and voice controls can resume a track while the
    // NetEase page and its lyrics/queue timer are both asleep.
    if (out.ok && was_netease && out.snapshot.source == MusicSource::Netease &&
            (action == "pause" || action == "resume" || action == "play" || action == "stop")) {
        std::function<bool(const std::string &)> ctrl;
        {
            std::lock_guard<std::mutex> lock(s_mu);
            ctrl = s_netease_ctrl;
        }
        if (ctrl) ctrl("sync");
    }
    return out;
}

DownloadJobResult MusicSession::download_track(const std::string &track_id)
{
    std::lock_guard<std::mutex> request_lock(s_download_request_mu);
    DownloadJobResult out{};
    std::optional<TrackItem> target;
    if (!track_id.empty()) {
        target = find_track_by_id(track_id);
    } else {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_active_watch_track.source == MusicSource::Online && !s_active_watch_track.url.empty()) {
            target = s_active_watch_track;
        } else if (!s_last_online_track.url.empty()) {
            target = s_last_online_track;
        }
    }

    if (!target.has_value()) {
        out.status = "error";
        out.message = "没有可下载的在线歌曲";
        return out;
    }
    if (!storage::sd_ready() && (target->source == MusicSource::Online || target->url.starts_with("file://sdcard/"))) {
        out.status = "error";
        out.message = storage::sd_unavailable_message();
        return out;
    }
    if (target->source != MusicSource::Online || !is_http_url(target->url)) {
        out.ok = true;
        out.status = "already_exists";
        out.track_id = target->track_id;
        out.title = target->title;
        out.path = target->local_url.empty() ? target->url : target->local_url;
        out.percent = 100;
        out.message = "该歌曲已在本地";
        return out;
    }

    auto &dl = MusicDownloader::get_instance();
    const std::string existing = dl.find_downloaded_url(target->title, target->url, target->artist);
    if (!existing.empty()) {
        out.ok = true;
        out.status = "already_exists";
        out.track_id = target->track_id;
        out.title = target->title;
        out.path = existing;
        out.percent = 100;
        out.message = "歌曲已保存在SD卡";
        return out;
    }

    const auto next = dl.start_or_resume(target->title, target->url, target->artist);
    if (next.state == DownloadState::Idle) {
        out.status = "busy";
        out.message = next.message;
        return out;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_download_req_id == 0 || s_download_url != target->url) s_download_req_id = ++s_request_seq;
        out.request_id = s_download_req_id;
        s_download_track_id = target->track_id;
        s_download_title = target->title;
        s_download_url = target->url;
    }
    out.ok = next.state == DownloadState::Downloading || next.state == DownloadState::Done;
    out.track_id = target->track_id;
    out.title = target->title;
    out.percent = next.percent;
    out.speed_kbps = next.speed_kbps;
    out.path = next.final_path;
    if (next.state == DownloadState::Downloading) {
        out.status = "downloading";
        out.message = "已开始下载到SD卡";
    } else if (next.state == DownloadState::Done) {
        out.status = "done";
        out.message = "下载完成";
    } else if (next.state == DownloadState::Paused) {
        out.status = "paused";
        out.message = "下载已暂停";
    } else {
        out.status = "error";
        out.message = next.message.empty() ? "无法开始下载" : next.message;
    }
    return out;
}

DownloadJobResult MusicSession::job_status(uint32_t request_id)
{
    DownloadJobResult out{};
    const auto dl = MusicDownloader::get_instance().status();
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (request_id != 0 && (request_id != s_download_req_id || dl.url != s_download_url)) {
            out.ok = false;
            out.request_id = request_id;
            out.status = "error";
            out.message = "未找到对应的下载任务";
            return out;
        }
        out.request_id = s_download_req_id;
        out.track_id = s_download_track_id;
        out.title = !dl.song_name.empty() ? dl.song_name : s_download_title;
    }

    out.ok = (dl.state != DownloadState::Error);
    out.percent = dl.percent;
    out.speed_kbps = dl.speed_kbps;
    out.path = dl.final_path;
    out.message = dl.message;
    switch (dl.state) {
    case DownloadState::Downloading: out.status = "downloading"; break;
    case DownloadState::Paused: out.status = "paused"; break;
    case DownloadState::Done: out.status = "done"; break;
    case DownloadState::Error: out.status = "error"; break;
    default: out.status = "idle"; break;
    }
    return out;
}

MusicSnapshot MusicSession::snapshot(bool query_services_sync)
{
    if (query_services_sync) {
        if (AudioPlaybackHelper::is_running()) {
            auto st = AudioPlaybackHelper::call_function_sync<boost::json::object>(
                AudioPlaybackHelper::FunctionId::GetPlaybackStatus);
            if (st && st->contains("url") && st->contains("state") && st->contains("elapsed_ms")) {
                const std::string url(st->at("url").as_string());
                const std::string state(st->at("state").as_string());
                const uint32_t elapsed = static_cast<uint32_t>(std::max<int64_t>(0, st->at("elapsed_ms").as_int64()));
                note_watch_playback(url, state, elapsed, 0);
            }
        }
        if (BtSpeakerHelper::is_available()) {
            auto bt = BtSpeakerHelper::call_function_sync<boost::json::object>(
                BtSpeakerHelper::FunctionId::GetState);
            if (bt) {
                BtSpeakerHelper::State st{};
                if (BROOKESIA_DESCRIBE_FROM_JSON(*bt, st)) {
                    const bool playing = st.is_connected && st.is_music_active;
                    std::string peer;
                    if (st.connection.has_value()) {
                        peer = !st.connection->name.empty() ? st.connection->name : st.connection->address;
                    }
                    note_bt_state(st.is_connected, playing, peer, st.metadata.title, st.metadata.artist,
                                  st.metadata.album, st.metadata.duration_ms, st.metadata.position_ms);
                }
            }
        }
    }

    MusicSnapshot snap{};
    snap.volume = GeneralServices::get_instance().user_volume(60);
    snap.download = MusicDownloader::get_instance().status();

    std::lock_guard<std::mutex> lock(s_mu);
    snap.request_id = s_request_seq.load(std::memory_order_relaxed);
    snap.session_epoch = s_session_epoch;
    snap.explicitly_stopped = s_stopping_epoch == s_session_epoch || sleep_stop_pending_locked();
    snap.netease_source_unavailable = s_unavailable_epoch == s_session_epoch;
    snap.bt_connected = s_bt_connected;
    snap.bt_playing = s_bt_playing;
    snap.bt_peer = s_bt_peer;
    snap.last_error = s_last_error;

    const bool watch_active = (s_watch_state == "Playing" || s_watch_state == "Paused" || s_watch_state == "Starting");
    if (!watch_active && s_bt_connected && (s_bt_playing || s_active_watch_track.track_id.empty())) {
        snap.source = MusicSource::Bluetooth;
        snap.state = s_bt_playing ? PlayStatus::Playing : PlayStatus::Paused;
        snap.title = !s_bt_title.empty() ? s_bt_title : "蓝牙音乐";
        snap.artist = !s_bt_artist.empty() ? s_bt_artist : s_bt_peer;
        snap.album = s_bt_album;
        snap.elapsed_ms = s_bt_elapsed_ms;
        snap.duration_ms = s_bt_duration_ms;
        snap.can_pause = s_bt_playing;
        snap.can_resume = !s_bt_playing;
        snap.can_next = true;
        snap.can_prev = true;
        snap.can_download = false;
        if (s_bt_playing) {
            snap.visible_in_notifications = true;
            snap.paused_age_ms = 0;
        } else if (s_bt_paused_since_us > 0) {
            snap.paused_age_ms = std::max<int64_t>(0, (esp_timer_get_time() - s_bt_paused_since_us) / 1000LL);
            snap.visible_in_notifications = (snap.paused_age_ms <= 600000LL);
        }
        return snap;
    }

    if (!s_active_watch_track.track_id.empty() || watch_active) {
        snap.source = (!s_active_watch_track.track_id.empty())
            ? s_active_watch_track.source
            : (is_http_url(s_active_play_url) ? MusicSource::Online : MusicSource::Local);
        snap.track_id = s_active_watch_track.track_id;
        snap.title = s_active_watch_track.title;
        snap.artist = s_active_watch_track.artist;
        snap.album = s_active_watch_track.album;
        snap.url = s_active_watch_track.url;
        snap.play_url = s_active_play_url;
        snap.elapsed_ms = s_watch_elapsed_ms;
        snap.duration_ms = s_watch_duration_ms;

        const bool net_active = is_http_url(s_active_play_url) && watch_active;
        esp_asp_http_buffer_stats_t bstats{};
        if (net_active) esp_asp_http_buffer_get_stats(&bstats, s_active_play_url.c_str());
        if (net_active && bstats.active) {
            // The network producer may still be filling an explicitly paused
            // session. The next transport action must remain Resume.
            snap.buffering = s_watch_state != "Paused" && (bstats.buffering || s_watch_state == "Starting");
            snap.buffer_bytes = bstats.filled_bytes;
            snap.buffer_capacity = bstats.capacity_bytes;
            const uint32_t denom = snap.buffering ? bstats.target_bytes : bstats.capacity_bytes;
            snap.buffer_percent = denom > 0 ? static_cast<int>(std::min<uint64_t>(100, (static_cast<uint64_t>(bstats.filled_bytes) * 100ULL) / denom)) : 0;
            snap.buffer_speed_kbps = bstats.speed_kbps;
            snap.buffer_underruns = bstats.underrun_count;
        } else if (net_active && s_watch_state == "Starting") {
            snap.buffering = true;
        }

        if (s_watch_state == "Starting" || snap.buffering) {
            snap.state = PlayStatus::Buffering;
        } else if (s_watch_state == "Playing") {
            snap.state = PlayStatus::Playing;
        } else if (s_watch_state == "Paused") {
            snap.state = PlayStatus::Paused;
        } else if (!s_last_error.empty()) {
            snap.state = PlayStatus::Error;
        } else {
            snap.state = PlayStatus::Idle;
        }

        snap.can_pause = (snap.state == PlayStatus::Playing || snap.state == PlayStatus::Buffering);
        snap.can_resume = (snap.state == PlayStatus::Paused || snap.state == PlayStatus::Idle);
        snap.can_next = !s_local_tracks.empty() || (snap.source == MusicSource::Netease);
        snap.can_prev = !s_local_tracks.empty() || (snap.source == MusicSource::Netease);
        snap.can_download = (snap.source == MusicSource::Online && !snap.url.empty());
        if (snap.source == MusicSource::Netease) {
            snap.netease_song_id = s_netease_song_id;
            snap.netease_liked = s_netease_liked;
            snap.current_lyric = s_netease_lyric_line;
            snap.current_lyric_duration_ms = s_netease_lyric_duration_ms;
        }
        if (snap.state == PlayStatus::Playing || snap.state == PlayStatus::Buffering) {
            snap.visible_in_notifications = true;
            snap.paused_age_ms = 0;
        } else if (snap.state == PlayStatus::Paused && s_watch_paused_since_us > 0) {
            snap.paused_age_ms = std::max<int64_t>(0, (esp_timer_get_time() - s_watch_paused_since_us) / 1000LL);
            snap.visible_in_notifications = (snap.paused_age_ms <= 600000LL);
        }
    }

    return snap;
}

void MusicSession::note_watch_playback(const std::string &url, const std::string &state,
                                       uint32_t elapsed_ms, uint32_t duration_ms, bool play_rejected)
{
    esp_asp_http_buffer_stats_t buffer{};
    if (state == "Playing" && is_http_url(url)) esp_asp_http_buffer_get_stats(&buffer, url.c_str());
    if (maybe_trigger_proxy_fallback(url, state, elapsed_ms, buffer.active && buffer.underrun_count >= 2, play_rejected)) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_mu);
    if (pending_network_start_locked(state, play_rejected)) return;
    if (play_rejected && url != s_active_play_url) return;
    if (s_watch_selection_us != 0) {
        if (url != s_active_play_url && esp_timer_get_time() - s_watch_selection_us < 5000000) return;
        s_watch_selection_us = 0;
    }
    if (!url.empty()) {
        if (s_active_play_url != url) {
            s_watch_duration_ms = 0;
            s_active_play_url = url;
            s_active_watch_track = {};
            for (const auto &t : s_catalog) {
                if (t.url == url || t.local_url == url) {
                    s_active_watch_track = t;
                    break;
                }
            }
        }
    }
    if (state == "Playing" && s_watch_state != "Playing") log_track_memory("started");
    const bool was_playing = (s_watch_state == "Playing" || s_watch_state == "Starting");
    const bool now_playing = (state == "Playing" || state == "Starting");
    if (now_playing && !was_playing) {
        ++s_session_epoch;
    }
    if (state == "Paused") {
        if (s_watch_state != "Paused" || s_watch_paused_since_us == 0) {
            s_watch_paused_since_us = esp_timer_get_time();
        }
    } else if (state == "Playing" || state == "Starting" || state == "Idle") {
        s_watch_paused_since_us = 0;
    }
    s_watch_state = state;
    s_watch_elapsed_ms = elapsed_ms;
    if (duration_ms > 0) {
        s_watch_duration_ms = duration_ms;
    }
}

void MusicSession::note_watch_track_selected(const TrackItem &item, const std::string &play_url)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_active_play_url != play_url) s_watch_duration_ms = 0;
        s_active_watch_track = item;
        s_local_play_queue.clear();
        if (item.source == MusicSource::Online) {
            s_last_online_track = item;
        }
        s_active_play_url = play_url;
        s_watch_state = "Starting";
        s_watch_elapsed_ms = 0;
        s_watch_selection_us = esp_timer_get_time();
        s_watch_paused_since_us = 0;
        ++s_session_epoch;
        s_last_error.clear();
        if (item.source != MusicSource::Netease) {
            s_netease_song_id = 0;
            s_netease_liked = false;
            s_netease_lyric_line.clear();
            s_netease_lyric_duration_ms = 0;
        }
        remember_track_locked(item);
    }
    if (item.source == MusicSource::Local) {
        persist_last_local_track(item.url);
    }
}

void MusicSession::note_netease_meta(int64_t song_id, bool liked, const std::string &lyric_line,
                                     uint32_t lyric_duration_ms)
{
    bool lyric_changed = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        lyric_changed = s_active_watch_track.source == MusicSource::Netease && s_netease_lyric_line != lyric_line;
        s_netease_song_id = song_id;
        s_netease_liked = liked;
        s_netease_lyric_line = lyric_line;
        s_netease_lyric_duration_ms = lyric_duration_ms;
    }
    if (lyric_changed) {
        const auto cur = Display::get_instance().current_screen_name();
        if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
            ai_agents_refresh_bt_emote_banner();
        } else if (cur == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications)) {
            Display::get_instance().notify_notifications_lyric();
        }
    }
}

void MusicSession::set_netease_controller(std::function<bool(const std::string &action)> fn)
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_netease_ctrl = std::move(fn);
}

void MusicSession::note_bt_state(bool connected, bool playing, const std::string &peer,
                                 const std::string &title, const std::string &artist,
                                 const std::string &album, uint32_t duration_ms, uint32_t elapsed_ms)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (!connected) {
        s_bt_paused_since_us = 0;
    } else if (playing) {
        if (!s_bt_playing) ++s_session_epoch;
        s_bt_paused_since_us = 0;
    } else if (s_bt_playing) {
        /* Just transitioned from BT Playing -> Paused: start 10-minute notification persistence window */
        s_bt_paused_since_us = esp_timer_get_time();
    }
    s_bt_connected = connected;
    s_bt_playing = playing;
    s_bt_peer = peer;
    s_bt_title = title;
    s_bt_artist = artist;
    s_bt_album = album;
    s_bt_duration_ms = duration_ms;
    s_bt_elapsed_ms = elapsed_ms;
}

void MusicSession::note_user_action()
{
    ai_agents_invalidate_music_resume();
}

std::string MusicSession::resolve_online_stream_url(const std::string &upstream_url, bool *out_proxied) const
{
    if (out_proxied) *out_proxied = false;
    std::string proxied = watch_cloud::build_music_proxy_url(upstream_url);
    if (!proxied.empty()) {
        if (out_proxied) *out_proxied = true;
        return proxied;
    }
    return upstream_url;
}

void MusicSession::arm_proxy_fallback(const std::string &proxy_url, const std::string &direct_url)
{
    ensure_proxy_state_listener();
    std::lock_guard<std::mutex> lock(s_mu);
    s_proxy_fb_active = !proxy_url.empty() && !direct_url.empty() && (proxy_url != direct_url);
    s_proxy_fb_proxy_url = s_proxy_fb_active ? proxy_url : std::string{};
    s_proxy_fb_direct_url = s_proxy_fb_active ? direct_url : std::string{};
    s_proxy_fb_started_us = esp_timer_get_time();
}

void MusicSession::clear_proxy_fallback()
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_proxy_fb_active = false;
    s_proxy_fb_proxy_url.clear();
    s_proxy_fb_direct_url.clear();
}

}  // namespace media
