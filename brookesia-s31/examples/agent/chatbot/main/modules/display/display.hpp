/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "lvgl.h"
#include "brookesia/lib_utils/task_scheduler.hpp"
#include "brookesia/lib_utils/state_machine.hpp"
#include "brookesia/service_manager.hpp"
#include "brookesia/service_helper/media/display.hpp"
#include "screens/common.hpp"

class ScreenSettings;
class ScreenLauncher;
class ScreenCamera;
class ScreenAlbum;
class ScreenControlCenter;
class ScreenNotifications;
class ScreenMinusOne;
class ScreenAlarm;
class ScreenWeather;
class ScreenMusic;
namespace media { struct TrackItem; }
class ScreenFiles;
class ScreenStopwatch;
class ScreenTimer;
class ScreenGame;
class ScreenMemo;
class ScreenWoodfish;
class ScreenNetease;
class ScreenDoodleMail;
class ScreenAbout;

class Display {
    friend class ScreenLauncher;
    friend class ScreenCamera;
    friend class ScreenAlbum;
    friend class ScreenControlCenter;
    friend class ScreenNotifications;
    friend class ScreenMinusOne;
    friend class ScreenAlarm;
    friend class ScreenWeather;
    friend class ScreenMusic;
    friend class ScreenFiles;
    friend class ScreenStopwatch;
    friend class ScreenTimer;
    friend class ScreenGame;
    friend class ScreenMemo;
    friend class ScreenWoodfish;
    friend class ScreenNetease;
    friend class ScreenDoodleMail;
    friend class ScreenAbout;

public:
    friend class ScreenEmote;
    friend class ScreenSettings;
    friend class ScreenWifi;
    friend class ScreenWifiList;

    static constexpr const char *TASK_GROUP_NAME = "Display";

    using GestureDirection = esp_brookesia::service::helper::Display::TouchGestureDirection;
    using GestureArea = esp_brookesia::service::helper::Display::TouchGestureArea;
    using GestureEventType = esp_brookesia::service::helper::Display::TouchGestureEventType;
    using GestureData = esp_brookesia::service::helper::Display::TouchGestureConfig;
    using GestureInfo = esp_brookesia::service::helper::Display::TouchGestureInfo;

    static Display &get_instance()
    {
        static Display instance;
        return instance;
    }

    struct Config {
        std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler;
        GestureData gesture_data{};
        bool factory_components_present = true;
    };

    bool prepare_startup();
    bool start(const Config &config);

    struct PendingWifiInfo {
        std::string ssid;
        bool is_connected = false;
        bool is_saved = false;
        bool locked = true;
        int rssi = 0;
    };

    /* Open the Wi-Fi password editor for a specific AP (used by the AP list). */
    void open_wifi_editor(const std::string &ssid);
    std::string take_pending_ssid();
    void open_wifi_info(const std::string &ssid);
    void open_wifi_info(const PendingWifiInfo &info);
    std::string take_pending_info_ssid();
    PendingWifiInfo take_pending_wifi_info();
    void open_bluetooth_settings_direct();
    void open_cloud_bind_direct();
    void open_monitor_settings();
    bool show_video();
    bool show_emote();
    const std::string &output_name() const
    {
        return display_output_name_;
    }
    uint32_t output_id() const
    {
        return display_output_id_;
    }
    uint32_t width() const
    {
        return display_width_;
    }
    uint32_t height() const
    {
        return display_height_;
    }
    struct TimerSnapshot {
        bool is_countdown = false;
        bool is_pomodoro = false;
        bool is_break = false;
        uint8_t round = 1;
        bool running = false;
        bool finished = false;
        uint64_t remaining_ms = 0;
        uint64_t target_ms = 0;
    };

    bool send_display_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task);
    bool send_storage_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task);
    bool refresh_storage_screens(bool media_saved = false);
    bool post_backend_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task);
    bool trigger_ui_action(const std::string &action);
    enum class RevealTarget { Page, InPlace };
    void reveal_from(lv_obj_t *anchor, std::function<void()> open, uint32_t duration_ms = 155,
                     RevealTarget target = RevealTarget::Page);
    void reveal_action(lv_event_t *event, DisplayAction action);
    void reveal_island(DisplayAction action, bool programmatic = false, bool keep_agent_awake = false,
                       std::function<void()> on_open = {});
    bool open_app(const std::string &app_id, std::string &active_app, std::string &error, bool keep_agent_awake = false,
                  std::function<void()> on_open = {}, bool from_mcp = false);
    void show_music_player(bool bluetooth);
    bool run_netease(std::function<void(ScreenNetease &)> action, bool from_mcp = false);
    bool strike_woodfish();
    bool show_captured_photo(std::shared_ptr<uint16_t> pixels);
    void show_music_search(std::string query, const media::TrackItem *track, std::string error);
    void open_notifications_for_alert();
    void notify_notifications_lyric();
    void on_doodle_arrived(uint64_t letter_id, bool silent);
    void on_doodle_sent(uint64_t local_id, bool ok);
    void on_doodle_list_changed();
    void open_doodle_mail_direct(uint64_t replay_id, bool compose);
    void show_camera_status(const std::string &text, uint32_t auto_hide_ms = 0);
    /* True while user is touching, dragging, settling, or recently scrolled (decor anims yield). */
    bool is_interaction_busy() const;
    /* True while active scroll/inertia or follow-drag is in motion (heavy flush copies yield). */
    bool is_scroll_or_drag_active() const;
    void notify_status_changed_for_snapshots();
    void force_lvgl_overlay(bool enable);
    void note_activity();
    void wake_screen(const char *reason = nullptr);
    bool is_screen_sleeping() const { return screen_sleeping_.load(std::memory_order_acquire); }
    void return_to_emote_for_voice(bool from_any_screen = false);
    bool request_lan_pairing_prompt();
    bool booting() const { return boot_splash_active_.load() || boot_handoff_pending_.load() || factory_warning_pending_.load(); }
    void open_binding_or_update(bool binding);
    struct StopwatchSnapshot {
        bool running = false;
        uint64_t elapsed_ms = 0;
        uint32_t lap_count = 0;
    };

    TimerSnapshot timer_snapshot() const;
    bool control_timer(const std::string &action, uint32_t seconds);
    StopwatchSnapshot stopwatch_snapshot() const;
    bool control_stopwatch(const std::string &action);
    bool open_wheel_with_options(const std::string &title, const std::string &options_pipe, bool auto_spin = false);
    void refresh_wheel_ui();
    void refresh_camera_voice_ui();
    bool like_netease_current(std::string &title_out, bool &already_liked_out, std::string &error_out);
    std::string current_screen_name() const;

    void notify_scroll_activity();
    bool is_click_allowed() const;

    /* Follow-the-finger transitions (emote <-> control center / launcher). The target page is
       shown as soon as the drag passes a small dead zone; its content then tracks the finger 1:1
       and the release decides commit or cancel. */
    bool is_follow_drag() const { return follow_active_.load(std::memory_order_acquire); }
    int follow_offset() const { return follow_offset_.load(std::memory_order_acquire); }

private:
    enum class DrawSource : uint8_t {
        Lvgl,
        Emote,
        Video,
    };

    Display() = default;
    ~Display() = default;

    Display(const Display &) = delete;
    Display(Display &&) = delete;
    Display &operator=(const Display &) = delete;
    Display &operator=(Display &&) = delete;

    bool start_lvgl_display_source();
    bool start_display_service();
    bool start_expression_emote_assets();
    bool start_gesture();
    void stop_gesture();

    void install_indev_input_guard();
    void install_perf_probe();
    void begin_transition_sample(bool launcher, bool exiting);
    void end_transition_sample(bool launcher, bool exiting);
    void cancel_transition_sample(bool launcher);
    void record_transition_frame(int64_t now_us);

    struct TransitionSample {
        int64_t start_us = 0;
        int64_t last_frame_us = 0;
        uint32_t frames = 0;
        uint32_t gaps_over_50ms = 0;
        bool launcher = false;
        bool exiting = false;
        std::array<uint32_t, 64> gaps_us{};
        size_t gap_count = 0;
    } transition_sample_;
    void lock_input_for_ms(uint32_t duration_ms);
    bool is_input_locked() const;
    static void wrapped_indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data);

    bool set_active_source_role(DrawSource source, std::function<void()> on_ready = {});
    void cancel_pointer_press();
    void handle_gesture(const GestureInfo &info);
    void queue_gesture(const GestureInfo &info);
    bool send_camera_task(esp_brookesia::lib_utils::TaskScheduler::OnceTask &&task, int delay_ms = 0);

    bool start_ui_state_machine();
    void start_boot_splash();
    bool start_canvas_boot_splash();
    bool light_first_frame();
    void update_canvas_boot_splash();
    void remove_boot_splash();
    void finish_boot_splash();
    void show_factory_warning();
    DisplayAction get_ui_action_from_gesture(const GestureInfo &info) const;

    std::shared_ptr<esp_brookesia::lib_utils::TaskScheduler> task_scheduler_;
    esp_brookesia::service::ServiceBinding display_service_binding_;
    esp_brookesia::service::ServiceBinding emote_service_binding_;

    std::string display_output_name_;
    uint32_t display_output_id_ = 0;
    uint32_t display_width_ = 0;
    uint32_t display_height_ = 0;

    GestureData gesture_data_{};
    esp_brookesia::lib_utils::connection gesture_event_connection_;
    struct GestureSample {
        GestureInfo info;
        int64_t received_us;
    };
    std::mutex gesture_queue_mutex_;
    std::shared_ptr<GestureSample> pending_gesture_move_;

    std::string pending_wifi_ssid_;
    PendingWifiInfo pending_wifi_info_{};
    std::unique_ptr<esp_brookesia::lib_utils::StateMachine> ui_state_machine_;
    bool gesture_consumed_ = true;
    bool gesture_moved_ = false;
    bool gesture_locked_at_press_ = false;
    int64_t gesture_sample_us_ = 0;
    std::atomic<int64_t> pending_touch_frame_us_{0};
    std::atomic<uint32_t> source_request_{0};
    std::atomic<bool> boot_splash_active_{false};
    std::atomic<bool> boot_handoff_pending_{false};
    std::atomic<bool> factory_warning_pending_{false};
    bool startup_prepared_ = false;
    bool boot_lvgl_active_ = false;
    bool boot_ui_ready_ = false;  // Access under the LVGL lock.
    bool expression_assets_ready_ = true;
    std::atomic<bool> boot_backlight_on_{false};
    std::atomic<uint8_t> deferred_post_boot_source_{static_cast<uint8_t>(DrawSource::Emote)};
    lv_obj_t *boot_overlay_ = nullptr;
    lv_obj_t *boot_stage_ = nullptr;
    struct BootFrames;
    BootFrames *boot_frames_ = nullptr;

    /* Post-transition touch suppression (LVGL pointer indev + gesture service). */
    lv_indev_t *pointer_indev_ = nullptr;
    lv_indev_read_cb_t orig_indev_read_cb_ = nullptr;
    std::atomic<int64_t> input_block_until_us_{0};
    lv_obj_t *reveal_overlay_ = nullptr;
    void launch_when_visible(uint32_t ticket, uint32_t started, DisplayAction action,
                             bool keep_awake, std::function<void()> on_open);
    bool island_sheet_ = false;
    bool island_opening_ = false;
    lv_area_t reveal_origin_{};
    lv_color_t reveal_color_{};
    std::function<void()> reveal_open_;
    lv_area_t island_origin_{};
    DisplayAction island_app_ = DisplayAction::Max;
    lv_image_dsc_t island_frame_{};
    bool reveal_waiting_ = false;
    lv_timer_t *reveal_commit_timer_ = nullptr;
    lv_timer_t *snapshot_bg_timer_ = nullptr;
    lv_timer_t *screen_sleep_timer_ = nullptr;
    std::atomic<int64_t> last_activity_us_{0};
    std::atomic<int64_t> wake_swallow_until_us_{0};
    std::atomic<bool> screen_sleeping_{false};
    std::atomic<bool> sleep_revoked_emote_{false};
    bool lvgl_refresh_paused_ = false;
    bool last_charging_state_ = false;
    bool charging_state_init_ = false;
    int64_t boot_finished_us_ = 0;
    uint32_t charge_notice_ = 0;
    uint8_t snapshot_poll_cursor_ = 0;
    uint8_t app_prewarm_cursor_ = 0;
    uint32_t app_prewarm_glyph_offset_ = 0;
    uint32_t app_prewarm_glyphs_ = 0;
    void start_snapshot_bg_timer();
    void check_auto_screen_sleep();
    void enter_screen_sleep();
    void set_lvgl_refresh_paused(bool paused);
    void commit_reveal();
    void clear_reveal(lv_obj_t *sheet);
    lv_area_t notification_entry_origin_{};
    std::string notification_motion_page_;
    std::string notification_motion_caller_;
    bool animate_caller_reveal(const lv_area_t &origin, bool from_emote, bool opening, std::function<void()> finished);
    std::atomic<int64_t> last_scroll_us_{0};
    bool wait_indev_release_ = false;
    bool press_from_lock_ = false;
    std::atomic<bool> pointer_pressed_{false};
    bool pointer_moved_ = false;
    bool press_braked_scroll_ = false;
    int pointer_travel_px_ = 0;
    lv_point_t pointer_press_point_{};
    lv_point_t pointer_last_point_{};

    /* Follow-the-finger drag state:
       0 = idle,
       1 = Emote->CC (up),            2 = Emote->Launcher (left),
       3 = CC->Emote (down),          4 = Launcher->Emote (right),
       5 = Emote->Notifications (dn), 6 = Notifications->Emote (up),
       7 = Emote->MinusOne (right),   8 = MinusOne->Emote (left). */
    std::atomic<int> follow_mode_{0};
    std::atomic<bool> follow_active_{false};
    int follow_start_pos_ = 0;
    std::atomic<int> follow_offset_{0};
    std::atomic<bool> follow_settling_{false};
    int64_t follow_settling_since_us_ = 0;
    void heal_stale_follow_settling();
    bool handle_follow_pressing(const GestureInfo &info);
    void handle_follow_release(const GestureInfo &info, bool interrupted = false);
    void apply_follow_offset(int offset);

    /* Settings owns sub pages (sound / display / about ...): a back gesture has
     * to close the sub page first, which only the screen itself can do. */
    std::shared_ptr<ScreenSettings> screen_settings_;
    std::shared_ptr<ScreenLauncher> screen_launcher_;
    std::shared_ptr<ScreenCamera> screen_camera_;
    std::shared_ptr<ScreenAlbum> screen_album_;
    std::shared_ptr<ScreenControlCenter> screen_control_center_;
    std::shared_ptr<ScreenNotifications> screen_notifications_;
    std::shared_ptr<ScreenMinusOne> screen_minus_one_;
    std::shared_ptr<ScreenAlarm> screen_alarm_;
    std::shared_ptr<ScreenWeather> screen_weather_;
    std::shared_ptr<ScreenMusic> screen_music_;
    std::shared_ptr<ScreenFiles> screen_files_;
    std::shared_ptr<ScreenStopwatch> screen_stopwatch_;
    std::shared_ptr<ScreenTimer> screen_timer_;
    std::shared_ptr<ScreenGame> screen_game_;
    std::shared_ptr<ScreenMemo> screen_memo_;
    std::shared_ptr<ScreenWoodfish> screen_woodfish_;
    std::shared_ptr<ScreenNetease> screen_netease_;
    std::shared_ptr<ScreenDoodleMail> screen_doodle_;
    std::shared_ptr<ScreenAbout> screen_about_;
    std::atomic<bool> suppress_next_agent_sleep_{false};
    /* Which page opened each shared sub-screen, so "back" returns to its caller. */
    std::string settings_entry_screen_;
    std::string wifi_list_entry_screen_;
    std::string album_entry_screen_;
    std::string alarm_entry_screen_;
    std::string weather_entry_screen_;
    std::string music_entry_screen_;
    std::string netease_entry_screen_;
    std::string timer_entry_screen_;
    std::string stopwatch_entry_screen_;
    std::string memo_entry_screen_;
    std::string doodle_entry_screen_;
};
