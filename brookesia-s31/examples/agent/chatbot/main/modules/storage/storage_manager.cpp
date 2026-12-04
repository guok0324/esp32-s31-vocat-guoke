/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "storage_manager.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/media/music_session.hpp"
#include <unistd.h>
#include <strings.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <dirent.h>
#include <climits>
#include <cstdio>
#include <mutex>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "esp_log.h"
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
    std::string path;
    if (!normalize_user_sd_path(raw, path)) { error = "非法路径"; return 400; }
    for (const char *dir : {"/sdcard", "/sdcard/music", "/sdcard/photos", "/sdcard/records"}) {
        if (!strcasecmp(path.c_str(), dir)) { error = "系统媒体目录禁止删除"; return 403; }
    }
    if (path.size() >= 5 && !strcasecmp(path.c_str() + path.size() - 5, ".part")) {
        error = "传输中的文件禁止删除";
        return 409;
    }
    auto &music = media::MusicSession::get_instance();
    const auto track = music.snapshot(false);
    const auto url = "file://" + path.substr(1);
    if (track.source == media::MusicSource::Local && track.state != media::PlayStatus::Idle &&
        track.state != media::PlayStatus::Error && !strcasecmp(track.url.c_str(), url.c_str())) {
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

bool save_photo(const uint8_t *jpeg, size_t size, std::string &path)
{
    static std::mutex capture_mutex;
    std::lock_guard<std::mutex> lock(capture_mutex);
    const std::string dir = photo_dir();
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

bool mount()
{
    std::lock_guard lock(s_mount_mutex);
    if (sd_ready()) {
        return true;
    }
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
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    s_mount_cfg.format_if_mount_failed = false;
    s_mount_cfg.max_files = 8;
    s_mount_cfg.allocation_unit_size = 16 * 1024;
    s_mount_cfg.disk_status_check_enable = false;
    s_mount_cfg.use_one_fat = false;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(kMountPoint, &s_host, &slot, &s_mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD 40MHz mount failed (%s), retrying at 20MHz", esp_err_to_name(err));
        s_host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        err = esp_vfs_fat_sdmmc_mount(kMountPoint, &s_host, &slot, &s_mount_cfg, &s_card);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no SD card (%s), using internal flash", esp_err_to_name(err));
        // LittleFS can disable the flash cache, so this needs an internal stack.
        if (watch_config::run_on_internal_stack([] { return ensure_dir(kFlashPhotos); })) {
            ESP_LOGI(TAG, "Internal photo directory ready");
        } else {
            ESP_LOGW(TAG, "Could not prepare internal photo storage");
        }
        return false;
    }
    ensure_dir(kSdPhotos);
    ensure_dir(kSdRecords);
    s_sd_ready.store(true, std::memory_order_release);
    ESP_LOGI(TAG, "SD card mounted at %s (%llu MB)", kMountPoint,
             static_cast<unsigned long long>(s_card->csd.capacity) / 2048ULL);
    return true;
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
    if (sd_ready()) {
        uint64_t total_bytes = 0;
        uint64_t free_bytes = 0;
        if (esp_vfs_fat_info(kMountPoint, &total_bytes, &free_bytes) == ESP_OK) {
            return static_cast<size_t>(free_bytes / 1024ULL);
        }
    }
    struct statvfs st = {};
    if (statvfs(media_root().c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<size_t>(
        (static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize)) / 1024ULL);
}

size_t total_kb()
{
    if (sd_ready()) {
        uint64_t total_bytes = 0;
        uint64_t free_bytes = 0;
        if (esp_vfs_fat_info(kMountPoint, &total_bytes, &free_bytes) == ESP_OK) {
            return static_cast<size_t>(total_bytes / 1024ULL);
        }
    }
    struct statvfs st = {};
    if (statvfs(media_root().c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<size_t>(
        (static_cast<uint64_t>(st.f_blocks) * static_cast<uint64_t>(st.f_frsize)) / 1024ULL);
}

} // namespace storage
