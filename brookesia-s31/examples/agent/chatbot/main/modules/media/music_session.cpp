/*
 * Unified device-side music session shared by ScreenMusic UI, XiaoZhi MCP tools,
 * and background playback/download orchestration.
 */
#include "music_session.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <string_view>
#include <strings.h>
#include <unordered_map>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "brookesia/service_helper.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/general_services.hpp"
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

__attribute__((weak)) void esp_asp_http_buffer_get_stats(esp_asp_http_buffer_stats_t *out)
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
constexpr size_t kMaxCatalogEntries = 96;
constexpr size_t kMaxOnlineResponseBytes = 8192;

std::mutex s_mu;
std::atomic<uint32_t> s_request_seq{0};

std::vector<TrackItem> s_local_tracks;
std::vector<TrackItem> s_catalog;
TrackItem s_active_watch_track{};
TrackItem s_last_online_track{};
std::string s_active_play_url;
std::string s_watch_state = "Idle";
uint32_t s_watch_elapsed_ms = 0;
uint32_t s_watch_duration_ms = 0;
int64_t s_watch_paused_since_us = 0;
std::string s_last_error;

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
std::string s_download_title;
std::string s_download_url;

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
            return esp_http_client_is_complete_data_received(client);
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

}  // namespace

const char *music_source_name(MusicSource src)
{
    switch (src) {
    case MusicSource::Local: return "local";
    case MusicSource::Online: return "online";
    case MusicSource::Bluetooth: return "bluetooth";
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

bool MusicSession::has_online_api_key() const
{
    return watch_config::has_music_api_key();
}

void MusicSession::remember_track_locked(const TrackItem &item)
{
    if (item.track_id.empty()) return;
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

std::vector<TrackItem> MusicSession::scan_local_tracks(size_t max_sd)
{
    std::vector<TrackItem> tracks;
    if (storage::mount()) {
        auto scan_dir = [&](const std::string &dir_path, const char *url_prefix, const char *src_label) {
            if (tracks.size() >= max_sd) return;
            const size_t remaining = max_sd - tracks.size();
            DIR *dir = opendir(dir_path.c_str());
            if (!dir) return;
            std::vector<std::string> names;
            while (const auto *ent = readdir(dir)) {
                if (ent->d_name[0] == '.' || !has_audio_ext(ent->d_name)) continue;
                if (names.size() < remaining) {
                    names.emplace_back(ent->d_name);
                    std::push_heap(names.begin(), names.end());
                } else if (ent->d_name < names.front()) {
                    std::pop_heap(names.begin(), names.end());
                    names.back() = ent->d_name;
                    std::push_heap(names.begin(), names.end());
                }
            }
            closedir(dir);
            std::sort_heap(names.begin(), names.end());
            for (const auto &name : names) {
                TrackItem item;
                item.url = std::string(url_prefix) + name;
                item.local_url = item.url;
                item.track_id = make_track_id("sd", item.url);
                item.title = strip_audio_ext(name);
                item.artist = src_label;
                item.source_label = src_label;
                item.source = MusicSource::Local;
                item.downloaded = true;
                tracks.push_back(std::move(item));
            }
        };
        scan_dir("/sdcard/music", "file://sdcard/music/", "SD音乐");
        scan_dir("/sdcard", "file://sdcard/", "SD卡");
    }

    {
        TrackItem act;
        act.url = "file://littlefs/xiaozhi/activation.mp3";
        act.local_url = act.url;
        act.track_id = make_track_id("builtin", act.url);
        act.title = "提示音";
        act.artist = "内置";
        act.source_label = "内置";
        act.source = MusicSource::Local;
        act.downloaded = true;
        tracks.push_back(std::move(act));
    }
    for (int i = 0; i <= 9; ++i) {
        char title[24], url[48];
        snprintf(title, sizeof(title), "内置音效 %d", i);
        snprintf(url, sizeof(url), "file://littlefs/xiaozhi/%d.mp3", i);
        TrackItem bi;
        bi.url = url;
        bi.local_url = url;
        bi.track_id = make_track_id("builtin", bi.url);
        bi.title = title;
        bi.artist = "内置";
        bi.source_label = "内置";
        bi.source = MusicSource::Local;
        bi.downloaded = true;
        tracks.push_back(std::move(bi));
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
        std::vector<TrackItem> exact;
        std::vector<TrackItem> partial;
        for (const auto &t : locals) {
            const std::string tlow = to_lower_ascii(t.title);
            const std::string ulow = to_lower_ascii(t.url);
            if (tlow == qlow) {
                exact.push_back(t);
            } else if (tlow.find(qlow) != std::string::npos || ulow.find(qlow) != std::string::npos) {
                partial.push_back(t);
            }
        }
        for (auto &t : exact) {
            if (resp.candidates.size() < 10) resp.candidates.push_back(std::move(t));
        }
        for (auto &t : partial) {
            if (resp.candidates.size() < 10) resp.candidates.push_back(std::move(t));
        }
        if (source == "local") {
            resp.ok = !resp.candidates.empty();
            if (!resp.ok) resp.error = "SD卡中未找到匹配歌曲";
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
            resp.error = "未配置在线音乐";
            return resp;
        }
        const std::string sep = (wcfg.music_api_url.find('?') == std::string::npos) ? "?" : "&";
        const std::string url = wcfg.music_api_url + sep + "plat=" + url_encode(wcfg.music_platform) +
                                "&type=json&apiKey=" + url_encode(api_key) + "&name=" + url_encode(query);
        std::string body;
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.timeout_ms = 10000;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.buffer_size = 2048;
        cfg.buffer_size_tx = 1024;

        resp.error = "搜索失败";
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client != nullptr) {
            if (esp_http_client_open(client, 0) == ESP_OK) {
                esp_http_client_fetch_headers(client);
                if (esp_http_client_get_status_code(client) == 200) {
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
                            item.local_url = MusicDownloader::get_instance().find_downloaded_url(item.title, item.url);
                            item.downloaded = !item.local_url.empty();

                            {
                                std::lock_guard<std::mutex> lock(s_mu);
                                remember_track_locked(item);
                                s_last_online_track = item;
                            }
                            resp.candidates.push_back(std::move(item));
                            resp.ok = true;
                            resp.error.clear();
                        }
                        cJSON_Delete(root);
                    }
                }
                esp_http_client_close(client);
            }
            esp_http_client_cleanup(client);
        }
    }

    return resp;
}

PlayCommandResult MusicSession::play_track_id(const std::string &track_id, bool open_ui)
{
    PlayCommandResult out{};
    if (!AudioPlaybackHelper::is_running()) {
        out.status = "error";
        out.error = "音频播放服务未启动";
        out.snapshot = snapshot(false);
        return out;
    }

    auto found = find_track_by_id(track_id);
    if (!found.has_value()) {
        /* Refresh local catalog once in case SD was mounted/updated recently. */
        (void)scan_local_tracks();
        found = find_track_by_id(track_id);
    }
    if (!found.has_value()) {
        out.status = "error";
        out.error = "未找到对应的曲目编号";
        out.snapshot = snapshot(false);
        return out;
    }

    TrackItem item = *found;
    if (item.source == MusicSource::Online) {
        item.local_url = MusicDownloader::get_instance().find_downloaded_url(item.title, item.url);
        item.downloaded = !item.local_url.empty();
    }

    std::string play_url = !item.local_url.empty() ? item.local_url : item.url;
    if (play_url.empty()) {
        out.status = "error";
        out.error = "曲目播放地址无效";
        out.snapshot = snapshot(false);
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
    const bool submitted = AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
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
        if (item.source == MusicSource::Online) {
            s_last_online_track = item;
        }
        s_active_play_url = play_url;
        s_watch_state = uses_network ? "Starting" : "Playing";
        s_watch_elapsed_ms = 0;
        s_watch_duration_ms = 0;
        s_last_error.clear();
        remember_track_locked(item);
    }

    ai_agents_set_local_music_status(true, false, item.title, play_url);

    if (open_ui) {
        std::string active_app, err;
        (void)Display::get_instance().open_app("music", active_app, err, true);
    }

    out.ok = true;
    out.status = "playing";
    out.track = item;
    out.snapshot = snapshot(false);
    ESP_LOGI(TAG, "Playing track [%s] \"%s\" (%s)", item.track_id.c_str(), item.title.c_str(),
             uses_network ? "http-buffered" : "local");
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

    const std::string qlow = to_lower_ascii(trim_copy(query));
    if (sr.candidates.size() == 1 || to_lower_ascii(sr.candidates.front().title) == qlow) {
        return play_track_id(sr.candidates.front().track_id, open_ui);
    }

    out.ok = true;
    out.status = "choose";
    out.candidates = std::move(sr.candidates);
    out.snapshot = snapshot(false);
    return out;
}

PlayCommandResult MusicSession::step_local_track(int delta)
{
    PlayCommandResult out{};
    auto locals = cached_local_tracks();
    if (locals.empty()) {
        locals = scan_local_tracks();
    }
    if (locals.empty()) {
        out.status = "error";
        out.error = "本地歌单为空";
        out.snapshot = snapshot(false);
        return out;
    }

    std::string current_url;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        current_url = s_active_play_url;
    }
    int idx = 0;
    for (int i = 0; i < static_cast<int>(locals.size()); ++i) {
        if (locals[i].url == current_url) {
            idx = i;
            break;
        }
    }
    const int n = static_cast<int>(locals.size());
    idx = (idx + delta + n) % n;
    return play_track_id(locals[idx].track_id, false);
}

PlayCommandResult MusicSession::control(const std::string &raw_action)
{
    PlayCommandResult out{};
    const std::string action = to_lower_ascii(trim_copy(raw_action));
    if (action != "pause" && action != "resume" && action != "play" &&
            action != "stop" && action != "next" && action != "previous" && action != "prev") {
        out.status = "error";
        out.error = "不支持的控制动作，请使用 pause / resume / stop / next / previous";
        out.snapshot = snapshot(false);
        return out;
    }

    ai_agents_invalidate_music_resume();
    auto snap = snapshot(true);

    /* Route to Bluetooth speaker when BT is the active audio owner. */
    if (snap.source == MusicSource::Bluetooth && BtSpeakerHelper::is_available()) {
        if (action == "pause" || action == "stop") {
            (void)BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
            out.ok = true;
            out.status = "paused";
        } else if (action == "resume" || action == "play") {
            (void)BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Resume);
            out.ok = true;
            out.status = "playing";
        } else if (action == "next") {
            (void)BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Next);
            out.ok = true;
            out.status = "playing";
        } else {
            (void)BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Previous);
            out.ok = true;
            out.status = "playing";
        }
        out.snapshot = snapshot(false);
        return out;
    }

    if (!AudioPlaybackHelper::is_running()) {
        out.status = "error";
        out.error = "音频播放服务未启动";
        out.snapshot = snap;
        return out;
    }

    if (action == "pause") {
        if (snap.state == PlayStatus::Playing || snap.state == PlayStatus::Buffering) {
            auto r = AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Pause);
            if (!r) {
                out.status = "error";
                out.error = "暂停失败";
            } else {
                {
                    std::lock_guard<std::mutex> lock(s_mu);
                    s_watch_state = "Paused";
                }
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
            auto r = AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Resume);
            if (!r) {
                out.status = "error";
                out.error = "继续播放失败";
            } else {
                {
                    std::lock_guard<std::mutex> lock(s_mu);
                    s_watch_state = "Playing";
                }
                ai_agents_set_local_music_status(true, false, snap.title, snap.play_url);
                out.ok = true;
                out.status = "playing";
            }
        } else if (snap.state == PlayStatus::Playing || snap.state == PlayStatus::Buffering) {
            out.ok = true;
            out.status = "playing";
        } else if (!snap.track_id.empty()) {
            return play_track_id(snap.track_id, false);
        } else {
            return step_local_track(0);
        }
    } else if (action == "stop") {
        MusicDownloader::get_instance().set_stream_boost(false);
        (void)AudioPlaybackHelper::call_function_sync(AudioPlaybackHelper::FunctionId::Stop);
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_watch_state = "Idle";
            s_watch_elapsed_ms = 0;
        }
        ai_agents_set_local_music_status(false, false, "", "");
        out.ok = true;
        out.status = "stopped";
    } else if (action == "next") {
        return step_local_track(+1);
    } else {
        return step_local_track(-1);
    }

    out.snapshot = snapshot(false);
    return out;
}

DownloadJobResult MusicSession::download_track(const std::string &track_id)
{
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
    const std::string existing = dl.find_downloaded_url(target->title, target->url);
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

    const auto cur = dl.status();
    if (cur.state == DownloadState::Downloading && cur.url == target->url) {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_download_req_id == 0) s_download_req_id = ++s_request_seq;
        out.ok = true;
        out.request_id = s_download_req_id;
        out.status = "downloading";
        out.track_id = target->track_id;
        out.title = target->title;
        out.percent = cur.percent;
        out.speed_kbps = cur.speed_kbps;
        out.message = "正在下载中";
        return out;
    }

    dl.toggle_or_start(target->title, target->url);
    const uint32_t req = ++s_request_seq;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_download_req_id = req;
        s_download_track_id = target->track_id;
        s_download_title = target->title;
        s_download_url = target->url;
    }
    const auto next = dl.status();
    out.ok = (next.state != DownloadState::Error);
    out.request_id = req;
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
        if (request_id != 0 && s_download_req_id != 0 && request_id != s_download_req_id) {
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
                    const bool playing = st.is_connected &&
                        (st.is_music_active || st.playback_status == BtSpeakerHelper::PlaybackStatus::Playing);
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

    esp_asp_http_buffer_stats_t bstats{};
    esp_asp_http_buffer_get_stats(&bstats);

    MusicSnapshot snap{};
    snap.volume = GeneralServices::get_instance().user_volume(60);
    snap.download = MusicDownloader::get_instance().status();

    std::lock_guard<std::mutex> lock(s_mu);
    snap.request_id = s_request_seq.load(std::memory_order_relaxed);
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
        if (net_active && bstats.active) {
            snap.buffering = bstats.buffering || (s_watch_state == "Starting");
            snap.buffer_bytes = bstats.filled_bytes;
            snap.buffer_capacity = bstats.capacity_bytes;
            const uint32_t denom = bstats.buffering && bstats.target_bytes > 0 ? bstats.target_bytes : bstats.capacity_bytes;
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
        snap.can_next = !s_local_tracks.empty();
        snap.can_prev = !s_local_tracks.empty();
        snap.can_download = (snap.source == MusicSource::Online && !snap.url.empty());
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
                                       uint32_t elapsed_ms, uint32_t duration_ms)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (!url.empty()) {
        s_active_play_url = url;
        if (s_active_watch_track.url != url && s_active_watch_track.local_url != url) {
            for (const auto &t : s_catalog) {
                if (t.url == url || t.local_url == url) {
                    s_active_watch_track = t;
                    break;
                }
            }
        }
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
    std::lock_guard<std::mutex> lock(s_mu);
    s_active_watch_track = item;
    if (item.source == MusicSource::Online) {
        s_last_online_track = item;
    }
    s_active_play_url = play_url;
    s_watch_paused_since_us = 0;
    s_last_error.clear();
    remember_track_locked(item);
}

void MusicSession::note_bt_state(bool connected, bool playing, const std::string &peer,
                                 const std::string &title, const std::string &artist,
                                 const std::string &album, uint32_t duration_ms, uint32_t elapsed_ms)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (!connected) {
        s_bt_paused_since_us = 0;
    } else if (playing) {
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

}  // namespace media
