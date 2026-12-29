/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "storage_manager.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/ui/media_decoder.hpp"
#include "modules/media/music_session.hpp"
#include <unistd.h>
#include <strings.h>
#include <utime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <ctime>
#include <cstring>
#include <dirent.h>
#include <climits>
#include <cstdio>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "driver/sdmmc_default_configs.h"
#include "sdmmc_cmd.h"

namespace storage {
namespace {

const char *TAG = "Storage";

constexpr gpio_num_t kPinClk = GPIO_NUM_24;
constexpr gpio_num_t kPinCmd = GPIO_NUM_25;
constexpr gpio_num_t kPinD0 = GPIO_NUM_20;
constexpr const char *kMountPoint = "/sdcard";

std::mutex s_mount_mutex;
std::mutex s_publish_mutex;
std::mutex s_unsynced_mutex;
std::atomic<size_t> s_unsynced_count{0};
struct UnsyncedMediaEntry {
    std::string path;
    int64_t captured_us = 0;
    bool is_mp4 = false;
    uint32_t generation = 0;
    off_t size = 0;
    std::time_t mtime = 0;
};
std::vector<UnsyncedMediaEntry> s_unsynced_media;
constexpr size_t kMaxUnsyncedMedia = 16;
enum class SdState : uint8_t { Unavailable, UnsupportedFs, MountFailed, Disconnected, Ready };
std::atomic<SdState> s_sd_state{SdState::Unavailable};
std::atomic<uint32_t> s_sd_generation{0};
std::atomic<int> s_sd_last_err{0};
std::atomic<const char *> s_sd_last_err_name{"NONE"};
std::atomic<int> s_sd_freq_khz{0};
std::atomic<uint32_t> s_sd_mount_fails{0};
std::atomic<uint32_t> s_sd_disconnects{0};
int s_logged_mount_err = 0;
bool s_logged_mount_err_valid = false;
unsigned s_sd_users = 0;
unsigned s_status_failures = 0;
bool s_flash_photos_ready = false;
int64_t s_last_mount_us = -1;
const std::string kFlashRoot = "/littlefs";
const std::string kSdRoot = "/sdcard";
const std::string kFlashPhotos = "/littlefs/photos";
const std::string kSdPhotos = "/sdcard/photos";
const std::string kSdRecords = "/sdcard/records";
sdmmc_card_t *s_card = nullptr;
sdmmc_host_t s_host = SDMMC_HOST_DEFAULT();
esp_vfs_fat_sdmmc_mount_config_t s_mount_cfg = {};

bool ensure_dir(const std::string &path)
{
    struct stat st = {};
    if (stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    return mkdir(path.c_str(), 0777) == 0 ||
           (errno == EEXIST && stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
}

} // namespace

SdAccess::SdAccess(bool acquire_now)
{
    if (!acquire_now) return;
    std::lock_guard lock(s_mount_mutex);
    held_ = s_sd_state.load(std::memory_order_relaxed) == SdState::Ready;
    if (held_) ++s_sd_users;
}

SdAccess::SdAccess(SdAccess &&other) noexcept : held_(std::exchange(other.held_, false)) {}

SdAccess &SdAccess::operator=(SdAccess &&other) noexcept
{
    if (this != &other) {
        reset();
        held_ = std::exchange(other.held_, false);
    }
    return *this;
}

void SdAccess::reset()
{
    if (!held_) return;
    std::lock_guard lock(s_mount_mutex);
    --s_sd_users;
    held_ = false;
}

bool normalize_user_sd_path(const std::string &raw, std::string &out)
{
    if (raw.size() > 220 || !raw.starts_with('/')) return false;
    std::string clean;
    for (size_t start = 1; start < raw.size();) {
        size_t end = raw.find('/', start);
        if (end == std::string::npos) end = raw.size();
        const std::string part = raw.substr(start, end - start);
        start = end + 1;
        if (part.empty()) continue;
        if (part[0] == '.' || part.back() == '.' || part.back() == ' ' ||
            std::any_of(part.begin(), part.end(), [](unsigned char c) {
                return c < 32 || c == 127 || c == '\\' || c == ':';
            })) return false;
        std::string lower = part;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (lower.ends_with(".cld.part") || lower.ends_with(".upload.part")) return false;
        clean += "/" + part;
    }
    if (clean != "/sdcard" && !clean.starts_with("/sdcard/")) return false;
    out = std::move(clean);
    return true;
}

uint8_t *allocate_sd_io_buffer(size_t size)
{
    constexpr auto caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    size_t alignment = 0;
    if (esp_cache_get_alignment(caps, &alignment) != ESP_OK) return nullptr;
    return static_cast<uint8_t *>(heap_caps_aligned_alloc(std::max(alignment, alignof(void *)), size, caps));
}

PublishResult publish_new_file(const std::string &temporary, const std::string &target, size_t expected_bytes)
{
    std::lock_guard<std::mutex> lock(s_publish_mutex);
    struct stat existing{};
    if (expected_bytes && (stat(temporary.c_str(), &existing) != 0 || !S_ISREG(existing.st_mode) ||
                           existing.st_size < 0 || static_cast<size_t>(existing.st_size) != expected_bytes)) {
        return PublishResult::Failed;
    }
    if (stat(target.c_str(), &existing) == 0) return PublishResult::Exists;
    if (errno != ENOENT || rename(temporary.c_str(), target.c_str()) != 0) return PublishResult::Failed;
    return PublishResult::Saved;
}

static bool is_partial(const std::string &path)
{
    return path.size() >= 5 && strcasecmp(path.c_str() + path.size() - 5, ".part") == 0;
}

SdSpace check_sd_space(uint64_t bytes, uint64_t reserve, uint64_t *available)
{
    if (available) *available = 0;
    if (!sd_ready()) return SdSpace::Unavailable;
    uint64_t total = 0, free = 0;
    const auto result = esp_vfs_fat_info(kMountPoint, &total, &free);
    if (!sd_ready()) return SdSpace::Unavailable;
    if (result != ESP_OK || !total || free > total) return SdSpace::Unknown;
    if (available) *available = free;
    return free >= reserve && bytes <= free - reserve ? SdSpace::Ready : SdSpace::Insufficient;
}

const char *sd_space_message(SdSpace status)
{
    switch (status) {
    case SdSpace::Insufficient: return "SD 卡空间不足";
    case SdSpace::Unknown: return "无法读取 SD 卡空间";
    case SdSpace::Unavailable: return sd_unavailable_message();
    default: return "";
    }
}

// Only while mount() holds s_mount_mutex, before publishing Ready and after
// all old SdAccess owners have drained. No wildcard or traversal of user files.
static void recover_upload_slots()
{
    if (s_sd_users || sd_ready()) return;
    for (const char *slot : {kLanUploadTemp, kUsbUploadTemp, kCloudUploadTemp}) {
        struct stat st{};
        if (stat(slot, &st) == 0 && S_ISREG(st.st_mode) && unlink(slot) != 0) {
            ESP_LOGW(TAG, "Cannot remove interrupted transfer slot: %d", errno);
        }
    }
}

int list_user_dir(const std::string &path, size_t offset, size_t limit, DirectoryPage &out,
                  bool hide_partial, const std::atomic<uint32_t> *request, uint32_t expected)
{
    out = {};
    std::string dir;
    if (!limit || limit > 150 || !normalize_user_sd_path(path, dir)) return 400;
    if (!sd_ready()) return 503;
    DIR *stream = opendir(dir.c_str());
    if (!stream) return errno == ENOENT || errno == ENOTDIR ? 404 : 500;

    out.offset = out.next_offset = offset;
    size_t skip = offset;
    int status = 200;
    while (true) {
        if (!sd_ready() || (request && request->load() != expected)) {
            status = 503;
            break;
        }
        errno = 0;
        const auto *ent = readdir(stream);
        if (!ent) {
            if (errno) status = 500;
            break;
        }
        if (ent->d_name[0] == '.') continue;
        std::string name = ent->d_name;
        if (hide_partial && is_partial(name)) continue;
        if (skip) {
            --skip;
            continue;
        }
        if (out.entries.size() == limit) {
            out.has_more = true;
            break;
        }
        struct stat st{};
        if (stat((dir + "/" + name).c_str(), &st) != 0) {
            status = 500;
            break;
        }
        const bool folder = S_ISDIR(st.st_mode);
        out.entries.push_back({std::move(name), folder, folder ? 0 : static_cast<uint64_t>(st.st_size), st.st_mtime});
        ++out.next_offset;
    }
    if (closedir(stream) != 0 && status == 200) status = 500;
    if (!sd_ready()) status = 503;
    if (status != 200) {
        out = {};
        return status;
    }
    std::sort(out.entries.begin(), out.entries.end(), [](const DirectoryEntry &a, const DirectoryEntry &b) {
        if (a.is_dir != b.is_dir) return a.is_dir;
        const int order = strcasecmp(a.name.c_str(), b.name.c_str());
        return order ? order < 0 : a.name < b.name;
    });
    return 200;
}

// Validate the complete tree before unlinking its first child. Traverse
// iteratively to bound the storage task's stack; never follow hidden or
// in-progress entries. A mid-operation media error can still interrupt removal.
static int remove_tree(const std::string &path, std::string &error)
{
    struct Node {
        std::string path;
        bool directory;
        unsigned depth;
    };
    constexpr size_t kMaxNodes = 512;
    std::vector<Node> nodes{{path, true, 0}};
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (!nodes[i].directory) continue;
        const auto parent = nodes[i].path;
        const auto depth = nodes[i].depth;
        DIR *dir = opendir(parent.c_str());
        if (!dir) { error = "无法读取目录"; return 400; }
        int status = 200;
        for (;;) {
            errno = 0;
            const auto *entry = readdir(dir);
            if (!entry) {
                if (errno) { error = "无法读取目录"; status = 400; }
                break;
            }
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            if (nodes.size() >= kMaxNodes || depth >= 12) {
                error = "目录过大，请分批删除";
                status = 400;
                break;
            }
            std::string child;
            if (!normalize_user_sd_path(parent + "/" + entry->d_name, child) || is_partial(child)) {
                error = "目录含受保护的文件";
                status = 403;
                break;
            }
            struct stat info{};
            if (!sd_ready() || stat(child.c_str(), &info) || (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode))) {
                error = "无法读取目录";
                status = 400;
                break;
            }
            nodes.push_back({std::move(child), S_ISDIR(info.st_mode), depth + 1});
        }
        closedir(dir);
        if (status != 200) return status;
    }
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        if (!sd_ready() || (it->directory ? rmdir(it->path.c_str()) : unlink(it->path.c_str()))) {
            error = "删除中断，请检查目录";
            return 400;
        }
    }
    return 200;
}

int delete_user_path(const std::string &raw, std::string &error, bool recursive)
{
    SdAccess sd;
    if (!sd) { error = sd_unavailable_message(); return 503; }
    std::string path;
    if (!normalize_user_sd_path(raw, path)) { error = "非法路径"; return 400; }
    for (const char *dir : {"/sdcard", "/sdcard/music", "/sdcard/music/netease", "/sdcard/photos", "/sdcard/records"}) {
        if (!strcasecmp(path.c_str(), dir)) { error = "系统媒体目录禁止删除"; return 403; }
    }
    if (is_partial(path)) { error = "传输中的文件禁止删除"; return 409; }
    auto &music = media::MusicSession::get_instance();
    const auto track = music.snapshot(false);
    const auto url = "file://" + path.substr(1);
    const auto uses_path = [&](const std::string &playing) {
        return (playing.size() == url.size() || (playing.size() > url.size() && playing[url.size()] == '/')) &&
               strncasecmp(playing.c_str(), url.c_str(), url.size()) == 0;
    };
    if (track.state != media::PlayStatus::Idle && track.state != media::PlayStatus::Error &&
        (uses_path(track.url) || uses_path(track.play_url))) {
        error = "请先停止播放后再删除";
        return 409;
    }
    {
        std::lock_guard lock(s_publish_mutex);
        struct stat st{};
        if (stat(path.c_str(), &st)) { error = "目标不存在"; return 404; }
        if (recursive && S_ISDIR(st.st_mode)) {
            const auto status = remove_tree(path, error);
            if (status != 200) return status;
        } else if (S_ISDIR(st.st_mode) ? rmdir(path.c_str()) : unlink(path.c_str())) {
            error = "删除失败，请确认目录为空且文件未被占用";
            return 400;
        }
    }
    if (!strncasecmp(path.c_str(), "/sdcard/music/", 14) || path.find('/', 8) == std::string::npos)
        music.scan_local_tracks();
    return 200;
}

int rename_user_path(const std::string &raw, const std::string &name, std::string &error)
{
    SdAccess sd;
    if (!sd) { error = sd_unavailable_message(); return 503; }
    std::string path;
    if (!normalize_user_sd_path(raw, path) || name.empty() || name.find_first_of("/\\:*?\"<>|") != std::string::npos) {
        error = "文件名或路径无效";
        return 400;
    }
    for (const char *system_dir : {"/sdcard", "/sdcard/music", "/sdcard/music/netease", "/sdcard/photos", "/sdcard/records"}) {
        if (strcasecmp(path.c_str(), system_dir) == 0) {
            error = "系统媒体目录禁止重命名";
            return 403;
        }
    }
    std::string target;
    if (!normalize_user_sd_path(path.substr(0, path.rfind('/') + 1) + name, target)) {
        error = "文件名无效";
        return 400;
    }
    if (is_partial(path) || is_partial(target)) { error = "临时文件禁止重命名"; return 409; }
    auto &music = media::MusicSession::get_instance();
    const auto player = music.snapshot(false);
    const auto url = "file://" + path.substr(1);
    const auto uses_path = [&](const std::string &playing) {
        return (playing.size() == url.size() || (playing.size() > url.size() && playing[url.size()] == '/')) &&
               strncasecmp(playing.c_str(), url.c_str(), url.size()) == 0;
    };
    if (player.state != media::PlayStatus::Idle && player.state != media::PlayStatus::Error &&
        (uses_path(player.url) || uses_path(player.play_url))) {
        error = "请先停止播放再重命名";
        return 409;
    }
    {
        std::lock_guard lock(s_publish_mutex);
        struct stat st{};
        if (stat(path.c_str(), &st) != 0) { error = "目标不存在"; return 404; }
        if (path == target) return 200;
        const auto existing = [](const std::string &p) {
            struct stat info{};
            return stat(p.c_str(), &info) == 0;
        };
        const bool case_only = strcasecmp(path.c_str(), target.c_str()) == 0;
        const bool downloaded = path.starts_with("/sdcard/music/netease/") &&
                                media::MusicSession::is_indexed_sd_track(path);
        const std::string info_path = downloaded ? path + ".json" : std::string{};
        const bool has_info = downloaded && existing(info_path);
        if (!case_only && (existing(target) || (has_info && existing(target + ".json")))) {
            error = "同名文件或文件夹已存在";
            return 409;
        }
        const auto move = [&](const std::string &from, const std::string &to) {
            if (!case_only) return rename(from.c_str(), to.c_str()) == 0;
            const std::string temp = from + ".rename.part";
            if (existing(temp) || rename(from.c_str(), temp.c_str()) != 0) return false;
            if (rename(temp.c_str(), to.c_str()) == 0) return true;
            if (rename(temp.c_str(), from.c_str()) != 0) ESP_LOGE(TAG, "Unable to restore case-only rename: %s", from.c_str());
            return false;
        };
        if (!move(path, target)) { error = "重命名失败"; return 409; }
        if (has_info && !move(info_path, target + ".json")) {
            if (!move(target, path)) ESP_LOGE(TAG, "Unable to roll back media rename: %s", path.c_str());
            error = "歌词文件同步改名失败";
            return 409;
        }
    }
    music.scan_local_tracks();
    return 200;
}

static bool stamp_file_mtime(const std::string &path, std::time_t t)
{
    if (!media_decoder::valid_media_time(t)) return false;
    const struct utimbuf times{t, t};
    if (path.starts_with("/sdcard/")) {
        return utime(path.c_str(), &times) == 0;
    }
    return watch_config::run_on_internal_stack([&] { return utime(path.c_str(), &times) == 0; });
}

void note_unsynced_media(const std::string &path, int64_t captured_us, bool is_mp4)
{
    if (path.empty()) return;
    UnsyncedMediaEntry pending{path, captured_us, is_mp4};
    if (path.starts_with("/sdcard/")) {
        // Capture and recording callers still pin the original mount.
        struct stat info{};
        pending.generation = sd_generation();
        if (!sd_ready() || stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return;
        pending.size = info.st_size;
        pending.mtime = info.st_mtime;
    }
    std::lock_guard lock(s_unsynced_mutex);
    for (auto &entry : s_unsynced_media) {
        if (entry.path == path) {
            entry = std::move(pending);
            return;
        }
    }
    if (s_unsynced_media.size() >= kMaxUnsyncedMedia) {
        s_unsynced_media.erase(s_unsynced_media.begin());
    }
    s_unsynced_media.push_back(std::move(pending));
    s_unsynced_count.store(s_unsynced_media.size(), std::memory_order_release);
}

bool backfill_unsynced_media_times()
{
    if (s_unsynced_count.load(std::memory_order_acquire) == 0) return false;
    const std::time_t now = std::time(nullptr);
    if (!media_decoder::valid_media_time(now)) return false;
    const int64_t now_us = esp_timer_get_time();

    std::vector<UnsyncedMediaEntry> pending;
    {
        std::lock_guard lock(s_unsynced_mutex);
        if (s_unsynced_media.empty()) {
            s_unsynced_count.store(0, std::memory_order_release);
            return false;
        }
        pending.swap(s_unsynced_media);
        s_unsynced_count.store(0, std::memory_order_release);
    }

    bool updated = false;
    for (auto &entry : pending) {
        const bool on_sd = entry.path.starts_with("/sdcard/");
        SdAccess sd(on_sd);
        if (on_sd && (!sd || entry.generation != sd_generation())) continue;
        std::unique_lock publish_lock(s_publish_mutex, std::defer_lock);
        if (on_sd) publish_lock.lock();
        const int64_t elapsed_s = std::max<int64_t>(0, (now_us - entry.captured_us) / 1000000LL);
        const std::time_t capture_t = now - static_cast<std::time_t>(elapsed_s);
        if (!media_decoder::valid_media_time(capture_t)) continue;

        struct stat st{};
        const bool exists = on_sd
            ? (stat(entry.path.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            : watch_config::run_on_internal_stack([&] {
                  return stat(entry.path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
              });
        if (!exists || (on_sd && (!sd_ready() || st.st_size != entry.size || st.st_mtime != entry.mtime))) continue;

        bool mp4_ok = true;
        if (entry.is_mp4) {
            mp4_ok = media_decoder::set_mp4_recording_time(entry.path.c_str(), capture_t);
        }
        const bool utime_ok = stamp_file_mtime(entry.path, capture_t);
        ESP_LOGI(TAG, "Backfilled media time %s -> epoch=%lld (mp4=%d mtime=%d)",
                 entry.path.c_str(), static_cast<long long>(capture_t), mp4_ok, utime_ok);
        if (utime_ok || (entry.is_mp4 && mp4_ok)) {
            updated = true;
        }
    }

    return updated;
}

static bool save_photo_in(const std::string &dir, const uint8_t *jpeg, size_t size, std::string &path,
                          std::time_t captured_at, int64_t captured_us)
{
    if (!ensure_dir(dir)) return false;
    DIR *entries = opendir(dir.c_str());
    if (!entries) return false;
    int last = 0;
    while (const auto *entry = readdir(entries)) {
        const uint64_t seq = media_sort::parse_camera_sequence(entry->d_name, false);
        if (seq > 0 && seq <= static_cast<uint64_t>(INT_MAX)) {
            last = std::max(last, static_cast<int>(seq));
        }
    }
    closedir(entries);
    const auto temporary = dir + "/.capture.part";
    FILE *file = fopen(temporary.c_str(), "wb");
    if (!file) return false;
    const auto written = fwrite(jpeg, 1, size, file);
    const int closed = fclose(file);
    if (written == size && size && closed == 0) {
        std::time_t stamp_t = media_decoder::valid_media_time(captured_at) ? captured_at : std::time(nullptr);
        if (media_decoder::valid_media_time(stamp_t)) {
            const struct utimbuf times{stamp_t, stamp_t};
            (void)utime(temporary.c_str(), &times);
        }
        while (last < INT_MAX) {
            char name[32];
            snprintf(name, sizeof(name), "/p_%04d.jpg", ++last);
            path = dir + name;
            const auto result = publish_new_file(temporary, path);
            if (result == PublishResult::Saved) {
                if (!media_decoder::valid_media_time(stamp_t)) {
                    stamp_t = std::time(nullptr);
                }
                struct stat st{};
                if (media_decoder::valid_media_time(stamp_t)) {
                    if (stat(path.c_str(), &st) != 0 || !media_decoder::valid_media_time(st.st_mtime)) {
                        const struct utimbuf times{stamp_t, stamp_t};
                        (void)utime(path.c_str(), &times);
                        (void)stat(path.c_str(), &st);
                    }
                    ESP_LOGI(TAG, "Saved photo %s (%u B, epoch=%lld, mtime=%lld)",
                             path.c_str(), static_cast<unsigned>(size),
                             static_cast<long long>(stamp_t), static_cast<long long>(st.st_mtime));
                } else {
                    note_unsynced_media(path, captured_us, false);
                    ESP_LOGI(TAG, "Saved photo %s (%u B, clock unsynced; queued for backfill)",
                             path.c_str(), static_cast<unsigned>(size));
                }
                return true;
            }
            if (result != PublishResult::Exists) break;
        }
    }
    remove(temporary.c_str());
    return false;
}

static bool is_jpeg_name(const char *name)
{
    if (!name || name[0] == '.') return false;
    const size_t n = std::strlen(name);
    return (n > 4 && strcasecmp(name + n - 4, ".jpg") == 0) ||
           (n > 5 && strcasecmp(name + n - 5, ".jpeg") == 0);
}

static size_t count_photos_in_locked(const std::string &dir)
{
    DIR *entries = opendir(dir.c_str());
    if (!entries) return 0;
    size_t count = 0;
    while (const auto *entry = readdir(entries)) {
        if (is_jpeg_name(entry->d_name)) ++count;
    }
    closedir(entries);
    return count;
}

static uint32_t read_le32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static bool sector_is_fat(const uint8_t *sec)
{
    if (!sec || sec[510] != 0x55 || sec[511] != 0xAA) return false;
    return std::memcmp(sec + 82, "FAT32", 5) == 0 ||
           std::memcmp(sec + 54, "FAT16", 5) == 0 ||
           std::memcmp(sec + 54, "FAT12", 5) == 0 ||
           std::memcmp(sec + 54, "FAT  ", 5) == 0;
}

// Probe raw card sectors ONLY after esp_vfs_fat_sdmmc_mount() returns ESP_FAIL
// to distinguish a healthy card formatted as exFAT/NTFS/GPT from a real FAT32
// card that simply failed at high bus clock.
static bool probe_unsupported_fs_locked(const sdmmc_slot_config_t &slot, const char *&fs_tag, uint64_t &cap_mb)
{
    fs_tag = "NOT_FAT32";
    cap_mb = 0;

    auto *card = static_cast<sdmmc_card_t *>(std::calloc(1, sizeof(sdmmc_card_t)));
    if (!card) return false;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.flags |= SDMMC_HOST_FLAG_1BIT;
    host.max_freq_khz = 10000;

    bool unsupported = false;
    bool host_inited = false;
    if (host.init() == ESP_OK) {
        host_inited = true;
        if (sdmmc_host_init_slot(host.slot, &slot) == ESP_OK && sdmmc_card_init(&host, card) == ESP_OK) {
            cap_mb = static_cast<uint64_t>(card->csd.capacity) / 2048ULL;
            auto *sec = static_cast<uint8_t *>(heap_caps_aligned_alloc(64, 512, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
            if (sec) {
                if (sdmmc_read_sectors(card, sec, 0, 1) == ESP_OK) {
                    if (sector_is_fat(sec)) {
                        unsupported = false;
                    } else if (std::memcmp(sec + 3, "EXFAT   ", 8) == 0) {
                        fs_tag = "EXFAT";
                        unsupported = true;
                    } else if (std::memcmp(sec + 3, "NTFS    ", 8) == 0) {
                        fs_tag = "NTFS";
                        unsupported = true;
                    } else if (sec[510] == 0x55 && sec[511] == 0xAA) {
                        uint8_t ptype = 0;
                        uint32_t plba = 0;
                        for (int i = 0; i < 4; ++i) {
                            const uint8_t *e = sec + 446 + i * 16;
                            if (e[4] != 0) {
                                ptype = e[4];
                                plba = read_le32(e + 8);
                                break;
                            }
                        }
                        if (ptype == 0xEE) {
                            fs_tag = "GPT";
                            unsupported = true;
                        } else if (ptype == 0x07) {
                            fs_tag = "EXFAT_NTFS";
                            unsupported = true;
                            if (plba > 0 && plba < card->csd.capacity && sdmmc_read_sectors(card, sec, plba, 1) == ESP_OK) {
                                if (std::memcmp(sec + 3, "EXFAT   ", 8) == 0) fs_tag = "EXFAT";
                                else if (std::memcmp(sec + 3, "NTFS    ", 8) == 0) fs_tag = "NTFS";
                            }
                        } else if (ptype == 0x83) {
                            fs_tag = "LINUX_EXT";
                            unsupported = true;
                        } else if (ptype == 0x0B || ptype == 0x0C || ptype == 0x0E || ptype == 0x06 || ptype == 0x04 || ptype == 0x01) {
                            if (plba > 0 && plba < card->csd.capacity && sdmmc_read_sectors(card, sec, plba, 1) == ESP_OK &&
                                sector_is_fat(sec)) {
                                unsupported = false;
                            } else {
                                fs_tag = "NOT_FAT32";
                                unsupported = true;
                            }
                        } else {
                            fs_tag = "NOT_FAT32";
                            unsupported = true;
                        }
                    } else {
                        fs_tag = "NOT_FAT32";
                        unsupported = true;
                    }
                }
                heap_caps_free(sec);
            }
        }
    }
    if (host_inited && host.deinit) {
        host.deinit();
    }
    std::free(card);
    return unsupported;
}

size_t count_flash_photos()
{
    size_t count = 0;
    (void)watch_config::run_on_internal_stack([&] {
        ensure_dir(kFlashPhotos);
        count = count_photos_in_locked(kFlashPhotos);
        return true;
    });
    return count;
}

PhotoSaveResult save_photo_ex(const uint8_t *jpeg, size_t size)
{
    static std::mutex capture_mutex;
    std::lock_guard lock(capture_mutex);
    PhotoSaveResult res{};
    if (!jpeg || size == 0) return res;

    const std::time_t captured_at = std::time(nullptr);
    const int64_t captured_us = esp_timer_get_time();
    SdAccess sd;
    if (sd) {
        if (check_sd_space(size, 128ULL * 1024ULL) == SdSpace::Insufficient) {
            res.status = PhotoSaveStatus::NoSpace;
            return res;
        }
        if (save_photo_in(kSdPhotos, jpeg, size, res.path, captured_at, captured_us)) {
            res.status = PhotoSaveStatus::SavedSd;
        }
        return res;
    }

    PhotoSaveResult out{};
    (void)watch_config::run_on_internal_stack([&] {
        if (!ensure_dir(kFlashPhotos)) return false;
        const size_t existing = count_photos_in_locked(kFlashPhotos);
        out.flash_count = existing;
        if (existing >= kMaxFlashPhotos) {
            out.status = PhotoSaveStatus::FlashLimitReached;
            return false;
        }
        struct statvfs st{};
        if (statvfs(kFlashRoot.c_str(), &st) == 0) {
            const uint64_t avail = static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
            if (avail < static_cast<uint64_t>(size) + 24ULL * 1024ULL) {
                out.status = PhotoSaveStatus::NoSpace;
                return false;
            }
        }
        if (save_photo_in(kFlashPhotos, jpeg, size, out.path, captured_at, captured_us)) {
            out.status = PhotoSaveStatus::SavedFlash;
            out.flash_count = existing + 1;
            return true;
        }
        return false;
    });
    return out;
}

bool save_photo(const uint8_t *jpeg, size_t size, std::string &path)
{
    auto res = save_photo_ex(jpeg, size);
    if (res.status == PhotoSaveStatus::SavedSd || res.status == PhotoSaveStatus::SavedFlash) {
        path = std::move(res.path);
        return true;
    }
    return false;
}

bool mount()
{
    std::lock_guard lock(s_mount_mutex);
    if (!s_flash_photos_ready) {
        s_flash_photos_ready = watch_config::run_on_internal_stack([] { return ensure_dir(kFlashPhotos); });
    }
    if (sd_ready()) {
        return true;
    }
    if (s_card) return false; // The previous mount is draining open handles.
    const auto now = esp_timer_get_time();
    const int64_t retry_gap_us =
        (s_sd_state.load(std::memory_order_relaxed) == SdState::Unavailable && s_sd_mount_fails.load(std::memory_order_relaxed) > 0)
            ? 5000000LL
            : 3000000LL;
    if (s_last_mount_us >= 0 && now - s_last_mount_us < retry_gap_us) {
        return false;
    }
    s_last_mount_us = now;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = kPinClk;
    slot.cmd = kPinCmd;
    slot.d0 = kPinD0;
    slot.d1 = GPIO_NUM_NC;
    slot.d2 = GPIO_NUM_NC;
    slot.d3 = GPIO_NUM_NC;
    slot.gpio_cd = GPIO_NUM_NC;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    s_mount_cfg.format_if_mount_failed = false;
    s_mount_cfg.max_files = 8;
    s_mount_cfg.allocation_unit_size = 16 * 1024;
    s_mount_cfg.disk_status_check_enable = false;
    s_mount_cfg.use_one_fat = false;

    static constexpr int kMountFreqsKhz[] = {SDMMC_FREQ_HIGHSPEED, SDMMC_FREQ_DEFAULT, 10000};
    esp_err_t err = ESP_FAIL;
    int mounted_freq_khz = 0;
    bool unsupported_fs = false;
    const char *unsupported_fs_tag = "NOT_FAT32";
    uint64_t unsupported_cap_mb = 0;
    for (size_t i = 0; i < sizeof(kMountFreqsKhz) / sizeof(kMountFreqsKhz[0]); ++i) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        s_host = SDMMC_HOST_DEFAULT();
        s_host.slot = SDMMC_HOST_SLOT_0;
        s_host.flags |= SDMMC_HOST_FLAG_1BIT;
        s_host.max_freq_khz = kMountFreqsKhz[i];
        err = esp_vfs_fat_sdmmc_mount(kMountPoint, &s_host, &slot, &s_mount_cfg, &s_card);
        if (err == ESP_OK) {
            mounted_freq_khz = kMountFreqsKhz[i];
            break;
        }
        if (err == ESP_FAIL && probe_unsupported_fs_locked(slot, unsupported_fs_tag, unsupported_cap_mb)) {
            unsupported_fs = true;
            break;
        }
        if (i == 0 && err == ESP_ERR_TIMEOUT && s_sd_mount_fails.load(std::memory_order_relaxed) >= 2) {
            // Card absent or completely unresponsive after initial full-tier probe; avoid 3x timeout every poll.
            break;
        }
    }
    if (err != ESP_OK) {
        s_sd_last_err.store(static_cast<int>(err), std::memory_order_release);
        s_sd_last_err_name.store(unsupported_fs ? unsupported_fs_tag : esp_err_to_name(err), std::memory_order_release);
        s_sd_freq_khz.store(0, std::memory_order_release);
        s_sd_mount_fails.fetch_add(1, std::memory_order_relaxed);
        // No CD signal: a timeout alone is not evidence of a damaged card.
        if (unsupported_fs) {
            s_sd_state.store(SdState::UnsupportedFs, std::memory_order_release);
        } else if (err != ESP_ERR_TIMEOUT && err != ESP_ERR_NOT_FOUND) {
            s_sd_state.store(SdState::MountFailed, std::memory_order_release);
        } else if (s_sd_state.load() != SdState::Disconnected) {
            s_sd_state.store(SdState::Unavailable, std::memory_order_release);
        }
        const int log_key = unsupported_fs ? -0x464154 : static_cast<int>(err);
        if (!s_logged_mount_err_valid || s_logged_mount_err != log_key) {
            s_logged_mount_err = log_key;
            s_logged_mount_err_valid = true;
            if (unsupported_fs) {
                ESP_LOGW(TAG, "SD card detected (%llu MB) with unsupported filesystem (%s); please format as FAT32",
                         static_cast<unsigned long long>(unsupported_cap_mb), unsupported_fs_tag);
            } else {
                ESP_LOGW(TAG, "SD mount failed: %s (0x%x)", esp_err_to_name(err), static_cast<unsigned>(err));
            }
        } else {
            ESP_LOGD(TAG, "SD not ready (%s)", unsupported_fs ? unsupported_fs_tag : esp_err_to_name(err));
        }
        return false;
    }
    DIR *root = opendir(kMountPoint);
    if (!root) {
        s_sd_last_err.store(static_cast<int>(ESP_FAIL), std::memory_order_release);
        s_sd_last_err_name.store("OPENDIR_FAIL", std::memory_order_release);
        s_sd_freq_khz.store(0, std::memory_order_release);
        s_sd_mount_fails.fetch_add(1, std::memory_order_relaxed);
        s_sd_state.store(SdState::MountFailed, std::memory_order_release);
        ESP_LOGW(TAG, "SD mounted but root directory could not be opened");
        esp_vfs_fat_sdcard_unmount(kMountPoint, s_card);
        s_card = nullptr;
        return false;
    }
    closedir(root);
    ensure_dir(kSdRoot + "/music");
    ensure_dir(kSdPhotos);
    ensure_dir(kSdRecords);
    recover_upload_slots();
    s_sd_last_err.store(0, std::memory_order_release);
    s_sd_last_err_name.store("OK", std::memory_order_release);
    s_sd_freq_khz.store(mounted_freq_khz, std::memory_order_release);
    s_logged_mount_err_valid = false;
    s_sd_state.store(SdState::Ready, std::memory_order_release);
    ++s_sd_generation;
    const uint64_t cap_mb = static_cast<uint64_t>(s_card->csd.capacity) / 2048ULL;
    ESP_LOGI(TAG, "SD card mounted at %s (%llu MB, %d kHz)", kMountPoint,
             static_cast<unsigned long long>(cap_mb), mounted_freq_khz);
    return true;
}

void poll_card()
{
    bool just_removed = false;
    {
        std::lock_guard lock(s_mount_mutex);
        if (s_card && sd_ready()) {
            const esp_err_t st_err = sdmmc_get_status(s_card);
            if (st_err == ESP_OK) {
                s_status_failures = 0;
                return;
            }
            if (++s_status_failures < 2) return;
            s_sd_last_err.store(static_cast<int>(st_err), std::memory_order_release);
            s_sd_last_err_name.store(esp_err_to_name(st_err), std::memory_order_release);
            s_sd_freq_khz.store(0, std::memory_order_release);
            s_sd_disconnects.fetch_add(1, std::memory_order_relaxed);
            s_sd_state.store(SdState::Disconnected, std::memory_order_release);
            ++s_sd_generation;
            s_status_failures = 0;
            just_removed = true;
            ESP_LOGW(TAG, "SD no longer responds (%s), waiting for open files", esp_err_to_name(st_err));
        }
        // Existing users pin the mount, but must not suppress the removal event.
        if (s_card && s_sd_users == 0) {
            const auto err = esp_vfs_fat_sdcard_unmount(kMountPoint, s_card);
            if (err != ESP_OK) ESP_LOGW(TAG, "SD unmount returned %s", esp_err_to_name(err));
            else ESP_LOGI(TAG, "SD removed and unmounted");
            s_card = nullptr;
            s_last_mount_us = -1;
        }
    }
    if (just_removed) {
        watch_alarm::AlarmManager::get_instance().push_notification("SD 卡已断开", "请检查并重新插入 SD 卡", "存储");
        return;
    }
    mount();
}

uint32_t sd_generation()
{
    return s_sd_generation.load(std::memory_order_acquire);
}

bool sd_ready()
{
    return s_sd_state.load(std::memory_order_acquire) == SdState::Ready;
}

bool sd_unsupported_fs()
{
    return s_sd_state.load(std::memory_order_acquire) == SdState::UnsupportedFs;
}

const char *sd_unavailable_message()
{
    switch (s_sd_state.load(std::memory_order_acquire)) {
    case SdState::UnsupportedFs: return "SD 卡格式不支持，请用 FAT32";
    case SdState::MountFailed: return "SD 卡挂载失败，请重插(需FAT32)";
    case SdState::Disconnected: return "SD 卡已断开，请重插";
    case SdState::Ready: return "SD 卡已连接，请重试"; // recovered before the error was displayed
    default: return "请插入 FAT32 格式 SD 卡";
    }
}

SdDiag sd_diag()
{
    SdDiag d{};
    switch (s_sd_state.load(std::memory_order_acquire)) {
    case SdState::Ready: d.state = "ready"; break;
    case SdState::UnsupportedFs: d.state = "unsupported_fs"; break;
    case SdState::MountFailed: d.state = "mount_failed"; break;
    case SdState::Disconnected: d.state = "disconnected"; break;
    default: d.state = "unavailable"; break;
    }
    d.last_err = s_sd_last_err.load(std::memory_order_acquire);
    const char *name = s_sd_last_err_name.load(std::memory_order_acquire);
    d.last_err_name = name ? name : "NONE";
    d.freq_khz = s_sd_freq_khz.load(std::memory_order_acquire);
    d.mount_fails = s_sd_mount_fails.load(std::memory_order_relaxed);
    d.disconnects = s_sd_disconnects.load(std::memory_order_relaxed);
    return d;
}

const std::string &media_root()
{
    return sd_ready() ? kSdRoot : kFlashRoot;
}

const std::string &photo_dir()
{
    return sd_ready() ? kSdPhotos : kFlashPhotos;
}

const std::string &record_dir()
{
    return kSdRecords;
}

size_t free_kb()
{
    SdAccess sd;
    if (sd) {
        uint64_t free_bytes = 0;
        if (check_sd_space(0, 0, &free_bytes) == SdSpace::Ready) {
            return static_cast<size_t>(free_bytes / 1024ULL);
        }
        return 0; // FAT failure is not an invitation to report LittleFS space.
    }
    struct statvfs st = {};
    if (statvfs(kFlashRoot.c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<size_t>(
        (static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize)) / 1024ULL);
}

size_t total_kb()
{
    SdAccess sd;
    if (sd) {
        uint64_t total_bytes = 0;
        uint64_t free_bytes = 0;
        if (esp_vfs_fat_info(kMountPoint, &total_bytes, &free_bytes) == ESP_OK) {
            return static_cast<size_t>(total_bytes / 1024ULL);
        }
        return 0;
    }
    struct statvfs st = {};
    if (statvfs(kFlashRoot.c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<size_t>(
        (static_cast<uint64_t>(st.f_blocks) * static_cast<uint64_t>(st.f_frsize)) / 1024ULL);
}

} // namespace storage

namespace {
struct OpenAudioFile {
    FILE *file = nullptr;
    storage::SdAccess sd{false};
};
std::mutex s_audio_files_mutex;
std::array<OpenAudioFile, 8> s_audio_files;
}

extern "C" FILE *vocat_audio_fopen(const char *path, const char *mode)
{
    if (!std::string_view(path).starts_with("/sdcard/")) return fopen(path, mode);
    storage::SdAccess sd;
    if (!sd) { errno = ENODEV; return nullptr; }
    std::lock_guard lock(s_audio_files_mutex);
    const auto slot = std::find_if(s_audio_files.begin(), s_audio_files.end(), [](const auto &entry) { return !entry.file; });
    if (slot == s_audio_files.end()) { errno = EMFILE; return nullptr; }
    FILE *file = fopen(path, mode);
    if (file) {
        slot->file = file;
        slot->sd = std::move(sd);
    }
    return file;
}

extern "C" int vocat_audio_fclose(FILE *file)
{
    std::lock_guard lock(s_audio_files_mutex);
    const auto slot = std::find_if(s_audio_files.begin(), s_audio_files.end(), [file](const auto &entry) { return entry.file == file; });
    const int result = fclose(file);
    if (slot != s_audio_files.end()) {
        slot->file = nullptr;
        slot->sd.reset();
    }
    return result;
}
