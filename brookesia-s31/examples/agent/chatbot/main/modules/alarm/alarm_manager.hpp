/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace watch_alarm {

constexpr size_t kMaxAlarms = 6;
constexpr int kUpcomingWindowMin = 30;

/* repeat_mask bit layout matches struct tm::tm_wday: bit 0=Sun, 1=Mon, ..., 6=Sat.
 * 0x00 = one-shot, 0x7F = every day, 0x3E = weekdays (Mon-Fri), 0x41 = weekend (Sat-Sun). */
struct AlarmItem {
    uint8_t id = 0;
    uint8_t hour = 7;
    uint8_t minute = 30;
    uint8_t repeat_mask = 0;
    bool enabled = true;
    std::string label = "闹钟";
};

struct UpcomingAlarm {
    AlarmItem item;
    int minutes_until = 0;
    bool is_snooze = false;
};

struct NotificationItem {
    uint32_t id = 0;
    std::string title;
    std::string body;
    std::string source; /* "系统", "小智", "网页", "计时器", "传输", etc. */
    int64_t created_us = 0;
};

struct ActivityProgress {
    std::string key;    /* Unique channel: "usb_xfer", "lan_xfer", "cloud_xfer", "music_dl", "ota_dl", "cam_rec" */
    std::string title;  /* Short header: e.g. "USB 上传", "局域网下载", "云端上传", "音乐下载" */
    std::string detail; /* Filename / bytes / state */
    int percent = -1;   /* 0..100, or -1 for indeterminate */
    int speed_kbps = 0; /* >0 shows "xxx KB/s" */
    int64_t updated_us = 0;
};

std::string format_repeat_mask(uint8_t mask);

class AlarmManager {
public:
    static AlarmManager &get_instance();

    /* Initialize NVS state and start the 1 Hz alarm check timer. Safe to call once at boot. */
    void init();
    void prepare_sound();
    void play_timer_tone();

    std::vector<AlarmItem> list_alarms() const;
    /* Add or update an alarm. Returns assigned alarm id (>0) or 0 on failure (full). */
    uint8_t upsert_alarm(AlarmItem item);
    bool set_enabled(uint8_t id, bool enabled);
    bool remove_alarm(uint8_t id);

    /* Returns alarms scheduled to ring within `within_minutes` (default 30 min) for Notification Center. */
    std::vector<UpcomingAlarm> upcoming_alarms(int within_minutes = kUpcomingWindowMin) const;
    /* Returns the single soonest enabled alarm (regardless of 30-min window) for Minus-One Screen. */
    std::optional<UpcomingAlarm> nearest_alarm() const;

    bool is_ringing() const;
    std::optional<AlarmItem> ringing_alarm() const;
    bool dismiss_ringing();
    bool snooze_ringing(int snooze_minutes = 5);

    /* General watch notifications (Web Console push, timer finished, system alerts). */
    uint32_t push_notification(const std::string &title, const std::string &body, const std::string &source = "系统");
    std::vector<NotificationItem> list_notifications() const;
    std::optional<NotificationItem> recent_notification() const;
    void set_notification_callback(void (*callback)());
    bool dismiss_notification(uint32_t id);
    void clear_notifications();
    size_t unread_count() const;

    /* Live ongoing progress cards in Notification Center (USB/LAN/Cloud transfers, music/OTA download, recording). */
    void update_activity(const std::string &key, const std::string &title, const std::string &detail,
                         int percent, int speed_kbps = 0);
    void finish_activity(const std::string &key);
    std::vector<ActivityProgress> list_activities() const;

private:
    AlarmManager() = default;
    void load_from_nvs();
    bool save_to_nvs_locked();
    void check_tick();
    void trigger_alarm_ring(const AlarmItem &item);
    void show_ring_overlay(const AlarmItem &item);
    void hide_ring_overlay();
};

} // namespace watch_alarm
