/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "storage_manager.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/media/music_session.hpp"
#include <unistd.h>
#include <strings.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <dirent.h>
#include <climits>
#include <cstdio>
#include <mutex>
#include <string_view>
#include <utility>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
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
std::atomic<bool> s_sd_ready{false};
std::atomic<uint32_t> s_sd_generation{0};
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
    held_ = s_sd_ready.load(std::memory_order_relaxed);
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

int delete_user_path(const std::string &raw, std::string &error)
{
    SdAccess sd;
    if (!sd) { error = "SD卡未就绪"; return 503; }
    std::string path;
    if (!normalize_user_sd_path(raw, path)) { error = "非法路径"; return 400; }
    for (const char *dir : {"/sdcard", "/sdcard/music", "/sdcard/music/netease", "/sdcard/photos", "/sdcard/records"}) {
        if (!strcasecmp(path.c_str(), dir)) { error = "系统媒体目录禁止删除"; return 403; }
    }
    if (path.size() >= 5 && !strcasecmp(path.c_str() + path.size() - 5, ".part")) {
        error = "传输中的文件禁止删除";
        return 409;
    }
    auto &music = media::MusicSession::get_instance();
    const auto track = music.snapshot(false);
    const auto url = "file://" + path.substr(1);
    if (track.state != media::PlayStatus::Idle && track.state != media::PlayStatus::Error &&
        (!strcasecmp(track.url.c_str(), url.c_str()) || !strcasecmp(track.play_url.c_str(), url.c_str()))) {
        error = "请先停止播放后再删除";
        return 409;
    }
    struct stat st{};
    if (stat(path.c_str(), &st)) { error = "目标不存在"; return 404; }
    if (S_ISDIR(st.st_mode) ? rmdir(path.c_str()) : unlink(path.c_str())) {
        error = "删除失败，请确认目录为空且文件未被占用";
        return 400;
    }
    if (!strncasecmp(path.c_str(), "/sdcard/music/", 14) || path.find('/', 8) == std::string::npos)
        music.scan_local_tracks();
    return 200;
}

int rename_user_path(const std::string &raw, const std::string &name, std::string &error)
{
    SdAccess sd;
    if (!sd) { error = "SD卡未就绪"; return 503; }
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
    const auto is_partial = [](const std::string &p) {
        return p.size() >= 5 && strcasecmp(p.c_str() + p.size() - 5, ".part") == 0;
    };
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

static bool save_photo_in(const std::string &dir, const uint8_t *jpeg, size_t size, std::string &path)
{
    if (!ensure_dir(dir)) return false;
    DIR *entries = opendir(dir.c_str());
    if (!entries) return false;
    int last = 0;
    while (const auto *entry = readdir(entries)) {
        int number = 0;
        if (sscanf(entry->d_name, "p_%d", &number) == 1) last = std::max(last, number);
    }
    closedir(entries);
    const auto temporary = dir + "/.capture.part";
    FILE *file = fopen(temporary.c_str(), "wb");
    if (!file) return false;
    const auto written = fwrite(jpeg, 1, size, file);
    const int closed = fclose(file);
    if (written == size && size && closed == 0) {
        while (last < INT_MAX) {
            char name[32];
            snprintf(name, sizeof(name), "/p_%04d.jpg", ++last);
            path = dir + name;
            const auto result = publish_new_file(temporary, path);
            if (result == PublishResult::Saved) return true;
            if (result != PublishResult::Exists) break;
        }
    }
    remove(temporary.c_str());
    return false;
}

bool save_photo(const uint8_t *jpeg, size_t size, std::string &path)
{
    static std::mutex capture_mutex;
    std::lock_guard lock(capture_mutex);
    SdAccess sd;
    if (sd) return save_photo_in(kSdPhotos, jpeg, size, path);
    return watch_config::run_on_internal_stack([&] { return save_photo_in(kFlashPhotos, jpeg, size, path); });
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
    if (s_last_mount_us >= 0 && now - s_last_mount_us < 3000000) {
        return false;
    }
    s_last_mount_us = now;

    s_host.slot = SDMMC_HOST_SLOT_0;
    s_host.flags |= SDMMC_HOST_FLAG_1BIT;
    s_host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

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

    esp_err_t err = esp_vfs_fat_sdmmc_mount(kMountPoint, &s_host, &slot, &s_mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "SD high-speed mount failed (%s), retrying at default speed", esp_err_to_name(err));
        s_host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        err = esp_vfs_fat_sdmmc_mount(kMountPoint, &s_host, &slot, &s_mount_cfg, &s_card);
    }
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "SD not ready (%s)", esp_err_to_name(err));
        return false;
    }
    DIR *root = opendir(kMountPoint);
    if (!root) {
        ESP_LOGW(TAG, "SD mounted but root directory could not be opened");
        esp_vfs_fat_sdcard_unmount(kMountPoint, s_card);
        s_card = nullptr;
        return false;
    }
    closedir(root);
    ensure_dir(kSdRoot + "/music");
    ensure_dir(kSdPhotos);
    ensure_dir(kSdRecords);
    s_sd_ready.store(true, std::memory_order_release);
    ++s_sd_generation;
    const uint64_t cap_mb = static_cast<uint64_t>(s_card->csd.capacity) / 2048ULL;
    ESP_LOGI(TAG, "SD card mounted at %s (%llu MB)", kMountPoint, static_cast<unsigned long long>(cap_mb));
    return true;
}

void poll_card()
{
    bool just_removed = false;
    {
        std::lock_guard lock(s_mount_mutex);
        if (s_card && sd_ready()) {
            if (sdmmc_get_status(s_card) == ESP_OK) {
                s_status_failures = 0;
                return;
            }
            if (++s_status_failures < 2) return;
            s_sd_ready.store(false, std::memory_order_release);
            ++s_sd_generation;
            s_status_failures = 0;
            just_removed = true;
            ESP_LOGW(TAG, "SD no longer responds, waiting for open files");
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
        watch_alarm::AlarmManager::get_instance().push_notification("SD 卡已移除", "外部存储已断开，请重新插卡", "存储");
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
    return s_sd_ready.load(std::memory_order_acquire);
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
        uint64_t total_bytes = 0;
        uint64_t free_bytes = 0;
        if (esp_vfs_fat_info(kMountPoint, &total_bytes, &free_bytes) == ESP_OK) {
            return static_cast<size_t>(free_bytes / 1024ULL);
        }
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
