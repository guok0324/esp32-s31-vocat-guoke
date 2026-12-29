#include "modules/media/netease_cache.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <utime.h>
#include <unistd.h>
#include <vector>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/display.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/storage_manager.hpp"

namespace media::netease_cache {
namespace {

constexpr const char *kCacheDir = "/sdcard/music/.netease_cache";
constexpr const char *kNeteaseDir = "/sdcard/music/netease";
constexpr size_t kMinValidAudioBytes = 32 * 1024;
constexpr size_t kSdWriteBufBytes = 32 * 1024;
constexpr size_t kMaxStreamBytes = 16 * 1024 * 1024;
constexpr size_t kMaxQueuedBlocks = 16;
constexpr size_t kMaxCachedSongs = 40;
constexpr uint64_t kMaxCacheBytes = 160ULL * 1024ULL * 1024ULL;

struct StreamCache {
    std::string partial;
    std::string final;
    std::string title;
    int64_t song_id = 0;
    uint32_t sd_generation = 0;
    uint32_t clear_generation = 0;
    size_t submitted = 0;
    size_t written = 0;
    std::atomic<size_t> progress_bytes{0};
    size_t expected_bytes = 0;
    size_t min_complete = kMinValidAudioBytes;
    bool high_quality = false;
    bool accepting = true;
    bool write_ok = true;
    // StorageIO writes are serialized, but the card poller can unmount between blocks.
    // Retain the lease for the full FILE lifetime, including a failed close enqueue.
    storage::SdAccess sd{false};
    FILE *fp = nullptr;
    uint8_t *wbuf = nullptr;
    size_t wfill = 0;

    ~StreamCache() {
        if (fp) {
            close_partial(fp, partial);
            fp = nullptr;
        }
        if (wbuf) {
            heap_caps_free(wbuf);
            wbuf = nullptr;
        }
    }
};

std::mutex s_stream_config_mu;
int64_t s_stream_song = 0;
std::string s_stream_url;
std::string s_stream_alt_url;
uint32_t s_stream_duration_ms = 0;
std::string s_stream_title;
std::weak_ptr<StreamCache> s_active_stream;

struct AutoDownloadState {
    bool active = false;
    uint32_t sd_generation = 0;
    int64_t song_id = 0;
    std::string title;
    std::string artist;
    bool high = false;
    std::string metadata;
    std::function<void()> on_incomplete;
};
std::mutex s_auto_dl_mu;
AutoDownloadState s_auto_dl;
std::atomic<size_t> s_cache_blocks{0};
std::atomic<uint32_t> s_clear_generation{0};
std::atomic<uint32_t> s_cache_generation{1};
// Serialize cache publication, eviction and promotion. Offline recovery must
// remain independent of a potentially long copy from the cache.
std::mutex s_cache_file_mu;
std::mutex s_quality_file_mu;
std::mutex s_metadata_mu;
std::mutex s_partial_mu;
std::vector<std::string> s_open_partials;

void remove_inactive_partial(const std::string &path)
{
    std::lock_guard lock(s_partial_mu);
    if (std::find(s_open_partials.begin(), s_open_partials.end(), path) == s_open_partials.end()) {
        std::remove(path.c_str());
    }
}

bool ensure_dirs_locked()
{
    if (mkdir("/sdcard/music", 0755) != 0 && errno != EEXIST) return false;
    if (mkdir(kNeteaseDir, 0755) != 0 && errno != EEXIST) return false;
    if (mkdir(kCacheDir, 0755) != 0 && errno != EEXIST) return false;
    return true;
}

bool valid_safe_name(const char *name)
{
    if (!name || !name[0]) return false;
    if (std::strstr(name, "..") != nullptr) return false;
    for (const char *p = name; *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

bool is_generic_artist_local(std::string_view artist)
{
    while (!artist.empty() && artist.front() == ' ') artist.remove_prefix(1);
    while (!artist.empty() && artist.back() == ' ') artist.remove_suffix(1);
    return artist.empty() || artist == "在线曲库" || artist == "在线音乐" ||
           artist == "SD卡音乐" || artist == "SD音乐" || artist == "SD卡" ||
           artist == "本地音乐" || artist == "网易云音乐";
}

std::string sanitize_fname_part_local(const std::string &raw, size_t max_len)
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
    while (!out.empty() && (out.front() == ' ' || out.front() == '.')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out;
}

std::string make_netease_dest_path(const std::string &song_name, const std::string &artist)
{
    if (!is_generic_artist_local(artist)) {
        const std::string clean_artist = sanitize_fname_part_local(artist, 28);
        if (!clean_artist.empty()) {
            std::string clean_title = sanitize_fname_part_local(song_name, 36);
            if (clean_title.empty()) clean_title = "online_song";
            return std::string(kNeteaseDir) + "/" + clean_title + " - " + clean_artist + ".mp3";
        }
    }
    std::string clean_title = sanitize_fname_part_local(song_name, 48);
    if (clean_title.empty()) clean_title = "online_song";
    return std::string(kNeteaseDir) + "/" + clean_title + ".mp3";
}

std::string audio_path(int64_t song_id, bool high = false)
{
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s/%lld%s.mp3", kCacheDir, static_cast<long long>(song_id), high ? ".high" : "");
    return buf;
}

bool is_complete_audio(const std::string &path)
{
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && st.st_size >= static_cast<off_t>(kMinValidAudioBytes);
}

bool is_legacy_standard_mp3(const std::string &path)
{
    auto *file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    unsigned char head[10];
    long offset = 0;
    if (std::fread(head, 1, sizeof(head), file) == sizeof(head) && std::memcmp(head, "ID3", 3) == 0) {
        if ((head[6] | head[7] | head[8] | head[9]) & 0x80) {
            std::fclose(file);
            return false;
        }
        offset = 10L + (head[6] << 21) + (head[7] << 14) + (head[8] << 7) + head[9];
        if ((head[5] & 0x10) && head[3] == 4) offset += 10;
    }
    bool standard = true;
    for (int i = 0; i < 3; ++i) {
        if (std::fseek(file, offset, SEEK_SET) != 0 || std::fread(head, 1, 4, file) != 4 ||
            head[0] != 0xff || (head[1] & 0xfe) != 0xfa || (head[2] & 0xfc) != 0x74 ||
            (head[3] & 0xc0) != 0xc0) {
            standard = false;
            break;
        }
        offset += 288 + ((head[2] >> 1) & 1);
    }
    std::fclose(file);
    return standard;
}

void recover_download_locked(const std::string &path)
{
    const auto backup = path + ".quality.bak";
    struct stat st{};
    if (stat(backup.c_str(), &st) != 0) return;
    if (stat(path.c_str(), &st) != 0) std::rename(backup.c_str(), path.c_str());
    else std::remove(backup.c_str());
}

std::string lyric_filename(int64_t song_id)
{
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%lld.lrc", static_cast<long long>(song_id));
    return buf;
}

bool same_card(const StreamCache &stream)
{
    return stream.sd_generation == storage::sd_generation() &&
           stream.clear_generation == s_clear_generation.load(std::memory_order_relaxed);
}

void evict_cache_lru_locked()
{
    DIR *dir = opendir(kCacheDir);
    if (!dir) return;
    struct Entry {
        std::string path;
        time_t mtime = 0;
        uint64_t size = 0;
    };
    std::vector<Entry> mp3s;
    uint64_t total_bytes = 0;
    const time_t now = std::time(nullptr);
    while (const auto *ent = readdir(dir)) {
        const std::string_view fn(ent->d_name);
        const std::string full = std::string(kCacheDir) + "/" + std::string(fn);
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;
        if (fn.ends_with(".part")) {
            if (now > 0 && st.st_mtime > 0 && (now - st.st_mtime) > 600) {
                remove_inactive_partial(full);
            }
            continue;
        }
        if (fn.ends_with(".mp3")) {
            mp3s.push_back({full, st.st_mtime, static_cast<uint64_t>(st.st_size)});
            total_bytes += static_cast<uint64_t>(st.st_size);
        }
    }
    closedir(dir);

    if (mp3s.size() <= kMaxCachedSongs && total_bytes <= kMaxCacheBytes) return;
    std::sort(mp3s.begin(), mp3s.end(), [](const Entry &a, const Entry &b) { return a.mtime < b.mtime; });
    size_t remain = mp3s.size();
    for (const auto &e : mp3s) {
        if (remain <= kMaxCachedSongs && total_bytes <= kMaxCacheBytes) break;
        if (std::remove(e.path.c_str()) == 0) {
            --remain;
            total_bytes = (total_bytes > e.size) ? (total_bytes - e.size) : 0;
        }
    }
}

bool flush_stream_wbuf(StreamCache &stream)
{
    if (!stream.fp || stream.wfill == 0) return true;
    const size_t n = std::fwrite(stream.wbuf, 1, stream.wfill, stream.fp);
    const bool ok = (n == stream.wfill);
    stream.wfill = 0;
    return ok;
}

void release_stream_io(StreamCache &stream, bool remove_partial)
{
    if (stream.fp) {
        if (!close_partial(stream.fp, stream.partial)) stream.write_ok = false;
        stream.fp = nullptr;
        if (remove_partial && storage::sd_ready() && stream.sd_generation == storage::sd_generation()) {
            std::remove(stream.partial.c_str());
        }
    }
    stream.sd.reset();
    if (stream.wbuf) {
        heap_caps_free(stream.wbuf);
        stream.wbuf = nullptr;
        stream.wfill = 0;
    }
}

void write_stream_block(StreamCache &stream, const uint8_t *data, size_t size, size_t offset)
{
    if (!stream.write_ok) return;
    if (offset == 0) stream.sd = storage::SdAccess{};
    if (!stream.sd || !storage::sd_ready() || !same_card(stream) || stream.written != offset) {
        stream.write_ok = false;
        release_stream_io(stream, true);
        return;
    }
    if (offset == 0) {
        if (!ensure_dirs_locked() || storage::free_kb() < 128 * 1024) {
            stream.write_ok = false;
            stream.sd.reset();
            return;
        }
        stream.wbuf = static_cast<uint8_t *>(storage::allocate_sd_io_buffer(kSdWriteBufBytes));
        stream.fp = stream.wbuf ? open_partial(stream.partial, 0) : nullptr;
        if (!stream.fp) {
            stream.write_ok = false;
            release_stream_io(stream, true);
            return;
        }
    }
    if (!stream.fp || !stream.wbuf) {
        stream.write_ok = false;
        return;
    }
    size_t off = 0;
    while (off < size) {
        const size_t space = kSdWriteBufBytes - stream.wfill;
        const size_t chunk = std::min(size - off, space);
        std::memcpy(stream.wbuf + stream.wfill, data + off, chunk);
        stream.wfill += chunk;
        off += chunk;
        if (stream.wfill == kSdWriteBufBytes && !flush_stream_wbuf(stream)) {
            stream.write_ok = false;
            release_stream_io(stream, true);
            return;
        }
    }
    stream.written += size;
}

}  // namespace

FILE *open_partial(const std::string &path, int64_t resume_offset)
{
    std::lock_guard lock(s_partial_mu);
    if (std::find(s_open_partials.begin(), s_open_partials.end(), path) != s_open_partials.end()) return nullptr;
    // A cache clear may have removed a paused partial while HTTP was reconnecting.
    // Never create a suffix-only file with fopen("ab") in that case.
    struct stat st{};
    if (resume_offset && (stat(path.c_str(), &st) != 0 || st.st_size != resume_offset)) return nullptr;
    auto *fp = std::fopen(path.c_str(), resume_offset ? "ab" : "wb");
    if (fp) s_open_partials.push_back(path);
    return fp;
}

bool close_partial(FILE *fp, const std::string &path)
{
    const bool ok = std::fclose(fp) == 0;
    std::lock_guard lock(s_partial_mu);
    std::erase(s_open_partials, path);
    return ok;
}

void arm_stream_cache(int64_t song_id, const std::string &url, const std::string &alternate_mp3_url,
                      uint32_t duration_ms, const std::string &title)
{
    std::lock_guard<std::mutex> lock(s_stream_config_mu);
    s_stream_song = song_id;
    s_stream_url = url;
    s_stream_alt_url = alternate_mp3_url;
    s_stream_duration_ms = duration_ms;
    s_stream_title = title;
}

extern "C" void *vocat_music_stream_cache_open(const char *url)
{
    if (!url || !storage::sd_ready()) return nullptr;
    std::lock_guard<std::mutex> lock(s_stream_config_mu);
    if (s_stream_song <= 0 || (s_stream_url != url && s_stream_alt_url != url)) return nullptr;
    auto stream = std::make_shared<StreamCache>();
    stream->sd_generation = storage::sd_generation();
    stream->clear_generation = s_clear_generation.load(std::memory_order_relaxed);
    const bool high = std::string_view(url).find("&quality=high") != std::string_view::npos;
    stream->final = audio_path(s_stream_song, high);
    stream->song_id = s_stream_song;
    stream->title = s_stream_title;
    stream->high_quality = high;
    // A high-quality upgrade can write <id>.high.mp3.part at the same time.
    stream->partial = stream->final + (s_stream_url == url ? ".stream.part" : ".alt.part");
    const uint64_t est = static_cast<uint64_t>(s_stream_duration_ms) * (high ? 16ULL : 12ULL);
    if (std::string_view(url).find("/api/device/music/stream.mp3") != std::string_view::npos) {
        const auto expected = est * 95 / 100;
        stream->min_complete = std::max<uint64_t>(stream->min_complete, expected);
    }
    stream->expected_bytes = static_cast<size_t>(std::max<uint64_t>(stream->min_complete, est));
    s_active_stream = stream;
    return new (std::nothrow) std::shared_ptr<StreamCache>(std::move(stream));
}

extern "C" void vocat_music_stream_cache_write(void *capture, const uint8_t *data, size_t size)
{
    if (!capture || !size) return;
    const auto stream = *static_cast<std::shared_ptr<StreamCache> *>(capture);
    if (!data || !stream->accepting || size > kMaxStreamBytes - stream->submitted) {
        stream->accepting = false;
        return;
    }
    /* Never block the HTTP audio producer task; drop caching cleanly if SD queue backs up. */
    if (s_cache_blocks.fetch_add(1) >= kMaxQueuedBlocks) {
        s_cache_blocks.fetch_sub(1);
        stream->accepting = false;
        return;
    }
    auto *buffer = static_cast<uint8_t *>(storage::allocate_sd_io_buffer(size));
    if (!buffer) {
        s_cache_blocks.fetch_sub(1);
        stream->accepting = false;
        return;
    }
    std::memcpy(buffer, data, size);
    std::shared_ptr<uint8_t> block(buffer, heap_caps_free);
    const size_t offset = stream->submitted;
    if (Display::get_instance().send_storage_task([stream, block, size, offset]() {
            write_stream_block(*stream, block.get(), size, offset);
            s_cache_blocks.fetch_sub(1);
        })) {
        stream->submitted += size;
        stream->progress_bytes.store(stream->submitted, std::memory_order_relaxed);
    } else {
        s_cache_blocks.fetch_sub(1);
        stream->accepting = false;
    }
}

extern "C" void vocat_music_stream_cache_close(void *capture, bool complete)
{
    if (!capture) return;
    std::unique_ptr<std::shared_ptr<StreamCache>> handle(static_cast<std::shared_ptr<StreamCache> *>(capture));
    const auto stream = *handle;
    {
        std::lock_guard<std::mutex> lock(s_stream_config_mu);
        if (s_active_stream.lock() == stream) {
            s_active_stream.reset();
        }
    }
    const bool finished = complete && stream->accepting;
    const size_t total = stream->submitted;
    Display::get_instance().send_storage_task([stream, total, finished]() {
        bool cached = false;
        {
            storage::SdAccess sd;
            std::lock_guard lock(s_cache_file_mu);
            if (!sd || !same_card(*stream)) {
                release_stream_io(*stream, true);
            } else {
                if (stream->write_ok && stream->fp && !flush_stream_wbuf(*stream)) {
                    stream->write_ok = false;
                }
                const bool can_commit = finished && stream->write_ok && total > 0 &&
                                        total == stream->written && total >= stream->min_complete;
                release_stream_io(*stream, !can_commit);
                if (can_commit && stream->write_ok) {
                    cached = std::rename(stream->partial.c_str(), stream->final.c_str()) == 0;
                    if (!cached) {
                        std::remove(stream->partial.c_str());
                    } else {
                        if (!stream->title.empty()) {
                            const auto name = std::to_string(stream->song_id) + ".title";
                            save_cached_file(name.c_str(), stream->title);
                        }
                        evict_cache_lru_locked();
                        s_cache_generation.fetch_add(1, std::memory_order_release);
                    }
                }
            }
        }
        if (total > 0) {
            ESP_LOGI("NeCache", "Playback cache %s: %zu B", cached ? "complete" : "discarded", total);
        }

        AutoDownloadState pending;
        {
            std::lock_guard<std::mutex> lock(s_auto_dl_mu);
            if (s_auto_dl.active && s_auto_dl.song_id == stream->song_id &&
                s_auto_dl.sd_generation == stream->sd_generation) {
                pending = std::move(s_auto_dl);
                s_auto_dl = AutoDownloadState{};
            }
        }
        if (pending.active) {
            storage::SdAccess sd;
            if (!sd || pending.sd_generation != storage::sd_generation()) return;
            bool promoted = false;
            std::string promoted_url;
            if (cached && promote_cache_to_download(pending.song_id, pending.title, pending.artist,
                                                    stream->high_quality, promoted_url)) {
                promoted = true;
                if (!pending.metadata.empty()) {
                    save_download_info("/" + promoted_url.substr(7), pending.metadata);
                }
                MusicSession::get_instance().scan_local_tracks();
                s_cache_generation.fetch_add(1, std::memory_order_release);
                watch_alarm::AlarmManager::get_instance().push_notification(
                    "音乐下载完成", pending.title, "音乐");
                ESP_LOGI("NeCache", "Stream auto-download saved: %s", promoted_url.c_str());
            } else if (!promoted && pending.on_incomplete) {
                ESP_LOGI("NeCache", "Stream auto-download incomplete (song=%lld), handing off to background downloader",
                         static_cast<long long>(pending.song_id));
                pending.on_incomplete();
            }
        }
    });
}

std::string find_cached_audio_url(int64_t song_id)
{
    if (song_id <= 0 || !storage::sd_ready()) return {};
    storage::mount();
    storage::SdAccess sd;
    if (!sd) return {};
    for (const bool high : {true, false}) {
        const std::string path = audio_path(song_id, high);
        if (is_complete_audio(path)) {
            (void)utime(path.c_str(), nullptr);
            return "file://" + path.substr(1);
        }
    }
    return {};
}

bool promote_cache_to_download(int64_t song_id, const std::string &title,
                               const std::string &artist, bool high, std::string &out_local_url)
{
    out_local_url.clear();
    if (song_id <= 0 || !storage::sd_ready()) return false;
    storage::mount();
    storage::SdAccess sd;
    if (!sd || !ensure_dirs_locked()) return false;

    std::lock_guard lock(s_cache_file_mu);
    const std::string dst = make_netease_dest_path(title, artist);
    const std::string dst_url = std::string("file://") + dst.substr(1);
    struct stat st_dst{};
    if (stat(dst.c_str(), &st_dst) == 0 && st_dst.st_size >= 4096) {
        return false;
    }

    const std::string src = audio_path(song_id, high);
    struct stat st_src{};
    if (stat(src.c_str(), &st_src) != 0 || st_src.st_size < static_cast<off_t>(kMinValidAudioBytes)) {
        return false;
    }

    uint8_t *buf = storage::allocate_sd_io_buffer(kSdWriteBufBytes);
    if (!buf) return false;

    const std::string part = dst + ".promote.part";
    std::remove(part.c_str());
    FILE *in = std::fopen(src.c_str(), "rb");
    FILE *out = in ? std::fopen(part.c_str(), "wb") : nullptr;
    bool ok = (in && out);
    if (ok) {
        while (true) {
            const size_t n = std::fread(buf, 1, kSdWriteBufBytes, in);
            if (n > 0) {
                if (std::fwrite(buf, 1, n, out) != n) {
                    ok = false;
                    break;
                }
            }
            if (n < kSdWriteBufBytes) {
                if (std::ferror(in)) ok = false;
                break;
            }
        }
    }
    if (in) std::fclose(in);
    if (out && std::fclose(out) != 0) ok = false;
    heap_caps_free(buf);

    if (ok) {
        if (storage::publish_new_file(part, dst, static_cast<size_t>(st_src.st_size)) == storage::PublishResult::Saved) {
            out_local_url = dst_url;
            // The caller rescans once the metadata is present.
            return true;
        }
    }
    std::remove(part.c_str());
    return false;
}

bool request_stream_auto_download(int64_t song_id, const std::string &title, const std::string &artist,
                                  bool high, std::string metadata, std::function<void()> on_incomplete)
{
    if (song_id <= 0 || !storage::sd_ready()) return false;
    std::shared_ptr<StreamCache> stream;
    {
        std::lock_guard<std::mutex> lock(s_stream_config_mu);
        stream = s_active_stream.lock();
    }
    if (!stream || !same_card(*stream) || stream->song_id != song_id || !stream->accepting || !stream->write_ok) {
        return false;
    }
    if (high && !stream->high_quality) {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_auto_dl_mu);
    s_auto_dl.active = true;
    s_auto_dl.sd_generation = stream->sd_generation;
    s_auto_dl.song_id = song_id;
    s_auto_dl.title = title;
    s_auto_dl.artist = artist;
    s_auto_dl.high = stream->high_quality;
    s_auto_dl.metadata = std::move(metadata);
    s_auto_dl.on_incomplete = std::move(on_incomplete);
    return true;
}

bool cancel_stream_auto_download(int64_t song_id)
{
    std::lock_guard<std::mutex> lock(s_auto_dl_mu);
    if (!s_auto_dl.active || (song_id > 0 && s_auto_dl.song_id != song_id)) {
        return false;
    }
    s_auto_dl = AutoDownloadState{};
    return true;
}

AutoDownloadStatus auto_download_status()
{
    AutoDownloadStatus out{};
    {
        std::lock_guard<std::mutex> lock(s_auto_dl_mu);
        if (!s_auto_dl.active) return out;
        out.active = true;
        out.song_id = s_auto_dl.song_id;
        out.title = s_auto_dl.title;
    }
    std::shared_ptr<StreamCache> stream;
    {
        std::lock_guard<std::mutex> lock(s_stream_config_mu);
        stream = s_active_stream.lock();
    }
    if (stream && stream->song_id == out.song_id && stream->expected_bytes > 0) {
        const size_t done = stream->progress_bytes.load(std::memory_order_relaxed);
        out.percent = std::clamp<int>(static_cast<int>((static_cast<uint64_t>(done) * 100ULL) / stream->expected_bytes),
                                      0, 99);
    }
    return out;
}

bool load_cached_lyric(int64_t song_id, std::string &out_json)
{
    if (song_id <= 0) return false;
    const std::string name = lyric_filename(song_id);
    return load_cached_file(name.c_str(), out_json);
}

static bool load_download_info_locked(const std::string &file_url, std::string &out_json)
{
    out_json.clear();
    constexpr std::string_view prefix = "file://sdcard/music/netease/";
    if (!file_url.starts_with(prefix) || file_url.find_first_of("/\\", prefix.size()) != std::string::npos) return false;
    storage::SdAccess sd;
    if (!sd) return false;
    const std::string path = "/" + file_url.substr(7) + ".json";
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        // Power can fail between the two FAT renames in save_download_info_locked.
        if (errno != ENOENT || std::rename((path + ".bak").c_str(), path.c_str()) != 0 ||
            stat(path.c_str(), &st) != 0) return false;
    }
    if (st.st_size <= 0 || st.st_size > 32768) return false;
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    out_json.resize(static_cast<size_t>(st.st_size));
    const bool ok = std::fread(out_json.data(), 1, out_json.size(), fp) == out_json.size();
    std::fclose(fp);
    if (!ok) out_json.clear();
    return ok;
}

bool load_download_info(const std::string &file_url, std::string &out_json)
{
    std::lock_guard lock(s_metadata_mu);
    return load_download_info_locked(file_url, out_json);
}

int64_t download_song_id(const std::string &file_url)
{
    std::string json;
    if (!load_download_info(file_url, json)) return 0;
    auto *root = cJSON_ParseWithOpts(json.c_str(), nullptr, true);
    const auto *id = cJSON_GetObjectItemCaseSensitive(root, "song_id");
    const int64_t result = cJSON_IsNumber(id) && id->valuedouble > 0 &&
        id->valuedouble <= 9007199254740991.0 ? static_cast<int64_t>(id->valuedouble) : 0;
    cJSON_Delete(root);
    return result;
}

static bool save_download_info_locked(const std::string &path, const std::string &json)
{
    if (!path.starts_with("/sdcard/music/netease/") || json.empty() || json.size() > 32768) return false;
    const std::string dest = path + ".json", part = dest + ".part";
    FILE *fp = std::fopen(part.c_str(), "wb");
    if (!fp) return false;
    bool ok = std::fwrite(json.data(), 1, json.size(), fp) == json.size();
    ok = std::fclose(fp) == 0 && ok;
    if (ok) {
        const auto backup = dest + ".bak";
        struct stat st{};
        const bool replacing = stat(dest.c_str(), &st) == 0;
        if (replacing) std::remove(backup.c_str());
        if (!replacing || std::rename(dest.c_str(), backup.c_str()) == 0) {
            if (std::rename(part.c_str(), dest.c_str()) == 0) {
                if (replacing) std::remove(backup.c_str());
                return true;
            }
            if (replacing) std::rename(backup.c_str(), dest.c_str());
        }
    }
    std::remove(part.c_str());
    return false;
}

bool save_download_info(const std::string &path, const std::string &json)
{
    std::lock_guard lock(s_metadata_mu);
    return save_download_info_locked(path, json);
}

static bool set_metadata_quality(std::string &json, int64_t song_id, const char *quality)
{
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    const auto *id = cJSON_GetObjectItemCaseSensitive(root.get(), "song_id");
    if (!cJSON_IsNumber(id) || id->valuedouble != static_cast<double>(song_id)) return false;
    cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "audio_quality");
    if (quality && !cJSON_AddStringToObject(root.get(), "audio_quality", quality)) return false;
    char *encoded = cJSON_PrintUnformatted(root.get());
    if (!encoded) return false;
    json = encoded;
    cJSON_free(encoded);
    return json.size() <= 32768;
}

void refresh_download_lyrics(const std::string &file_url, int64_t song_id, uint32_t sd_generation, std::string json)
{
    storage::SdAccess sd;
    if (!sd || sd_generation != storage::sd_generation()) return;
    std::lock_guard lock(s_metadata_mu);
    std::string original;
    if (!load_download_info_locked(file_url, original)) return;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(original.c_str()), cJSON_Delete);
    const auto *id = cJSON_GetObjectItemCaseSensitive(root.get(), "song_id");
    if (!cJSON_IsNumber(id) || id->valuedouble != static_cast<double>(song_id)) return;
    const auto *quality = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "audio_quality"));
    if (!set_metadata_quality(json, song_id, quality)) return;
    save_download_info_locked("/" + file_url.substr(7), json);
}

void save_cached_lyric(int64_t song_id, const std::string &json)
{
    if (song_id <= 0 || json.size() > 32768) return;
    const std::string name = lyric_filename(song_id);
    save_cached_file(name.c_str(), json);
}

bool load_cached_file(const char *name, std::string &out_json)
{
    out_json.clear();
    if (!valid_safe_name(name) || !storage::sd_ready()) return false;
    storage::mount();
    storage::SdAccess sd;
    if (!sd) return false;
    const std::string path = std::string(kCacheDir) + "/" + name;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0 || st.st_size > 32768) return false;
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    out_json.resize(static_cast<size_t>(st.st_size));
    const size_t n = std::fread(out_json.data(), 1, out_json.size(), fp);
    std::fclose(fp);
    if (n != out_json.size()) {
        out_json.clear();
        return false;
    }
    return true;
}

void save_cached_file(const char *name, const std::string &json)
{
    if (!valid_safe_name(name) || json.empty() || json.size() > 32768 || !storage::sd_ready()) return;
    storage::mount();
    storage::SdAccess sd;
    if (!sd || !ensure_dirs_locked()) return;
    const std::string dst = std::string(kCacheDir) + "/" + name;
    const std::string tmp = dst + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return;
    const size_t n = std::fwrite(json.data(), 1, json.size(), fp);
    const int rc = std::fclose(fp);
    if (n == json.size() && rc == 0) {
        std::remove(dst.c_str());
        if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
            std::remove(tmp.c_str());
        }
    } else {
        std::remove(tmp.c_str());
    }
}

void remove_cached_file(const char *name)
{
    if (!valid_safe_name(name) || !storage::sd_ready()) return;
    storage::mount();
    storage::SdAccess sd;
    if (!sd) return;
    const std::string dst = std::string(kCacheDir) + "/" + name;
    std::remove(dst.c_str());
    std::remove((dst + ".tmp").c_str());
}

std::vector<int64_t> list_cached_song_ids()
{
    std::vector<int64_t> ids;
    if (!storage::sd_ready()) return ids;
    storage::mount();
    storage::SdAccess sd;
    if (!sd) return ids;
    DIR *dir = opendir(kCacheDir);
    if (!dir) return ids;
    while (const auto *ent = readdir(dir)) {
        std::string_view fn(ent->d_name);
        if (!fn.ends_with(".mp3")) continue;
        std::string_view stem = fn.substr(0, fn.size() - 4);
        if (stem.ends_with(".high")) stem.remove_suffix(5);
        int64_t id = 0;
        const auto parsed = std::from_chars(stem.data(), stem.data() + stem.size(), id);
        if (parsed.ec != std::errc{} || parsed.ptr != stem.data() + stem.size() || id <= 0) continue;
        const std::string full = std::string(kCacheDir) + "/" + std::string(fn);
        if (!is_complete_audio(full)) continue;
        ids.push_back(id);
    }
    closedir(dir);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

uint32_t cache_generation()
{
    return s_cache_generation.load(std::memory_order_acquire);
}

CacheStats stats()
{
    CacheStats res{};
    if (!storage::sd_ready()) return res;
    storage::mount();
    storage::SdAccess sd;
    if (!sd) return res;
    DIR *dir = opendir(kCacheDir);
    if (!dir) return res;
    while (const auto *ent = readdir(dir)) {
        const std::string_view fn(ent->d_name);
        if (!fn.ends_with(".mp3") && !fn.ends_with(".part")) continue;
        struct stat st{};
        if (stat((std::string(kCacheDir) + "/" + std::string(fn)).c_str(), &st) == 0) {
            ++res.audio_count;
            res.audio_bytes += static_cast<uint64_t>(st.st_size);
        }
    }
    closedir(dir);
    return res;
}

void clear_audio_cache()
{
    std::lock_guard lock(s_cache_file_mu);
    s_clear_generation.fetch_add(1, std::memory_order_relaxed);
    if (!storage::sd_ready()) return;
    storage::mount();
    storage::SdAccess sd;
    if (!sd) return;
    DIR *dir = opendir(kCacheDir);
    if (!dir) return;
    while (const auto *ent = readdir(dir)) {
        const std::string_view fn(ent->d_name);
        if (fn.ends_with(".part")) {
            remove_inactive_partial(std::string(kCacheDir) + "/" + std::string(fn));
        } else if (fn.ends_with(".mp3") || fn.ends_with(".lrc") || fn.ends_with(".title")) {
            std::remove((std::string(kCacheDir) + "/" + std::string(fn)).c_str());
        }
    }
    closedir(dir);
    s_cache_generation.fetch_add(1, std::memory_order_release);
}

std::string signed_offline_audio_url(int64_t song_id, bool high)
{
    const auto id = std::to_string(song_id);
    const char *quality = high ? "high" : "standard";
    return watch_cloud::build_signed_device_url("/api/device/netease/offline.mp3",
        "song_id=" + id + "&quality=" + quality, "netease:offline:" + id + ":" + quality);
}

void recover_download(const std::string &path)
{
    std::lock_guard lock(s_quality_file_mu);
    recover_download_locked(path);
}

bool commit_audio(const std::string &part, const std::string &destination, int64_t song_id)
{
    const bool is_cache = destination.starts_with("/sdcard/music/.netease_cache/");
    if (song_id <= 0 || (!is_cache && !destination.starts_with("/sdcard/music/netease/"))) return false;
    const auto playback = MusicSession::get_instance().snapshot(false);
    const auto url = "file://" + destination.substr(1);
    if ((playback.state == PlayStatus::Playing || playback.state == PlayStatus::Buffering ||
         playback.state == PlayStatus::Paused) && (playback.play_url == url || playback.url == url)) return false;
    std::lock_guard lock(is_cache ? s_cache_file_mu : s_quality_file_mu);
    std::unique_lock metadata_lock(s_metadata_mu, std::defer_lock);
    std::string metadata;
    if (is_cache) {
        if (destination != audio_path(song_id, true) || !is_complete_audio(audio_path(song_id))) return false;
    } else {
        // Recheck the identity after the network transfer, keeping only one song's lyrics in RAM.
        metadata_lock.lock();
        if (!load_download_info_locked(url, metadata) || !set_metadata_quality(metadata, song_id, "high")) return false;
    }
    recover_download_locked(destination);
    const auto backup = destination + ".quality.bak";
    struct stat st{};
    const bool replacing = stat(destination.c_str(), &st) == 0;
    if (!is_cache && !replacing) return false;
    if (replacing && std::rename(destination.c_str(), backup.c_str()) != 0) return false;
    if (std::rename(part.c_str(), destination.c_str()) != 0) {
        if (replacing) std::rename(backup.c_str(), destination.c_str());
        return false;
    }
    if (!is_cache && !save_download_info_locked(destination, metadata)) {
        if (std::rename(destination.c_str(), part.c_str()) == 0) std::rename(backup.c_str(), destination.c_str());
        return false;
    }
    if (replacing) std::remove(backup.c_str());
    if (is_cache) {
        evict_cache_lru_locked();
        s_cache_generation.fetch_add(1, std::memory_order_release);
    }
    return true;
}

std::vector<QualityUpgrade> quality_upgrades(const std::vector<std::string> &download_urls)
{
    std::vector<QualityUpgrade> jobs;
    storage::SdAccess sd;
    if (!sd) return jobs;
    const auto generation = storage::sd_generation();
    if (DIR *dir = opendir(kCacheDir)) {
        while (const auto *ent = readdir(dir)) {
            std::string_view name(ent->d_name);
            if (!name.ends_with(".mp3")) continue;
            name.remove_suffix(4);
            int64_t id = 0;
            const auto result = std::from_chars(name.data(), name.data() + name.size(), id);
            if (result.ec != std::errc{} || result.ptr != name.data() + name.size() || id <= 0) continue;
            const auto high = audio_path(id, true);
            if (!is_complete_audio(audio_path(id)) || is_complete_audio(high)) continue;
            std::string title;
            load_cached_file((std::to_string(id) + ".title").c_str(), title);
            jobs.push_back({id, std::move(title), high, generation});
        }
        closedir(dir);
    }
    for (const auto &url : download_urls) {
        std::string json;
        if (!load_download_info(url, json)) continue;
        auto *root = cJSON_Parse(json.c_str());
        const auto *quality = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "audio_quality"));
        const auto *song_id = cJSON_GetObjectItemCaseSensitive(root, "song_id");
        const auto path = "/" + url.substr(7);
        const bool standard = quality ? std::strcmp(quality, "standard") == 0 : is_legacy_standard_mp3(path);
        if (standard && cJSON_IsNumber(song_id) &&
            song_id->valuedouble > 0 && song_id->valuedouble <= 9007199254740991.0) {
            const auto id = static_cast<int64_t>(song_id->valuedouble);
            auto title = url.substr(url.rfind('/') + 1);
            if (title.ends_with(".mp3")) title.resize(title.size() - 4);
            jobs.push_back({id, std::move(title), path, generation});
        }
        cJSON_Delete(root);
    }
    return jobs;
}

}  // namespace media::netease_cache
