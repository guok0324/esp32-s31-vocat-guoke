/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "alarm_manager.hpp"
#include "modules/hardware/status_led.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>

#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "nvs.h"

#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_adaptor/audio/device.hpp"
#include "decoder/impl/esp_mp3_dec.h"
#include "modules/audio/media_focus.hpp"
#include "private/detached_task.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/ambient_bg.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/general_services.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace watch_alarm {
namespace {

using namespace esp_brookesia;
using watch_audio::AudioOwner;
constexpr const char *TAG = "AlarmMgr";
constexpr const char *kNvsNamespace = "watch_alarm";
constexpr const char *kNvsBlobKey = "items_v1";
constexpr size_t kMaxNotifications = 8;
constexpr size_t kAlarmRepetitions = 15;
extern const uint8_t alarm_tone_start[] asm("_binary_vocat_alarm_mp3_start");
extern const uint8_t alarm_tone_end[] asm("_binary_vocat_alarm_mp3_end");

#pragma pack(push, 1)
struct PackedAlarm {
    uint8_t id;
    uint8_t hour;
    uint8_t minute;
    uint8_t repeat_mask;
    uint8_t enabled;
    char label[27];
};
struct PackedBlob {
    uint32_t magic;
    uint8_t count;
    PackedAlarm items[kMaxAlarms];
};
struct ScheduleBlob {
    PackedBlob alarms;
    int64_t last_fired_min;
    int64_t snooze_at;
    PackedAlarm snooze;
    uint8_t due_count;
    PackedAlarm due[kMaxAlarms + 1];
};
#pragma pack(pop)

PackedAlarm pack_alarm(const AlarmItem &a)
{
    PackedAlarm p{a.id, a.hour, a.minute, a.repeat_mask, static_cast<uint8_t>(a.enabled), {}};
    std::snprintf(p.label, sizeof(p.label), "%s", a.label.c_str());
    return p;
}

AlarmItem unpack_alarm(const PackedAlarm &p)
{
    AlarmItem a{};
    a.id = p.id;
    a.hour = p.hour;
    a.minute = p.minute;
    a.repeat_mask = p.repeat_mask & 0x7f;
    a.enabled = p.enabled != 0;
    a.label.assign(p.label, strnlen(p.label, sizeof(p.label)));
    if (a.label.empty()) a.label = "闹钟";
    return a;
}

constexpr uint32_t kBlobMagic = 0x414C4D31; /* "ALM1" */

std::mutex s_mu;
std::vector<AlarmItem> s_alarms;
std::vector<NotificationItem> s_notifications;
void (*s_new_notice)() = nullptr;
std::vector<ActivityProgress> s_activities;
uint32_t s_next_notify_id = 1;
bool s_initialized = false;
esp_timer_handle_t s_tick_timer = nullptr;

std::vector<AlarmItem> s_due;
bool s_ringing = false;
AlarmItem s_ringing_item{};
int64_t s_last_fired_epoch_min = -1;
int64_t s_snooze_target_epoch_sec = 0;
AlarmItem s_snooze_item{};

// The alert owns the DAC, never the music playlist. Dismissal is asynchronous:
// retain focus through the last write, even when the next alarm is already due.
bool s_tone_busy = false;
bool s_tone_pending = false;
std::atomic<uint32_t> s_tone_epoch{0};
bool can_beep()
{
    const auto &focus = watch_audio::playback_focus;
    return !focus.communication() && !focus.has(AudioOwner::Alarm) && !focus.has(AudioOwner::Recording) &&
           !focus.has(AudioOwner::Voice) && !GeneralServices::get_instance().is_muted();
}

bool stream_tone(hal::audio::CodecPlayerIface &player, uint32_t epoch, bool alarm)
{
    struct Buffers {
        int16_t pcm[2304];
        int32_t stereo[192 * 6];
    };
    auto *buf = static_cast<Buffers *>(heap_caps_malloc(sizeof(Buffers), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) return false;
    const auto live = [=]() { return epoch == s_tone_epoch.load() && (alarm || can_beep()); };
    int32_t previous = 0;
    const auto write = [&](const int16_t *pcm, unsigned count) {
        while (count && live()) {
            const unsigned take = std::min(192U, count);
            unsigned j = 0;
            for (unsigned i = 0; i < take; ++i) {
                const int32_t target = static_cast<int32_t>(*pcm++) * 49152;
                const auto step = (static_cast<int64_t>(target) - previous) / 3;
                for (int n = 1; n <= 3; ++n) {
                    buf->stereo[j++] = previous + step * n;
                    buf->stereo[j++] = previous + step * n;
                }
                previous = target;
            }
            player.set_playback_silenced(false);
            if (!player.write_data(reinterpret_cast<const uint8_t *>(buf->stereo), j * sizeof(int32_t))) return false;
            count -= take;
        }
        return true;
    };
    const size_t size = alarm_tone_end - alarm_tone_start;
    size_t skip = 0;
    if (size >= 10 && !memcmp(alarm_tone_start, "ID3", 3)) {
        for (int i = 6; i < 10; ++i) skip = (skip << 7) | (alarm_tone_start[i] & 127);
        skip += 10;
    }
    bool ok = true;
    for (unsigned rep = 0; live() && ok && rep < (alarm ? kAlarmRepetitions : 1); ++rep) {
        void *dec = nullptr;
        unsigned samples = 0;
        if (skip < size && esp_mp3_dec_open(nullptr, 0, &dec) == ESP_AUDIO_ERR_OK) {
            esp_audio_dec_in_raw_t data{};
            data.buffer = const_cast<uint8_t *>(alarm_tone_start + skip);
            data.len = size - skip;
            esp_audio_dec_info_t info{};
            while (live() && data.len > 0) {
                esp_audio_dec_out_frame_t out{};
                out.buffer = reinterpret_cast<uint8_t *>(buf->pcm);
                out.len = sizeof(buf->pcm);
                data.consumed = 0;
                const auto rc = esp_mp3_dec_decode(dec, &data, &out, &info);
                if (rc != ESP_AUDIO_ERR_OK || !data.consumed || data.consumed > data.len) break;
                data.buffer += data.consumed;
                data.len -= data.consumed;
                if (!out.decoded_size) continue;
                if (info.sample_rate != 16000 || info.channel != 1 || info.bits_per_sample != 16 ||
                        out.decoded_size > sizeof(buf->pcm)) break;
                if (!(ok = write(buf->pcm, out.decoded_size / 2))) break;
                samples += out.decoded_size / 2;
            }
            esp_mp3_dec_close(dec);
        }
        if (ok && live() && samples < 16000) {
            // Keep time-critical alerts audible if the decoder could not start.
            ESP_LOGW(TAG, "Using fallback chime");
            for (int i = 0; i < 400 && ok && live(); ++i) {
                for (int j = 0; j < 192; ++j)
                    buf->pcm[j] = (i % 50 < 18) ? ((j % 24 < 12 ? j % 24 : 24 - j % 24) - 6) * 1200 : 0;
                ok = write(buf->pcm, 192);
            }
        }
    }
    heap_caps_free(buf);
    return ok;
}

void start_tone_locked(bool alarm);
void tone_worker(void *arg)
{
    const bool alarm = arg != nullptr;
    uint32_t epoch;
    {
        std::lock_guard lock(s_mu);
        epoch = s_tone_epoch.load();
        if (alarm && s_ringing) s_tone_pending = false;
    }
    bool ok = true;
    if (alarm ? AlarmManager::get_instance().is_ringing() : can_beep()) {
        auto player = hal::acquire_first_interface<hal::audio::CodecPlayerIface>();
        ok = player && watch_audio::sync_focus() && player->open({32, 2, 48000});
        if (ok) {
            if (alarm) {
                watch_audio::set_owner(AudioOwner::Bell, true);
                ok = watch_audio::sync_focus();
            }
            if (ok) ok = stream_tone(*player.operator->(), epoch, alarm);
            player->close();
        }
    }
    std::lock_guard lock(s_mu);
    if (alarm) watch_audio::set_owner(AudioOwner::Bell, false);
    else watch_audio::set_owner(AudioOwner::Timer, false);
    s_tone_busy = false;
    if (!s_ringing) watch_audio::set_owner(AudioOwner::Alarm, false);
    else if (s_tone_pending) start_tone_locked(true);
    else if (!ok) s_tone_pending = true; // retry on next tick, never spin on a failing DAC
}

void start_tone_locked(bool alarm)
{
    if (s_tone_busy) return;
    if (!alarm) watch_audio::set_owner(AudioOwner::Timer, true);
    s_tone_busy = watch_tasks::start_detached(tone_worker, "alert_tone", 16384, alarm ? &s_ringing : nullptr,
                                            6, 1) == pdPASS;
    if (!s_tone_busy && !alarm) watch_audio::set_owner(AudioOwner::Timer, false);
}

void stop_alarm_locked()
{
    s_ringing = s_tone_pending = false;
    ++s_tone_epoch;
    if (!s_tone_busy) watch_audio::set_owner(AudioOwner::Alarm, false);
}

lv_obj_t *s_ring_overlay = nullptr;
bool s_ring_was_emote = false;

int minutes_until_alarm(const AlarmItem &a, const struct tm &tm_now)
{
    const int cur_min_of_day = tm_now.tm_hour * 60 + tm_now.tm_min;
    const int target_min_of_day = static_cast<int>(a.hour) * 60 + static_cast<int>(a.minute);

    if (a.repeat_mask == 0) {
        int diff = target_min_of_day - cur_min_of_day;
        if (diff <= 0) {
            diff += 24 * 60;
        }
        return diff;
    }

    for (int day_offset = 0; day_offset <= 7; ++day_offset) {
        const int wday = (tm_now.tm_wday + day_offset) % 7;
        if ((a.repeat_mask & (1u << wday)) == 0) {
            continue;
        }
        const int diff = day_offset * 24 * 60 + (target_min_of_day - cur_min_of_day);
        if (diff > 0) {
            return diff;
        }
    }
    return 24 * 60;
}

bool is_clock_valid(const struct tm &tm_now)
{
    return (tm_now.tm_year + 1900) >= 2024;
}

} // namespace

std::string format_repeat_mask(uint8_t mask)
{
    if (mask == 0x00) return "仅一次";
    if (mask == 0x7F) return "每天";
    if (mask == 0x3E) return "工作日";
    if (mask == 0x41) return "周末";
    static const char *kDays[7] = {"日", "一", "二", "三", "四", "五", "六"};
    std::string out = "周";
    for (int i = 1; i <= 7; ++i) {
        const int bit = i % 7;
        if (mask & (1u << bit)) {
            out += kDays[bit];
        }
    }
    return out;
}

AlarmManager &AlarmManager::get_instance()
{
    static AlarmManager inst;
    return inst;
}

void AlarmManager::init()
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_initialized) {
            return;
        }
        s_initialized = true;
    }

    load_from_nvs();

    esp_timer_create_args_t args{};
    args.callback = [](void *arg) {
        static_cast<AlarmManager *>(arg)->check_tick();
    };
    args.arg = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "alarm_1hz";
    if (esp_timer_create(&args, &s_tick_timer) == ESP_OK && s_tick_timer != nullptr) {
        esp_timer_start_periodic(s_tick_timer, 1000000ULL);
    }
    ESP_LOGI(TAG, "AlarmManager initialized (%u alarms loaded)", static_cast<unsigned>(s_alarms.size()));
}

void AlarmManager::prepare_sound()
{
    (void)watch_config::run_on_internal_stack([] {
        // Remove obsolete XiaoZhi digit/activation voice clips on OTA-upgraded watches.
        remove("/littlefs/xiaozhi/activation.mp3");
        for (int i = 0; i <= 9; ++i) {
            char legacy[40];
            std::snprintf(legacy, sizeof(legacy), "/littlefs/xiaozhi/%d.mp3", i);
            remove(legacy);
        }

        return true;
    });
}

void AlarmManager::play_timer_tone()
{
    std::lock_guard lock(s_mu);
    if (s_ringing || s_tone_busy || !can_beep()) return;
    start_tone_locked(false);
}

void AlarmManager::load_from_nvs()
{
    ScheduleBlob state{};
    state.last_fired_min = -1;
    const bool loaded = watch_config::run_on_internal_stack([&state]() {
        nvs_handle_t h;
        if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return false;
        size_t len = sizeof(state);
        auto err = nvs_get_blob(h, "schedule_v2", &state, &len);
        bool valid = err == ESP_OK && len == sizeof(state);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            len = sizeof(state.alarms);
            valid = nvs_get_blob(h, kNvsBlobKey, &state.alarms, &len) == ESP_OK && len == sizeof(state.alarms);
        }
        nvs_close(h);
        return valid && state.alarms.magic == kBlobMagic;
    });
    if (!loaded) return;
    std::lock_guard<std::mutex> lock(s_mu);
    for (size_t i = 0; i < std::min<size_t>(state.alarms.count, kMaxAlarms); ++i) {
        const auto &p = state.alarms.items[i];
        if (p.id && p.hour < 24 && p.minute < 60) s_alarms.push_back(unpack_alarm(p));
    }
    for (size_t i = 0; i < std::min<size_t>(state.due_count, kMaxAlarms + 1); ++i)
        s_due.push_back(unpack_alarm(state.due[i]));
    s_last_fired_epoch_min = state.last_fired_min;
    s_snooze_target_epoch_sec = state.snooze_at;
    if (state.snooze_at) s_snooze_item = unpack_alarm(state.snooze);
}

bool AlarmManager::save_to_nvs_locked()
{
    ScheduleBlob state{};
    state.alarms.magic = kBlobMagic;
    state.alarms.count = s_alarms.size();
    for (size_t i = 0; i < s_alarms.size(); ++i) state.alarms.items[i] = pack_alarm(s_alarms[i]);
    if (s_due.size() > kMaxAlarms + 1) return false;
    state.due_count = s_due.size();
    for (size_t i = 0; i < s_due.size(); ++i) state.due[i] = pack_alarm(s_due[i]);
    state.last_fired_min = s_last_fired_epoch_min;
    state.snooze_at = s_snooze_target_epoch_sec;
    state.snooze = pack_alarm(s_snooze_item);
    return watch_config::run_on_internal_stack([&state]() {
        nvs_handle_t h;
        if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return false;
        const auto e1 = nvs_set_blob(h, "schedule_v2", &state, sizeof(state));
        const esp_err_t e2 = (e1 == ESP_OK) ? nvs_commit(h) : e1;
        nvs_close(h);
        return e2 == ESP_OK;
    });
}

std::vector<AlarmItem> AlarmManager::list_alarms() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_alarms;
}

uint8_t AlarmManager::upsert_alarm(AlarmItem item)
{
    item.hour = static_cast<uint8_t>(std::clamp<int>(item.hour, 0, 23));
    item.minute = static_cast<uint8_t>(std::clamp<int>(item.minute, 0, 59));
    item.repeat_mask &= 0x7F;
    if (item.label.empty()) {
        item.label = "闹钟";
    } else if (item.label.size() > 24) {
        size_t lim = 24;
        while (lim > 0 && (static_cast<unsigned char>(item.label[lim]) & 0xC0) == 0x80) {
            --lim;
        }
        item.label.resize(lim);
        if (item.label.empty()) item.label = "闹钟";
    }

    std::lock_guard<std::mutex> lock(s_mu);
    if (item.id != 0) {
        for (auto &existing : s_alarms) {
            if (existing.id == item.id) {
                const auto previous = existing;
                existing = item;
                if (!save_to_nvs_locked()) {
                    existing = previous;
                    return 0;
                }
                return existing.id;
            }
        }
        return 0;
    }
    if (s_alarms.size() >= kMaxAlarms) {
        return 0;
    }
    uint8_t next_id = 1;
    while (next_id <= 200) {
        bool used = false;
        for (const auto &a : s_alarms) {
            if (a.id == next_id) {
                used = true;
                break;
            }
        }
        if (!used && std::none_of(s_due.begin(), s_due.end(), [next_id](const AlarmItem &a) {
            return a.id == next_id;
        }) && (!s_snooze_target_epoch_sec || s_snooze_item.id != next_id)) break;
        ++next_id;
    }
    item.id = next_id;
    const auto previous = s_alarms;
    s_alarms.push_back(item);
    std::sort(s_alarms.begin(), s_alarms.end(), [](const AlarmItem &x, const AlarmItem &y) {
        return (x.hour * 60 + x.minute) < (y.hour * 60 + y.minute);
    });
    if (!save_to_nvs_locked()) {
        s_alarms = previous;
        return 0;
    }
    return item.id;
}

bool AlarmManager::set_enabled(uint8_t id, bool enabled)
{
    std::lock_guard<std::mutex> lock(s_mu);
    for (auto &a : s_alarms) {
        if (a.id == id) {
            if (a.enabled != enabled) {
                const bool previous = a.enabled;
                a.enabled = enabled;
                if (!save_to_nvs_locked()) {
                    a.enabled = previous;
                    return false;
                }
            }
            return true;
        }
    }
    return false;
}

bool AlarmManager::remove_alarm(uint8_t id)
{
    std::lock_guard<std::mutex> lock(s_mu);
    const auto previous = s_alarms;
    const auto it = std::remove_if(s_alarms.begin(), s_alarms.end(), [id](const AlarmItem &a) {
        return a.id == id;
    });
    if (it == s_alarms.end()) {
        return false;
    }
    s_alarms.erase(it, s_alarms.end());
    if (!save_to_nvs_locked()) {
        s_alarms = previous;
        return false;
    }
    return true;
}

std::vector<UpcomingAlarm> AlarmManager::upcoming_alarms(int within_minutes) const
{
    std::vector<UpcomingAlarm> out;
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);
    if (!is_clock_valid(tm_now)) {
        return out;
    }

    std::lock_guard<std::mutex> lock(s_mu);
    if (s_snooze_target_epoch_sec > static_cast<int64_t>(now)) {
        const int mins = static_cast<int>((s_snooze_target_epoch_sec - static_cast<int64_t>(now) + 59) / 60);
        if (mins <= within_minutes) {
            out.push_back(UpcomingAlarm{s_snooze_item, mins, true});
        }
    }
    for (const auto &a : s_alarms) {
        if (!a.enabled) continue;
        const int mins = minutes_until_alarm(a, tm_now);
        if (mins <= within_minutes) {
            out.push_back(UpcomingAlarm{a, mins, false});
        }
    }
    std::sort(out.begin(), out.end(), [](const UpcomingAlarm &x, const UpcomingAlarm &y) {
        return x.minutes_until < y.minutes_until;
    });
    return out;
}

std::optional<UpcomingAlarm> AlarmManager::nearest_alarm() const
{
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);
    const bool valid_time = is_clock_valid(tm_now);

    std::lock_guard<std::mutex> lock(s_mu);
    std::optional<UpcomingAlarm> best;
    if (valid_time && s_snooze_target_epoch_sec > static_cast<int64_t>(now)) {
        const int mins = static_cast<int>((s_snooze_target_epoch_sec - static_cast<int64_t>(now) + 59) / 60);
        best = UpcomingAlarm{s_snooze_item, mins, true};
    }
    for (const auto &a : s_alarms) {
        if (!a.enabled) continue;
        const int mins = valid_time ? minutes_until_alarm(a, tm_now) : (a.hour * 60 + a.minute);
        if (!best.has_value() || mins < best->minutes_until) {
            best = UpcomingAlarm{a, mins, false};
        }
    }
    return best;
}

void AlarmManager::check_tick()
{
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);
    if (!is_clock_valid(tm_now)) {
        return;
    }

    AlarmItem fired{};
    bool should_fire = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_ringing && s_tone_pending && !s_tone_busy) start_tone_locked(true);
        const int64_t minute = static_cast<int64_t>(now) / 60;
        const auto previous_minute = s_last_fired_epoch_min;
        const auto previous_snooze = s_snooze_target_epoch_sec;
        const auto previous_count = s_due.size();
        std::array<bool, kMaxAlarms> disabled{};
        if (minute != previous_minute) {
            bool full = false;
            for (size_t i = 0; i < s_alarms.size(); ++i) {
                auto &alarm = s_alarms[i];
                if (!alarm.enabled || alarm.hour != tm_now.tm_hour || alarm.minute != tm_now.tm_min) continue;
                if (alarm.repeat_mask && !(alarm.repeat_mask & (1u << tm_now.tm_wday))) continue;
                const bool queued = std::any_of(s_due.begin(), s_due.end(), [&](const AlarmItem &a) {
                    return a.id == alarm.id;
                });
                if (!queued && s_due.size() >= kMaxAlarms + 1) { full = true; continue; }
                if (!queued) s_due.push_back(alarm);
                if (!alarm.repeat_mask) {
                    alarm.enabled = false;
                    disabled[i] = true;
                }
            }
            if (!full) s_last_fired_epoch_min = minute;
        }
        if (previous_snooze > 0 && now >= previous_snooze && s_due.size() < kMaxAlarms + 1) {
            s_due.push_back(s_snooze_item);
            s_snooze_target_epoch_sec = 0;
        }
        if ((s_due.size() != previous_count || previous_snooze != s_snooze_target_epoch_sec ||
             std::any_of(disabled.begin(), disabled.end(), [](bool flag) { return flag; })) &&
            !save_to_nvs_locked()) {
            s_due.resize(previous_count);
            s_snooze_target_epoch_sec = previous_snooze;
            s_last_fired_epoch_min = previous_minute;
            for (size_t i = 0; i < s_alarms.size(); ++i) if (disabled[i]) s_alarms[i].enabled = true;
        }
        if (!s_ringing && !s_due.empty()) {
            fired = s_due.front();
            should_fire = true;
        }
    }

    if (should_fire) {
        trigger_alarm_ring(fired);
    }
}

void AlarmManager::trigger_alarm_ring(const AlarmItem &item)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_ringing = s_tone_pending = true;
        ++s_tone_epoch;
        watch_audio::set_owner(AudioOwner::Alarm, true);
        start_tone_locked(true);
        s_ringing_item = item;
    }
    ESP_LOGI(TAG, "Alarm ringing: %02u:%02u (%s)", item.hour, item.minute, item.label.c_str());

    status_led::set(status_led::Source::AlarmRinging, true);
    Display::get_instance().wake_screen("alarm");
    show_ring_overlay(item);
}

void AlarmManager::show_ring_overlay(const AlarmItem &item)
{
    Display::get_instance().send_display_task([this, item]() {
        hide_ring_overlay();

        s_ring_was_emote = (Display::get_instance().current_screen_name() ==
                            BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
        if (s_ring_was_emote) {
            Display::get_instance().force_lvgl_overlay(true);
        }

        lv_obj_t *top = lv_layer_top();
        if (top == nullptr) return;

        s_ring_overlay = lv_obj_create(top);
        lv_obj_remove_style_all(s_ring_overlay);
        lv_obj_set_size(s_ring_overlay, 360, 360);
        lv_obj_set_pos(s_ring_overlay, 0, 0);
        lv_obj_set_style_bg_color(s_ring_overlay, lv_color_hex(0x0B1421), 0);
        lv_obj_set_style_bg_opa(s_ring_overlay, LV_OPA_COVER, 0);
        lv_obj_add_flag(s_ring_overlay, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_ring_overlay, LV_OBJ_FLAG_SCROLLABLE);
        constexpr uint32_t amber = 0xF5BA64;

        lv_obj_t *ico = lv_label_create(s_ring_overlay);
        lv_obj_set_style_text_font(ico, &font_icons_28, 0);
        lv_obj_set_style_text_color(ico, lv_color_hex(amber), 0);
        lv_label_set_text(ico, WI_CLOCK);
        lv_obj_align(ico, LV_ALIGN_TOP_MID, 0, 63);

        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%02u:%02u", item.hour, item.minute);
        lv_obj_t *time_lbl = lv_label_create(s_ring_overlay);
        lv_obj_set_style_text_font(time_lbl, &font_ui_28, 0);
        lv_obj_set_style_text_color(time_lbl, lv_color_hex(0xF7F4ED), 0);
        lv_label_set_text(time_lbl, tbuf);
        lv_obj_align(time_lbl, LV_ALIGN_TOP_MID, 0, 105);

        lv_obj_t *name_lbl = lv_label_create(s_ring_overlay);
        lv_obj_set_style_text_font(name_lbl, &font_ui_20, 0);
        lv_obj_set_style_text_color(name_lbl, lv_color_hex(0xA8B7CB), 0);
        lv_obj_set_width(name_lbl, 226);
        lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(name_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(name_lbl, item.label.c_str());
        lv_obj_align(name_lbl, LV_ALIGN_TOP_MID, 0, 153);

        auto make_ring_btn = [&](int x, const char *txt, uint32_t bg, uint32_t fg, lv_event_cb_t cb) {
            lv_obj_t *btn = lv_obj_create(s_ring_overlay);
            watch_ui::style_card(btn, bg, 26, watch_ui::blueos::C_GLASS_RIM);
            watch_ui::attach_press_style(btn, watch_ui::blueos::C_GLASS_PRESS);
            lv_obj_set_size(btn, 112, 50);
            lv_obj_set_pos(btn, x, 225);
            lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, this);
            lv_obj_t *l = lv_label_create(btn);
            lv_obj_set_style_text_font(l, &font_ui_20, 0);
            lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
            lv_label_set_text(l, txt);
            lv_obj_center(l);
        };

        make_ring_btn(62, "稍后 5 分", 0x253249, 0xF7F4ED, [](lv_event_t *e) {
            static_cast<AlarmManager *>(lv_event_get_user_data(e))->snooze_ringing(5);
        });
        make_ring_btn(186, "关闭", amber, 0x0B1421, [](lv_event_t *e) {
            static_cast<AlarmManager *>(lv_event_get_user_data(e))->dismiss_ringing();
        });
        lv_obj_invalidate(s_ring_overlay);
    });
}

void AlarmManager::hide_ring_overlay()
{
    if (s_ring_overlay != nullptr) {
        lv_obj_delete(s_ring_overlay);
        s_ring_overlay = nullptr;
    }
    if (s_ring_was_emote) {
        s_ring_was_emote = false;
        Display::get_instance().force_lvgl_overlay(false);
    }
}

bool AlarmManager::is_ringing() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_ringing;
}

std::optional<AlarmItem> AlarmManager::ringing_alarm() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (!s_ringing) return std::nullopt;
    return s_ringing_item;
}

bool AlarmManager::dismiss_ringing()
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!s_ringing) return false;
        s_due.erase(s_due.begin());
        if (!save_to_nvs_locked()) {
            s_due.insert(s_due.begin(), s_ringing_item);
            return false;
        }
        stop_alarm_locked();
    }
    status_led::set(status_led::Source::AlarmRinging, false);
    Display::get_instance().send_display_task([this]() {
        hide_ring_overlay();
    });
    return true;
}

bool AlarmManager::snooze_ringing(int snooze_minutes)
{
    AlarmItem item{};
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!s_ringing) return false;
        item = s_ringing_item;
        const auto previous_time = s_snooze_target_epoch_sec;
        const auto previous_item = s_snooze_item;
        const time_t now = std::time(nullptr);
        s_snooze_target_epoch_sec = static_cast<int64_t>(now) + static_cast<int64_t>(snooze_minutes) * 60LL;
        time_t snooze_t = static_cast<time_t>(s_snooze_target_epoch_sec);
        struct tm tm_s{};
        localtime_r(&snooze_t, &tm_s);
        item.hour = static_cast<uint8_t>(tm_s.tm_hour);
        item.minute = static_cast<uint8_t>(tm_s.tm_min);
        s_snooze_item = item;
        s_due.erase(s_due.begin());
        if (!save_to_nvs_locked()) {
            s_due.insert(s_due.begin(), s_ringing_item);
            s_snooze_item = previous_item;
            s_snooze_target_epoch_sec = previous_time;
            return false;
        }
        stop_alarm_locked();
    }
    status_led::set(status_led::Source::AlarmRinging, false);
    Display::get_instance().send_display_task([this]() {
        hide_ring_overlay();
    });
    return true;
}

uint32_t AlarmManager::push_notification(const std::string &title, const std::string &body, const std::string &source)
{
    std::unique_lock<std::mutex> lock(s_mu);
    NotificationItem n{};
    n.id = s_next_notify_id++;
    n.title = title.empty() ? "通知" : title;
    n.body = body;
    n.source = source.empty() ? "系统" : source;
    n.created_us = esp_timer_get_time();
    const bool announcement = n.source == "云端公告" && n.title.starts_with("公告：");
    const auto trim_utf8 = [](std::string &text, size_t limit) {
        if (text.size() <= limit) return;
        while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xC0) == 0x80) --limit;
        text.resize(limit);
    };
    // Match the server's character limits, including the "公告：" prefix.
    trim_utf8(n.title, announcement ? (36 + 3) * 4 : 48);
    trim_utf8(n.body, announcement ? 180 * 4 : 120);
    s_notifications.insert(s_notifications.begin(), std::move(n));
    if (s_notifications.size() > kMaxNotifications) {
        s_notifications.resize(kMaxNotifications);
    }
    const auto id = s_notifications.front().id;
    auto notify = s_new_notice;
    lock.unlock();
    if (notify) notify();
    return id;
}

void AlarmManager::set_notification_callback(void (*callback)())
{
    std::lock_guard lock(s_mu);
    s_new_notice = callback;
}

std::optional<NotificationItem> AlarmManager::recent_notification() const
{
    std::lock_guard lock(s_mu);
    if (s_notifications.empty() || esp_timer_get_time() - s_notifications.front().created_us >= 8000000)
        return std::nullopt;
    return s_notifications.front();
}

std::vector<NotificationItem> AlarmManager::list_notifications() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_notifications;
}

bool AlarmManager::dismiss_notification(uint32_t id)
{
    std::lock_guard<std::mutex> lock(s_mu);
    const auto it = std::remove_if(s_notifications.begin(), s_notifications.end(), [id](const NotificationItem &n) {
        return n.id == id;
    });
    if (it == s_notifications.end()) return false;
    s_notifications.erase(it, s_notifications.end());
    return true;
}

void AlarmManager::clear_notifications()
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_notifications.clear();
}

size_t AlarmManager::unread_count() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_notifications.size();
}

void AlarmManager::update_activity(const std::string &key, const std::string &title,
                                   const std::string &detail, int percent, int speed_kbps)
{
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(s_mu);
    const int64_t now = esp_timer_get_time();
    for (auto &act : s_activities) {
        if (act.key == key) {
            act.title = title;
            act.detail = detail;
            act.percent = percent < 0 ? -1 : std::clamp(percent, 0, 100);
            act.speed_kbps = std::max(0, speed_kbps);
            act.updated_us = now;
            return;
        }
    }
    ActivityProgress act{};
    act.key = key;
    act.title = title;
    act.detail = detail;
    act.percent = percent < 0 ? -1 : std::clamp(percent, 0, 100);
    act.speed_kbps = std::max(0, speed_kbps);
    act.updated_us = now;
    s_activities.insert(s_activities.begin(), std::move(act));
    if (s_activities.size() > 6) {
        s_activities.resize(6);
    }
}

void AlarmManager::finish_activity(const std::string &key)
{
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(s_mu);
    s_activities.erase(
        std::remove_if(s_activities.begin(), s_activities.end(),
                       [&key](const ActivityProgress &a) { return a.key == key; }),
        s_activities.end());
}

std::vector<ActivityProgress> AlarmManager::list_activities() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    const int64_t now = esp_timer_get_time();
    s_activities.erase(
        std::remove_if(s_activities.begin(), s_activities.end(),
                       [now](const ActivityProgress &a) { return now - a.updated_us > 12000000LL; }),
        s_activities.end());
    return s_activities;
}

} // namespace watch_alarm
