/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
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

bool normalize_user_sd_path(const std::string &raw, std::string &out);

int delete_user_path(const std::string &raw, std::string &error);
int rename_user_path(const std::string &raw, const std::string &name, std::string &error);
bool save_photo(const uint8_t *jpeg, size_t size, std::string &path);

enum class PublishResult { Saved, Exists, Failed };
PublishResult publish_new_file(const std::string &temporary, const std::string &target, size_t expected_bytes = 0);

} // namespace storage
