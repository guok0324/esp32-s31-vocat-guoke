/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <vector>
#include "brookesia/service_manager/event/registry.hpp"
#include "brookesia/service_manager/service/manager.hpp"

class GeneralServices {
public:
    static GeneralServices &get_instance()
    {
        static GeneralServices instance;
        return instance;
    }

    bool init(std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler);

    bool is_initialized() const
    {
        return task_scheduler_ != nullptr;
    }

    std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler() const
    {
        return task_scheduler_;
    }

    void init_audio();
    void start_device();
    void start_bt_speaker();
    void set_user_volume(int volume);
    int user_volume(int fallback) const;
    bool is_muted() const;
    void set_muted(bool muted);
    void toggle_mute();
    /* Temporarily bypass mute (e.g. for an active alarm) and restore afterwards. */
    void set_alarm_audio_override(bool active, int min_volume = 65);

    struct PlaybackStatus {
        std::string url;
        std::string state;
        uint32_t elapsed_ms = 0;
        uint64_t stream_bytes = 0;
    };
    static bool get_playback_status(std::function<void(PlaybackStatus)> callback);
    static bool seek_playback(uint32_t position_ms, uint32_t duration_ms, std::function<void(bool)> callback = nullptr);
    bool read_track_duration(const std::string &url, std::function<void(uint32_t)> callback);

private:
    GeneralServices() = default;
    ~GeneralServices() = default;
    GeneralServices(const GeneralServices &) = delete;
    GeneralServices &operator=(const GeneralServices &) = delete;

    std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler_;
    // Keep service bindings to avoid frequent start and stop of services
    std::vector<esp_brookesia::service::ServiceBinding> service_bindings_;
    std::atomic<bool> bt_audio_connected_{false};
    std::atomic<int> user_volume_{-1};
    std::atomic<int> last_nonzero_volume_{30};
    std::atomic<bool> user_muted_{false};
    bool alarm_override_active_ = false;
    bool alarm_saved_muted_ = false;
    int alarm_saved_volume_ = 30;
    esp_brookesia::service::EventRegistry::SignalConnection audio_volume_connection_;
    esp_brookesia::service::EventRegistry::SignalConnection audio_mute_connection_;
    esp_brookesia::service::EventRegistry::SignalConnection bt_connection_;
    esp_brookesia::service::EventRegistry::SignalConnection bt_volume_connection_;
};
