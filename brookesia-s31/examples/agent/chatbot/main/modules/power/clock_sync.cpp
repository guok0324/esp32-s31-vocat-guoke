#include "modules/power/clock_sync.hpp"

#include <atomic>
#include <mutex>
#include <sys/time.h>

#include "esp_log.h"
#include "modules/ai_agents.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/display/display.hpp"
#include "modules/storage/storage_manager.hpp"

namespace watch_clock {
namespace {

constexpr const char *TAG = "WatchClock";
std::mutex s_mu;
std::atomic<uint8_t> s_source{static_cast<uint8_t>(Source::Unset)};

}  // namespace

bool is_calibrated()
{
    const auto now = static_cast<int64_t>(std::time(nullptr));
    if (!valid_epoch(now)) return false;
    uint8_t expected = static_cast<uint8_t>(Source::Unset);
    s_source.compare_exchange_strong(expected, static_cast<uint8_t>(Source::Sntp), std::memory_order_acq_rel);
    return true;
}

Source source()
{
    (void)is_calibrated();
    return static_cast<Source>(s_source.load(std::memory_order_acquire));
}

const char *source_label()
{
    return source_label_for(source());
}

const char *offline_status_label()
{
    const bool wifi = AI_Agents::get_instance().is_wifi_connected();
    const bool dead = wifi && watch_cloud::CloudClient::get_instance().snapshot().internet_offline;
    return uncalibrated_status_text(wifi, dead);
}

bool apply_time(std::time_t epoch, Source src, bool force)
{
    if (!valid_epoch(static_cast<int64_t>(epoch))) return false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        const auto cur = source();
        if (!should_accept_time(cur, src, force)) return false;
        struct timeval tv{};
        tv.tv_sec = epoch;
        tv.tv_usec = 0;
        if (settimeofday(&tv, nullptr) != 0) return false;
        s_source.store(static_cast<uint8_t>(src), std::memory_order_release);
    }
    ESP_LOGI(TAG, "Clock calibrated (%s): epoch=%lld", source_label_for(src), static_cast<long long>(epoch));
    Display::get_instance().send_storage_task([] {
        if (storage::backfill_unsynced_media_times()) {
            Display::get_instance().refresh_storage_screens(true);
        }
    });
    return true;
}

}  // namespace watch_clock
