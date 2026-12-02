/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "storage_manager.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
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

void ensure_dir(const std::string &path)
{
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) {
        mkdir(path.c_str(), 0777);
    }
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

PublishResult publish_new_file(const std::string &temporary, const std::string &target)
{
    std::lock_guard<std::mutex> lock(s_publish_mutex);
    struct stat existing{};
    if (stat(target.c_str(), &existing) == 0) return PublishResult::Exists;
    if (errno != ENOENT || rename(temporary.c_str(), target.c_str()) != 0) return PublishResult::Failed;
    return PublishResult::Saved;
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
        ensure_dir(kFlashPhotos);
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
