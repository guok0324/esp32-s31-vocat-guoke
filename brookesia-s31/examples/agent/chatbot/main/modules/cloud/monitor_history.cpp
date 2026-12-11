#include "monitor_history.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <mutex>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "modules/config/watch_config.hpp"
#include "modules/diag/netease_trace.hpp"
#include "modules/display/display.hpp"

namespace watch_cloud::monitor_history {
namespace {
constexpr char kNamespace[] = "monitor";
constexpr char kKey[] = "notices_v1";
constexpr int64_t kValidClock = 1704067200;
constexpr size_t kHistorySize = 16;
struct History {
    uint32_t next_id = 1;
    uint32_t count = 0;
    std::array<Record, kHistorySize> entries{};
};

std::mutex s_mu;
History s_history;
int64_t s_started_us = 0;

int64_t wall_now()
{
    const auto now = std::time(nullptr);
    return now >= kValidClock ? now : 0;
}

void save()
{
    netease_trace::mark(netease_trace::Step::MonitorNvs, 1);
    const bool saved = watch_config::run_on_internal_stack([] {
        History latest;
        {
            std::lock_guard lock(s_mu);
            latest = s_history;
        }
        nvs_handle_t handle;
        if (nvs_open(kNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
        const bool ok = nvs_set_blob(handle, kKey, &latest, sizeof(latest)) == ESP_OK &&
                        nvs_commit(handle) == ESP_OK;
        nvs_close(handle);
        return ok;
    });
    netease_trace::mark(netease_trace::Step::MonitorNvs, saved ? 2 : 0);
    if (!saved) {
        ESP_LOGW("MonitorHistory", "Could not save camera notices");
    }
}

void save_async()
{
    if (!Display::get_instance().post_backend_task([] { save(); })) {
        ESP_LOGW("MonitorHistory", "Could not schedule camera notice save");
    }
}
}

void init()
{
    const bool interrupted = watch_config::run_on_internal_stack([] {
        History disk;
        nvs_handle_t handle;
        if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
        size_t bytes = sizeof(disk);
        const auto result = nvs_get_blob(handle, kKey, &disk, &bytes);
        nvs_close(handle);
        if (result != ESP_OK || bytes != sizeof(disk) || disk.count > kHistorySize ||
            disk.next_id == 0 || disk.next_id >= 0x80000000u) return false;
        std::lock_guard lock(s_mu);
        s_history = disk;
        if (s_history.count && s_history.entries[0].state == State::Active) {
            s_history.entries[0].state = State::Interrupted;
            return true;
        }
        return false;
    });
    if (interrupted) save();
}

void begin()
{
    {
        std::lock_guard lock(s_mu);
        if (s_started_us != 0) return;
        s_history.count = std::min<uint32_t>(s_history.count + 1, kHistorySize);
        auto &entries = s_history.entries;
        std::move_backward(entries.begin(), entries.begin() + s_history.count - 1, entries.begin() + s_history.count);
        entries[0] = {s_history.next_id++, 0, wall_now(), 0, State::Active};
        s_started_us = esp_timer_get_time();
        netease_trace::mark(netease_trace::Step::Monitor, static_cast<int>(State::Active), entries[0].id);
    }
    save_async();
}

void finish(State reason)
{
    {
        std::lock_guard lock(s_mu);
        if (s_started_us == 0) return;
        auto &rec = s_history.entries[0];
        rec.duration_s = static_cast<uint32_t>(std::max<int64_t>(0, esp_timer_get_time() - s_started_us) / 1000000);
        rec.ended_at = wall_now();
        if (!rec.started_at && rec.ended_at) rec.started_at = rec.ended_at - rec.duration_s;
        if (rec.started_at && rec.ended_at && rec.ended_at < rec.started_at) rec.ended_at = rec.started_at + rec.duration_s;
        rec.state = reason;
        s_started_us = 0;
        netease_trace::mark(netease_trace::Step::Monitor, static_cast<int>(reason), rec.id);
    }
    save_async();
}

std::vector<Record> list()
{
    std::lock_guard lock(s_mu);
    std::vector<Record> out(s_history.entries.begin(), s_history.entries.begin() + s_history.count);
    if (!out.empty() && s_started_us) {
        out[0].duration_s = static_cast<uint32_t>(std::max<int64_t>(0, esp_timer_get_time() - s_started_us) / 1000000);
        if (!out[0].started_at) {
            const auto now = wall_now();
            if (now) out[0].started_at = now - out[0].duration_s;
        }
    }
    return out;
}

void dismiss(uint32_t id)
{
    {
        std::lock_guard lock(s_mu);
        auto &entries = s_history.entries;
        const auto end = entries.begin() + s_history.count;
        const auto kept = std::remove_if(entries.begin(), end, [id](const auto &rec) {
            return rec.id == id && rec.state != State::Active;
        });
        if (kept == end) return;
        s_history.count = kept - entries.begin();
    }
    save_async();
}

} // namespace watch_cloud::monitor_history
