#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace media::netease_cache {

struct CacheStats {
    size_t audio_count = 0;
    uint64_t audio_bytes = 0;
};

/* Returns "file://sdcard/music/.netease_cache/<id>.mp3" if cached (>= 32 KB), else empty. */
std::string find_cached_audio_url(int64_t song_id);
void arm_stream_cache(int64_t song_id, const std::string &url, const std::string &alternate_mp3_url,
                      uint32_t duration_ms, const std::string &title = {});
std::string signed_offline_audio_url(int64_t song_id, bool high);
struct QualityUpgrade {
    int64_t id;
    std::string title;
    std::string destination;
    uint32_t sd_generation;
};
std::vector<QualityUpgrade> quality_upgrades(const std::vector<std::string> &download_urls);
// FATFS permits unlinking an open file. Keep active .part files out of cache cleanup.
FILE *open_partial(const std::string &path, int64_t resume_offset);
bool close_partial(FILE *fp, const std::string &path);
bool commit_audio(const std::string &part, const std::string &destination, int64_t song_id);
void recover_download(const std::string &path);

/* Promotes cached .mp3 to /sdcard/music/netease/<title> - <artist>.mp3 without network I/O. */
bool promote_cache_to_download(int64_t song_id, const std::string &title,
                               const std::string &artist, bool high, std::string &out_local_url);

struct AutoDownloadStatus {
    bool active = false;
    int64_t song_id = 0;
    std::string title;
    int percent = 0;
};

/* Attach an auto-save download request to the currently active playback stream for song_id.
 * Returns true if the active stream is capturing this song (so no competing TCP download is needed).
 * If the stream finishes completely, the cache is promoted automatically; if interrupted early,
 * on_incomplete is invoked so the caller can hand off to the paced background downloader. */
bool request_stream_auto_download(int64_t song_id, const std::string &title, const std::string &artist,
                                  bool high, std::string metadata, std::function<void()> on_incomplete);
bool cancel_stream_auto_download(int64_t song_id = 0);
AutoDownloadStatus auto_download_status();

bool load_cached_lyric(int64_t song_id, std::string &out_json);
bool load_download_info(const std::string &file_url, std::string &out_json);
int64_t download_song_id(const std::string &file_url);
bool save_download_info(const std::string &path, const std::string &json);
void refresh_download_lyrics(const std::string &file_url, int64_t song_id, uint32_t sd_generation, std::string json);
void save_cached_lyric(int64_t song_id, const std::string &json);

bool load_cached_file(const char *name, std::string &out_json);
void save_cached_file(const char *name, const std::string &json);
void remove_cached_file(const char *name);

/* Lists song IDs with complete cached audio (>= 32 KB) in /sdcard/music/.netease_cache/. */
std::vector<int64_t> list_cached_song_ids();
/* Monotonic counter incremented whenever an audio file is committed to or cleared from cache. */
uint32_t cache_generation();

CacheStats stats();
void clear_audio_cache();

}  // namespace media::netease_cache
