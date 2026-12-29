/*
 * Unified device-side music session shared by ScreenMusic UI, XiaoZhi MCP tools,
 * and background playback/download orchestration.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "modules/media/music_downloader.hpp"

namespace media {

enum class MusicSource : uint8_t {
    None = 0,
    Local,
    Online,
    Bluetooth,
    Netease,
};

enum class PlayStatus : uint8_t {
    Idle = 0,
    Buffering,
    Playing,
    Paused,
    Error,
};

struct TrackItem {
    std::string track_id;
    std::string title;
    std::string artist;
    std::string album;
    std::string source_label;
    MusicSource source = MusicSource::Local;
    std::string url;
    std::string local_url;
    bool downloaded = false;
};

struct SearchResponse {
    bool ok = false;
    uint32_t request_id = 0;
    std::string error;
    std::vector<TrackItem> candidates;
    bool unique_local_match = false;
};

struct MusicSnapshot {
    uint32_t request_id = 0;
    MusicSource source = MusicSource::None;
    PlayStatus state = PlayStatus::Idle;
    std::string track_id;
    std::string title;
    std::string artist;
    std::string album;
    std::string url;
    std::string play_url;
    uint32_t elapsed_ms = 0;
    uint32_t duration_ms = 0;
    bool buffering = false;
    uint32_t buffer_bytes = 0;
    uint32_t buffer_capacity = 0;
    int buffer_percent = 0;
    uint32_t buffer_speed_kbps = 0;
    uint32_t buffer_underruns = 0;
    int volume = 60;
    bool bt_connected = false;
    bool bt_playing = false;
    std::string bt_peer;
    bool can_pause = false;
    bool can_resume = false;
    bool can_next = false;
    bool can_prev = false;
    bool can_download = false;
    bool visible_in_notifications = false; /* True while playing/buffering, or paused <= 10 min */
    int64_t paused_age_ms = 0;
    uint32_t session_epoch = 0;
    bool explicitly_stopped = false;
    bool netease_source_unavailable = false;
    int64_t netease_song_id = 0;
    bool netease_liked = false;
    std::string current_lyric;
    uint32_t current_lyric_duration_ms = 0;
    std::string last_error;
    DownloadStatus download{};
};

struct PlayCommandResult {
    bool ok = false;
    std::string status; /* "playing", "paused", "stopped", "choose", "error" */
    std::string error;
    TrackItem track;
    std::vector<TrackItem> candidates;
    MusicSnapshot snapshot;
};

struct DownloadJobResult {
    bool ok = false;
    uint32_t request_id = 0;
    std::string status; /* "downloading", "paused", "done", "already_exists", "error", "idle" */
    std::string message;
    std::string track_id;
    std::string title;
    std::string path;
    int percent = 0;
    int speed_kbps = 0;
};

const char *music_source_name(MusicSource src);
std::string music_title_key(const std::string &title);
const char *play_status_name(PlayStatus st);

class MusicSession {
public:
    static MusicSession &get_instance();
    static bool is_indexed_sd_track(const std::string &path);

    bool has_online_api_key() const;

    /* Resolve direct vs cloud-proxied streaming URL for online playback (downloads stay direct). */
    std::string resolve_online_stream_url(const std::string &upstream_url, bool *out_proxied = nullptr) const;
    void arm_proxy_fallback(const std::string &proxy_url, const std::string &direct_url);
    void clear_proxy_fallback();

    /* Scans SD (/sdcard/music, /sdcard) and built-in LittleFS audio tracks.
       Safe to call from storage/background threads; updates the shared catalog. */
    std::vector<TrackItem> scan_local_tracks(size_t max_sd = 48);
    std::vector<TrackItem> scan_netease_local_tracks(size_t max_sd = 64);
    std::vector<TrackItem> cached_local_tracks() const;

    /* Synchronous search across "local", "online", or "auto".
       Must NOT be called on the LVGL UI thread. */
    SearchResponse search_sync(const std::string &query, const std::string &source = "auto");

    /* Play a validated track_id from the session catalog. */
    PlayCommandResult play_track_id(const std::string &track_id, bool open_ui = false,
                                    std::vector<std::string> local_queue = {});
    PlayCommandResult resume_native();
    bool has_local_queue() const;

    /* Play by search query ("local", "online", "auto"). Auto-plays single/exact match,
       or returns status="choose" with candidates when ambiguous. */
    PlayCommandResult play_query(const std::string &query, const std::string &source = "auto", bool open_ui = true);

    /* Unified playback control: "toggle", "pause", "resume", "play", "stop", "next", "previous". */
    PlayCommandResult control(const std::string &action, uint32_t expected_epoch = 0);

    // One device-side timer shared by both watch players. Zero cancels.
    void set_sleep_timer(unsigned minutes);
    unsigned sleep_remaining_seconds() const;
    // Invalidate older asynchronous playback requests on manual or timed stop.
    uint32_t playback_stop_generation() const;

    /* Start or report download for a validated online track_id (or current/last online track if empty). */
    DownloadJobResult download_track(const std::string &track_id = "");
    DownloadJobResult job_status(uint32_t request_id = 0);

    /* Read unified snapshot. Pass query_services_sync=true only from worker/MCP threads. */
    MusicSnapshot snapshot(bool query_services_sync = false);

    /* UI/service sync hooks (non-blocking). */
    void note_watch_playback(const std::string &url, const std::string &state,
                             uint32_t elapsed_ms, uint32_t duration_ms = 0, bool play_rejected = false);
    void note_watch_track_selected(const TrackItem &item, const std::string &play_url);
    void note_bt_state(bool connected, bool playing, const std::string &peer,
                       const std::string &title, const std::string &artist,
                       const std::string &album, uint32_t duration_ms, uint32_t elapsed_ms);
    void note_user_action();
    void note_netease_meta(int64_t song_id, bool liked, const std::string &lyric_line,
                           uint32_t lyric_duration_ms = 0);
    void set_netease_controller(std::function<bool(const std::string &action)> fn);

    std::optional<TrackItem> find_track_by_id(const std::string &track_id) const;
    std::optional<TrackItem> find_track_by_url(const std::string &url) const;

private:
    MusicSession() = default;
    static bool tick_sleep_timer();
    static bool stop_watch_session(uint32_t epoch, const std::string *timer_url = nullptr);
    PlayCommandResult play_track_impl(const std::string &track_id, bool open_ui,
                                      std::vector<std::string> local_queue, uint32_t keep_queue_epoch);
    void remember_track_locked(const TrackItem &item);
    PlayCommandResult step_local_track(int delta, bool from_saved = false);
};

}  // namespace media
