/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <ctime>
#include <vector>
#include <string>

namespace storage {

/* Mount the optional microSD card (SDMMC 1-bit, CLK=24 CMD=25 D0=20).
   Returns true when the card is usable; the internal flash is used otherwise. */
bool mount();
void poll_card();
uint32_t sd_generation();

// Keep the current mount alive until the complete file operation has released its handles.
class SdAccess {
public:
    explicit SdAccess(bool acquire_now = true);
    ~SdAccess() { reset(); }
    SdAccess(const SdAccess &) = delete;
    SdAccess &operator=(const SdAccess &) = delete;
    SdAccess(SdAccess &&other) noexcept;
    SdAccess &operator=(SdAccess &&other) noexcept;
    explicit operator bool() const { return held_; }
    void reset();

private:
    bool held_ = false;
};

bool sd_ready();
bool sd_unsupported_fs();
// For failed SD-only operations. A missing card and a non-responsive one
// are indistinguishable without a card-detect pin. Does not mount or do I/O.
const char *sd_unavailable_message();

inline constexpr size_t kMaxFlashPhotos = 3;
size_t count_flash_photos();

enum class PhotoSaveStatus {
    SavedSd,
    SavedFlash,
    FlashLimitReached,
    NoSpace,
    Failed,
};

struct PhotoSaveResult {
    PhotoSaveStatus status = PhotoSaveStatus::Failed;
    std::string path;
    size_t flash_count = 0;
};

PhotoSaveResult save_photo_ex(const uint8_t *jpeg, size_t size);

struct SdDiag {
    const char *state = "unavailable";
    int last_err = 0;
    const char *last_err_name = "NONE";
    int freq_khz = 0;
    uint32_t mount_fails = 0;
    uint32_t disconnects = 0;
};
SdDiag sd_diag();

// SDMMC can read and write directly from aligned PSRAM. Release with heap_caps_free().
uint8_t *allocate_sd_io_buffer(size_t size);

/* Directory that holds user media: /sdcard when a card is present, /littlefs
   otherwise. Never returns a trailing slash. */
const std::string &media_root();

/* Photos use the active media root. Recordings require a mounted SD card. */
const std::string &photo_dir();
const std::string &record_dir();

/* Free/total space in KiB on the media partition, 0 when unknown. */
size_t free_kb();
size_t total_kb();

inline constexpr uint64_t kUploadFreeMarginBytes = 4ULL * 1024 * 1024;

// A failed FAT query is not an empty card. The caller pins the mount with SdAccess.
enum class SdSpace { Ready, Insufficient, Unknown, Unavailable };
SdSpace check_sd_space(uint64_t bytes, uint64_t reserve = kUploadFreeMarginBytes, uint64_t *available = nullptr);
const char *sd_space_message(SdSpace status);

// One exclusive slot per transport. Never truncate an existing slot.
inline constexpr char kLanUploadTemp[] = "/sdcard/.vocat-lan.upload.part";
inline constexpr char kUsbUploadTemp[] = "/sdcard/.vocat-usb.upload.part";
inline constexpr char kCloudUploadTemp[] = "/sdcard/.vocat-cloud.cld.part";

struct DirectoryEntry {
    std::string name;
    bool is_dir;
    uint64_t size;
    std::time_t mtime;
};

struct DirectoryPage {
    std::vector<DirectoryEntry> entries;
    size_t offset = 0;
    size_t next_offset = 0;
    bool has_more = false;
};

// Offset counts visible entries in native FAT order, not names in a sorted snapshot.
// Each bounded page keeps the old folders-first order. Restart at zero after mutations.
int list_user_dir(const std::string &path, size_t offset, size_t limit, DirectoryPage &out,
                  bool hide_partial = false, const std::atomic<uint32_t> *request = nullptr,
                  uint32_t expected = 0);

bool normalize_user_sd_path(const std::string &raw, std::string &out);

// Recursive deletion is reserved for explicit watch folder confirmation.
int delete_user_path(const std::string &raw, std::string &error, bool recursive = false);
int rename_user_path(const std::string &raw, const std::string &name, std::string &error);
bool save_photo(const uint8_t *jpeg, size_t size, std::string &path);

/* Track media captured while system clock was unsynced and backfill exact timestamps once clock syncs. */
void note_unsynced_media(const std::string &path, int64_t captured_us, bool is_mp4);
bool backfill_unsynced_media_times();

enum class PublishResult { Saved, Exists, Failed };
PublishResult publish_new_file(const std::string &temporary, const std::string &target, size_t expected_bytes = 0);

} // namespace storage
