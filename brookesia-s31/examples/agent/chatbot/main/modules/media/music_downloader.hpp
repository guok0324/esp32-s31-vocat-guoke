/*
 * Persistent background music downloader for SD card (/sdcard/music/).
 * Survives leaving ScreenMusic, supports Pause/Resume via HTTP Range requests,
 * uses 16 KB HTTP read + 32 KB PSRAM write buffering + WIFI_PS_NONE boost for max speed.
 */
#pragma once

#include <cstdint>
#include <string>
#include "modules/media/netease_cache.hpp"

namespace media {

enum class DownloadState : uint8_t {
    Idle = 0,
    Downloading,
    Paused,
    Done,
    Error,
};

struct DownloadStatus {
    DownloadState state = DownloadState::Idle;
    std::string song_name;
    std::string url;
    std::string final_path;
    std::string message;
    int64_t downloaded_bytes = 0;
    int64_t total_bytes = 0;
    int percent = 0;
    int speed_kbps = 0;
};

class MusicDownloader {
public:
    static MusicDownloader &get_instance();

    /* Toggle download for (song_name, url):
       - Same song & Downloading -> Pause
       - Same song & Paused -> Resume from saved .part offset
       - New song / Idle / Done / Error -> Start fresh download */
    void toggle_or_start(const std::string &song_name, const std::string &url,
                         const std::string &artist = "",
                         const std::string &subdir = "", bool prefer_direct = false);
    /* Remote requests are idempotent and leave another song's download alone. */
    DownloadStatus start_or_resume(const std::string &song_name, const std::string &url,
                                   const std::string &artist = "",
                                   const std::string &subdir = "", bool prefer_direct = false,
                                   std::string download_meta = {});
    void pause();
    void cancel();
    bool upgrade_netease_quality(std::vector<netease_cache::QualityUpgrade> jobs);

    /* Temporarily disable Wi-Fi modem sleep during online music streaming. */
    void set_stream_boost(bool enable);
    void set_bluetooth_audio_connected(bool connected);
    void set_lan_upload_boost(bool enable);
    void set_cloud_transfer_boost(bool enable);

    /* Returns local file://sdcard/music/... URL if song is already downloaded, else empty. */
    std::string find_downloaded_url(const std::string &song_name, const std::string &url,
                                      const std::string &artist = "",
                                      const std::string &subdir = "") const;

    DownloadStatus status() const;

private:
    MusicDownloader() = default;
    void start_locked(const std::string &song_name, const std::string &url, const std::string &artist,
                      const std::string &subdir, bool prefer_direct, std::string download_meta = {},
                      std::string destination = {}, int64_t upgrade_id = 0);
    void start_next_quality_upgrade_locked();
    void launch_worker_locked();
    void update_wifi_ps_locked();
    static void worker_entry(void *arg);
    void worker_loop();
};

}  // namespace media
