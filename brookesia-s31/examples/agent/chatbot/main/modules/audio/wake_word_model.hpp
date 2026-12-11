#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace watch_audio::wake_model {

constexpr size_t kMaxModels = 2;
constexpr size_t kPartitionMaxBytes = 0x5E000; /* 376 KiB */

struct Info {
    bool valid = false;
    std::vector<std::string> models;
    std::vector<std::string> words;
};

/**
 * Inspect and validate the `model` Flash partition once at boot.
 * MUST be called from an internal-SRAM stack task (e.g. app_main) before init_audio().
 */
void init_from_flash();

/** Return cached boot-time wake word info (thread-safe, zero Flash I/O). */
Info cached_info();

/** Whether the `model` partition passed structural validation at boot. */
bool is_valid();

/** Validate an in-memory srmodels.bin payload before writing to Flash. */
bool validate_buffer(const uint8_t *data, size_t len,
                     std::vector<std::string> *out_models = nullptr,
                     std::vector<std::string> *out_words = nullptr);

/**
 * Unmap static srmodels, erase & write the `model` partition from an internal-SRAM
 * task/bounce buffer, and verify read-back SHA-256 against expected_sha_lower.
 * Caller MUST have already stopped audio/AFE tasks before invoking.
 */
bool flash_partition_cache_safe(const uint8_t *psram_data, size_t len,
                                const std::string &expected_sha_lower,
                                std::string &err_out);

} // namespace watch_audio::wake_model
