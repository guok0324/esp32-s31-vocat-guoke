/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <algorithm>
#include <cstdio>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "esp_extractor.h"
#include "esp_extractor_defaults.h"
#include "modules/display/display.hpp"
#include "sdkconfig.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_adaptor.hpp"
#include "brookesia/service_manager.hpp"
#include "brookesia/service_helper.hpp"
#include "private/utils.hpp"
#include "modules/audio/wake_word_model.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/media/music_downloader.hpp"
#include "general_services.hpp"

using namespace esp_brookesia;

using AudioPlaybackHelper = esp_brookesia::service::helper::AudioPlayback;
using BtSpeakerHelper = esp_brookesia::service::helper::BtSpeaker;
using BtHelper = esp_brookesia::service::helper::Bt;
using DeviceHelper = esp_brookesia::service::helper::Device;

constexpr const char *AUDIO_WAKEUP_WORD_MODEL_PARTITION_LABEL = "model";
constexpr const char *AUDIO_WAKEUP_WORD_MN_LANGUAGE = "cn";
constexpr uint32_t AUDIO_WAKEUP_START_TIMEOUT_MS = 30000;
constexpr uint32_t AUDIO_WAKEUP_END_TIMEOUT_MS = 10000;

bool GeneralServices::init(std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler)
{
    BROOKESIA_CHECK_NULL_RETURN(task_scheduler, false, "Task scheduler is not available");

    if (is_initialized()) {
        BROOKESIA_LOGW("General services is already initialized");
        return true;
    }

    BROOKESIA_LOGI("Initializing service manager...");

    auto &service_manager = service::ServiceManager::get_instance();
    BROOKESIA_CHECK_FALSE_RETURN(service_manager.init(), false, "Failed to initialize service manager");
    BROOKESIA_CHECK_FALSE_RETURN(service_manager.start(), false, "Failed to start service manager");

    task_scheduler_ = task_scheduler;

    BROOKESIA_LOGI("Service manager started successfully");

    return true;
}

void GeneralServices::init_audio()
{
    BROOKESIA_CHECK_FALSE_EXIT(is_initialized(), "General services is not initialized");

    hal::AudioProcessorConfig processor_config{
        .playback = {
#if defined(CONFIG_AUDIO_SIMPLE_PLAYER_RESAMPLE_DEST_RATE) && defined(CONFIG_AUDIO_SIMPLE_PLAYER_BIT_CVT_DEST_BITS) && defined(CONFIG_AUDIO_SIMPLE_PLAYER_CH_CVT_DEST)
            .player = {
                .bits = CONFIG_AUDIO_SIMPLE_PLAYER_BIT_CVT_DEST_BITS,
                .channels = CONFIG_AUDIO_SIMPLE_PLAYER_CH_CVT_DEST,
#if BROOKESIA_HAL_ADAPTOR_AUDIO_HIFI_48K_MODE
                .sample_rate = 48000,
#else
                .sample_rate = CONFIG_AUDIO_SIMPLE_PLAYER_RESAMPLE_DEST_RATE,
#endif
            },
#endif
            .player_task = {
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
                /* Zero PIE instructions in audio codecs: keep MP3/HTTP/SD playback on Core 0
                   so Core 1 stays dedicated to LVGL UI, Emote, and PIE speech front-end. */
                .core_id = 0,
                .priority = 11,
#else
                .core_id = 1,
                .priority = 12,
#endif
                .stack_size = 4 * 1024,
#if CONFIG_SPIRAM_XIP_FROM_PSRAM
                .stack_in_ext = true,
#else
                .stack_in_ext = false,
#endif
            },
        },
        .encoder = {
            .recorder_task = {
                .core_id = 0,
                .priority = 10,
                .stack_size = 4 * 1024,
                .stack_in_ext = true,
            },
            .fetcher_task = {
                .name = "EncoderFetcher",
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
                .core_id = 0,
                .priority = 9,
#else
                .core_id = 1,
                .priority = 12,
#endif
                .stack_size = 6 * 1024,
                .stack_in_ext = true,
            },
        },
        .decoder = {
            .feeder_task = {
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
                .core_id = 0,
                .priority = 12,
#else
                .core_id = 1,
                .priority = 14,
#endif
                .stack_size = 40 * 1024,
                .stack_in_ext = true,
            },
        },
        .afe = {
            .feeder_task = {
                .core_id = 1,
                .priority = 6,
                .stack_size = 40 * 1024,
                .stack_in_ext = true,
            },
            .fetcher_task = {
#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
                /* ESP32-S31 PIE SIMD exists only on Core 1; keep AFE feed/SE/fetch together
                   on Core 1 below LVGL(10)/swdraw(9)/Emote(8) to avoid Core 0 PIE traps. */
                .core_id = 1,
#else
                .core_id = 0,
#endif
                .priority = 5,
                .stack_size = 6 * 1024,
                .stack_in_ext = true,
            },
            .vad = hal::AudioProcessorAFE_VAD_Config{},
            .wakenet = watch_audio::wake_model::is_valid()
                ? std::optional<hal::AudioProcessorAFE_WakeNetConfig>(hal::AudioProcessorAFE_WakeNetConfig{
                    .model_partition_label = AUDIO_WAKEUP_WORD_MODEL_PARTITION_LABEL,
                    .mn_language = AUDIO_WAKEUP_WORD_MN_LANGUAGE,
                    .start_timeout_ms = AUDIO_WAKEUP_START_TIMEOUT_MS,
                    .end_timeout_ms = AUDIO_WAKEUP_END_TIMEOUT_MS,
                })
                : std::nullopt,
        },
    };
    BROOKESIA_CHECK_FALSE_EXIT(
        hal::AudioDevice::get_instance().set_processor_config(std::move(processor_config)),
        "Failed to configure audio processor"
    );

    if (AudioPlaybackHelper::is_available()) {
        auto &service_manager = service::ServiceManager::get_instance();
        auto playback_binding = service_manager.bind(AudioPlaybackHelper::get_name().data());
        BROOKESIA_CHECK_FALSE_EXIT(playback_binding.is_valid(), "Failed to bind audio playback service");
        service_bindings_.push_back(std::move(playback_binding));
        AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::GetVolume,
        [this](service::FunctionResult &&result) {
            if (result.success && result.has_data()) {
                const int vol = std::clamp(static_cast<int>(result.get_data<double>()), 0, 100);
                int unset = -1;
                if (user_volume_.compare_exchange_strong(unset, vol)) {
                    if (vol > 0) {
                        last_nonzero_volume_.store(vol, std::memory_order_relaxed);
                    }
                    user_muted_.store(vol == 0, std::memory_order_relaxed);
                }
            }
        });
        AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::GetMute,
        [this](service::FunctionResult &&result) {
            if (result.success && result.has_data()) {
                const bool muted = result.get_data<bool>();
                user_muted_.store(muted, std::memory_order_relaxed);
                if (muted) {
                    user_volume_.store(0, std::memory_order_relaxed);
                }
            }
        });
        audio_volume_connection_ = AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::VolumeChanged,
            [this](const std::string &, double volume) {
                const int vol = std::clamp(static_cast<int>(volume), 0, 100);
                user_volume_.store(vol, std::memory_order_relaxed);
                if (vol > 0) {
                    last_nonzero_volume_.store(vol, std::memory_order_relaxed);
                    user_muted_.store(false, std::memory_order_relaxed);
                } else {
                    user_muted_.store(true, std::memory_order_relaxed);
                }
            });
        audio_mute_connection_ = AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::MuteChanged,
            [this](const std::string &, bool muted) {
                user_muted_.store(muted, std::memory_order_relaxed);
                if (muted) {
                    user_volume_.store(0, std::memory_order_relaxed);
                }
            });
    }
}

void GeneralServices::start_device()
{
    BROOKESIA_CHECK_FALSE_EXIT(is_initialized(), "General services is not initialized");

    if (!DeviceHelper::is_available()) {
        BROOKESIA_LOGW("Device service is not available");
        return;
    }

    auto &service_manager = service::ServiceManager::get_instance();
    auto binding = service_manager.bind(DeviceHelper::get_name().data());
    if (!binding.is_valid()) {
        BROOKESIA_LOGE("Failed to bind Device service");
    } else {
        service_bindings_.push_back(std::move(binding));
    }
}

int GeneralServices::user_volume(int fallback) const
{
    if (user_muted_.load(std::memory_order_relaxed)) {
        return 0;
    }
    const int volume = user_volume_.load(std::memory_order_relaxed);
    return volume >= 0 ? volume : fallback;
}

bool GeneralServices::is_muted() const
{
    if (user_muted_.load(std::memory_order_relaxed)) {
        return true;
    }
    return user_volume_.load(std::memory_order_relaxed) == 0;
}

void GeneralServices::set_user_volume(int volume)
{
    volume = std::clamp(volume, 0, 100);
    const bool muted = (volume == 0);
    if (volume > 0) {
        last_nonzero_volume_.store(volume, std::memory_order_relaxed);
    }
    const int prev_vol = user_volume_.exchange(volume, std::memory_order_relaxed);
    const bool prev_muted = user_muted_.exchange(muted, std::memory_order_relaxed);
    if (prev_vol == volume && prev_muted == muted) {
        return;
    }
    if (AudioPlaybackHelper::is_running()) {
        AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetVolume, static_cast<double>(volume));
    }
    if (bt_audio_connected_.load(std::memory_order_relaxed) && BtSpeakerHelper::is_running()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::SetVolume, volume);
    }
}

void GeneralServices::set_muted(bool muted)
{
    if (muted) {
        const int cur = user_volume_.load(std::memory_order_relaxed);
        if (cur > 0) {
            last_nonzero_volume_.store(cur, std::memory_order_relaxed);
        }
        user_muted_.store(true, std::memory_order_relaxed);
        user_volume_.store(0, std::memory_order_relaxed);
        if (AudioPlaybackHelper::is_running()) {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetMute, true);
        }
        if (bt_audio_connected_.load(std::memory_order_relaxed) && BtSpeakerHelper::is_running()) {
            BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::SetVolume, 0);
        }
    } else {
        int restore = last_nonzero_volume_.load(std::memory_order_relaxed);
        if (restore <= 0) {
            restore = 30;
        }
        user_muted_.store(false, std::memory_order_relaxed);
        user_volume_.store(restore, std::memory_order_relaxed);
        if (AudioPlaybackHelper::is_running()) {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetMute, false);
        }
        if (bt_audio_connected_.load(std::memory_order_relaxed) && BtSpeakerHelper::is_running()) {
            BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::SetVolume, restore);
        }
    }
}

void GeneralServices::toggle_mute()
{
    set_muted(!is_muted());
}

void GeneralServices::set_alarm_audio_override(bool active, int min_volume)
{
    if (active) {
        if (!alarm_override_active_) {
            alarm_override_active_ = true;
            alarm_saved_muted_ = is_muted();
            alarm_saved_volume_ = user_volume(30);
        }
        const int target = std::clamp(std::max(alarm_saved_volume_, min_volume), 20, 100);
        set_user_volume(target);
    } else if (alarm_override_active_) {
        alarm_override_active_ = false;
        if (alarm_saved_muted_) {
            set_muted(true);
        } else {
            set_user_volume(alarm_saved_volume_);
        }
    }
}

bool GeneralServices::get_playback_status(std::function<void(PlaybackStatus)> callback)
{
    return AudioPlaybackHelper::is_running() && AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::GetPlaybackStatus,
        [callback = std::move(callback)](service::FunctionResult &&result) {
            if (!result.success || !result.has_data()) {
                return;
            }
            const auto &data = result.get_data<boost::json::object>();
            PlaybackStatus status{
                .url = std::string(data.at("url").as_string()),
                .state = std::string(data.at("state").as_string()),
                .elapsed_ms = static_cast<uint32_t>(std::clamp<int64_t>(data.at("elapsed_ms").as_int64(),
                    0, std::numeric_limits<uint32_t>::max())),
                .stream_bytes = data.contains("stream_bytes") && data.at("stream_bytes").is_int64()
                    ? static_cast<uint64_t>(std::max<int64_t>(0, data.at("stream_bytes").as_int64()))
                    : 0ULL,
            };
            Display::get_instance().send_display_task([callback, status = std::move(status)]() {
                callback(status);
            });
        });
}

bool GeneralServices::seek_playback(uint32_t position_ms, uint32_t duration_ms, std::function<void(bool)> callback)
{
    if (!AudioPlaybackHelper::is_running() || duration_ms == 0) {
        return false;
    }
    return AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::Seek,
        static_cast<double>(position_ms),
        static_cast<double>(duration_ms),
        [callback = std::move(callback)](service::FunctionResult &&result) {
            if (!callback) {
                return;
            }
            const bool ok = result.success;
            Display::get_instance().send_display_task([callback, ok]() {
                callback(ok);
            });
        });
}

bool GeneralServices::read_track_duration(const std::string &url, std::function<void(uint32_t)> callback)
{
    if (!url.starts_with("file://") || !task_scheduler_) {
        return false;
    }
    static std::mutex s_dur_mu;
    static std::unordered_map<std::string, uint32_t> s_dur_cache;
    {
        std::lock_guard<std::mutex> lock(s_dur_mu);
        auto it = s_dur_cache.find(url);
        if (it != s_dur_cache.end()) {
            const uint32_t cached = it->second;
            Display::get_instance().send_display_task([callback, cached]() { callback(cached); });
            return true;
        }
    }
    std::string path = url.substr(7);
    if (!path.starts_with('/')) {
        path.insert(path.begin(), '/');
    }
    return task_scheduler_->post([url, path = std::move(path), callback = std::move(callback)]() {
        uint32_t duration = 0;
        FILE *file = fopen(path.c_str(), "rb");
        if (file != nullptr) {
            // Share the SDK extractor registry and keep SD reads off the LVGL task.
            static const auto registered = esp_extractor_register_default();
            (void)registered;
            esp_extractor_config_t config{};
            config.extract_mask = ESP_EXTRACT_MASK_AUDIO;
            config.in_ctx = file;
            config.in_read_cb = [](void *buffer, uint32_t size, void *ctx) {
                return static_cast<int>(fread(buffer, 1, size, static_cast<FILE *>(ctx)));
            };
            config.in_seek_cb = [](uint32_t position, void *ctx) {
                return fseek(static_cast<FILE *>(ctx), position, SEEK_SET);
            };
            config.in_size_cb = [](void *ctx) -> uint32_t {
                auto *stream = static_cast<FILE *>(ctx);
                const long position = ftell(stream);
                if (position < 0 || fseek(stream, 0, SEEK_END) != 0) return 0;
                const long size = ftell(stream);
                if (fseek(stream, position, SEEK_SET) != 0 || size < 0) return 0;
                return static_cast<uint32_t>(size);
            };
            config.out_pool_size = 8192;
            esp_extractor_handle_t extractor = nullptr;
            if (esp_extractor_open(&config, &extractor) == ESP_EXTRACTOR_ERR_OK) {
                esp_extractor_stream_info_t info{};
                if (esp_extractor_parse_stream(extractor) == ESP_EXTRACTOR_ERR_OK &&
                    esp_extractor_get_stream_info(extractor, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, 0, &info) ==
                        ESP_EXTRACTOR_ERR_OK) {
                    duration = info.duration;
                }
                esp_extractor_close(extractor);
            }
            fclose(file);
        }
        if (duration > 0) {
            std::lock_guard<std::mutex> lock(s_dur_mu);
            if (s_dur_cache.size() >= 64) s_dur_cache.clear();
            s_dur_cache[url] = duration;
        }
        Display::get_instance().send_display_task([callback, duration]() { callback(duration); });
    });
}

void GeneralServices::start_bt_speaker()
{
    BROOKESIA_CHECK_FALSE_EXIT(is_initialized(), "General services is not initialized");

    if (!BtSpeakerHelper::is_available()) {
        BROOKESIA_LOGW("BtSpeaker service is not available; chatbot continues without A2DP");
        return;
    }

    auto &service_manager = service::ServiceManager::get_instance();
    auto binding = service_manager.bind(BtSpeakerHelper::get_name().data());
    if (!binding.is_valid()) {
        BROOKESIA_LOGW("Failed to bind BtSpeaker service; chatbot continues without A2DP");
        return;
    }
    service_bindings_.push_back(std::move(binding));

    const auto wcfg = watch_config::get();
    BtSpeakerHelper::Config config{
        .device = {
            .device_name = wcfg.bt_name,
            .discoverable = true,
            .connectable = true,
        },
        .stop_local_playback_on_connect = true,
    };
    auto config_json = BROOKESIA_DESCRIBE_TO_JSON(config);
    if (!config_json.is_object()) {
        BROOKESIA_LOGW("Failed to serialize BtSpeaker configuration; chatbot continues without A2DP");
        return;
    }

    auto config_result = BtSpeakerHelper::call_function_sync(
                             BtSpeakerHelper::FunctionId::SetConfig, config_json.as_object()
                         );
    if (!config_result) {
        BROOKESIA_LOGW("BtSpeaker SetConfig failed: %1%", config_result.error());
        return;
    }

    bt_connection_ = BtSpeakerHelper::subscribe_event(
        BtSpeakerHelper::EventId::ConnectionStateChanged,
        [this](const std::string &, const std::string &state, const boost::json::object &) {
            const bool connected = state == BROOKESIA_DESCRIBE_TO_STR(BtSpeakerHelper::ConnectionState::Connected);
            bt_audio_connected_.store(connected, std::memory_order_relaxed);
            media::MusicDownloader::get_instance().set_bluetooth_audio_connected(connected);
        });
    // The lower-level event is emitted for phone changes, so local AVRCP updates don't feed back.
    bt_volume_connection_ = BtHelper::subscribe_event(
        BtHelper::EventId::VolumeChanged,
        [this](const std::string &, double volume) {
            user_volume_.store(static_cast<int>(volume), std::memory_order_relaxed);
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetVolume, volume);
        });

    if (!wcfg.bt_enabled) {
        BROOKESIA_LOGI("BtSpeaker restored off from saved preference (name=%1%)", wcfg.bt_name);
        return;
    }

    auto start_result = BtSpeakerHelper::call_function_sync(BtSpeakerHelper::FunctionId::Start);
    if (!start_result) {
        BROOKESIA_LOGW("BtSpeaker Start failed: %1%", start_result.error());
    }
}
