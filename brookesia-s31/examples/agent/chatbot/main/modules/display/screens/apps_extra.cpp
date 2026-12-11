/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "apps_extra.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/power/battery.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/storage/storage_manager.hpp"
#include "modules/web/web_console.hpp"

using namespace esp_brookesia;
using AudioHelper = service::helper::Audio;
using AudioPlaybackHelper = service::helper::AudioPlayback;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;

namespace {

inline lv_color_t col(uint32_t hex)
{
    return lv_color_hex(hex);
}

lv_obj_t *make_pill_btn(lv_obj_t *parent, int x, int y, int w, int h, const char *text,
                        uint32_t bg, const lv_font_t *font, lv_event_cb_t cb, void *user_data,
                        lv_obj_t **label_out = nullptr)
{
    lv_obj_t *btn = lv_obj_create(parent);
    watch_ui::style_card(btn, bg, h / 2, 0);
    watch_ui::attach_press_style(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, x, y);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    if (cb != nullptr) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, user_data);
    }
    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, col(watch_ui::C_TEXT), 0);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    if (label_out != nullptr) {
        *label_out = lbl;
    }
    return btn;
}

lv_obj_t *make_watch_header(lv_obj_t *parent, const char *title_str, lv_obj_t **back_btn_out = nullptr)
{
    /* Symmetrical round-screen header: 36x36 back button at (100, 26) and dead-center
     * title at TOP_MID (0, 32) share the exact horizontal centerline y=44 inside R_safe=172. */
    lv_obj_t *back = make_pill_btn(parent, 100, 26, 36, 36, WI_BACK, watch_ui::theme().surface, &font_icons, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    }, nullptr);
    if (back_btn_out) *back_btn_out = back;

    lv_obj_t *title = lv_label_create(parent);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(watch_ui::theme().text), 0);
    lv_label_set_text(title, title_str);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 32);
    return title;
}

}  // namespace

/* ============================================================================
 * ScreenTimer (Huawei Watch Style Dial Stopwatch & Countdown)
 * ========================================================================== */

namespace {
constexpr int kPresetsSec[] = {60, 180, 300, 600};
constexpr const char *kPresetNames[] = {"1分钟", "3分钟", "5分钟", "10分钟"};
struct PomoPreset {
    uint32_t focus_sec;
    uint32_t break_sec;
    const char *label;
};
constexpr PomoPreset kPomoPresets[] = {
    {25 * 60, 5 * 60,  "25/5 分钟"},
    {45 * 60, 10 * 60, "45/10 分钟"},
    {15 * 60, 3 * 60,  "15/3 分钟"},
};
constexpr uint32_t kPomoFocusColor = 0xFF6B4A;
}

extern void ai_agents_refresh_bt_emote_banner();

ScreenTimer::ScreenTimer()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Timer))
{
    init_screen_ = lv_screen_active();
    build_ui();
}

ScreenTimer::~ScreenTimer()
{
    cancel_alarm();
    stop_emote_sync_timer();
    if (emote_sync_timer_ != nullptr) {
        esp_timer_delete(emote_sync_timer_);
        emote_sync_timer_ = nullptr;
    }
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenTimer::build_ui()
{
    const auto &t = watch_ui::theme();
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    watch_ui::apply_screen_bg(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    /* Full-perimeter OrbitalRing maps countdown / stopwatch / pomodoro progress onto the watch rim */
    orbital_ring_.attach(panel_, 344, 4);

    /* Top solid 3-way segmented pill: 秒表 | 倒计 | 番茄 (196x34 @ y=44 -> r_corner=167.6 <= 172) */
    lv_obj_t *seg = lv_obj_create(panel_);
    watch_ui::style_card(seg, t.surface, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(seg, 196, 34);
    lv_obj_align(seg, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_style_pad_all(seg, 3, 0);
    lv_obj_set_style_pad_column(seg, 3, 0);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(seg, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    tab_sw_ = make_pill_btn(seg, 0, 0, 61, 28, "秒表", t.accent, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(Mode::Stopwatch);
    }, this);
    tab_cd_ = make_pill_btn(seg, 0, 0, 61, 28, "倒计", t.surface, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(Mode::Countdown);
    }, this);
    tab_pomo_ = make_pill_btn(seg, 0, 0, 61, 28, "番茄", t.surface, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(Mode::Pomodoro);
    }, this);

    time_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(time_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(time_label_, col(t.text), 0);
    lv_label_set_text(time_label_, "00:00.0");
    lv_obj_align(time_label_, LV_ALIGN_TOP_MID, 0, 118);

    sub_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(sub_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(sub_label_, col(t.text_sub), 0);
    lv_label_set_text(sub_label_, "准备就绪");
    lv_obj_align(sub_label_, LV_ALIGN_TOP_MID, 0, 162);

    preset_btn_ = make_pill_btn(panel_, 118, 196, 124, 34, "3分钟", t.surface, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->cycle_preset();
    }, this, &preset_label_);
    lv_obj_add_flag(preset_btn_, LV_OBJ_FLAG_HIDDEN);

    start_btn_ = make_pill_btn(panel_, 82, 252, 94, 44, "开始", t.accent, &font_ui_20, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->toggle_running();
    }, this, &start_label_);

    reset_btn_ = make_pill_btn(panel_, 186, 252, 92, 44, "重置", t.surface, &font_ui_20, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(self->mode_);
    }, this);
}

void ScreenTimer::destroy_ui()
{
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = arc_ = tab_sw_ = tab_cd_ = tab_pomo_ = time_label_ = sub_label_ = preset_btn_ = preset_label_ = start_btn_ = start_label_ = reset_btn_ = nullptr;
}

void ScreenTimer::start_emote_sync_timer()
{
    if (emote_sync_timer_ == nullptr) {
        esp_timer_create_args_t args{};
        args.callback = [](void *) {
            if (Display::get_instance().current_screen_name() == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
                ai_agents_refresh_bt_emote_banner();
            }
        };
        args.name = "timer_emote";
        if (esp_timer_create(&args, &emote_sync_timer_) != ESP_OK) {
            emote_sync_timer_ = nullptr;
            return;
        }
    }
    if (!esp_timer_is_active(emote_sync_timer_)) {
        esp_timer_start_periodic(emote_sync_timer_, 1000000ULL);
    }
}

void ScreenTimer::stop_emote_sync_timer()
{
    if (emote_sync_timer_ != nullptr && esp_timer_is_active(emote_sync_timer_)) {
        esp_timer_stop(emote_sync_timer_);
    }
}

void ScreenTimer::set_mode(Mode mode)
{
    cancel_alarm();
    stop_emote_sync_timer();
    mode_ = mode;
    is_running_ = false;
    finished_ = false;
    elapsed_ms_ = 0;
    if (mode_ == Mode::Pomodoro) {
        pomo_is_break_ = false;
        pomo_round_ = 1;
        target_ms_ = static_cast<uint64_t>(kPomoPresets[pomo_preset_idx_].focus_sec) * 1000ULL;
    } else {
        target_ms_ = static_cast<uint64_t>(kPresetsSec[preset_idx_]) * 1000ULL;
    }
    update_ui();
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::control(const std::string &action, uint32_t seconds)
{
    if (action == "start") {
        set_mode(Mode::Countdown);
        target_ms_ = uint64_t(seconds) * 1000ULL;
        toggle_running();
    } else if (action == "pomodoro") {
        set_mode(Mode::Pomodoro);
        if (seconds >= 60) {
            target_ms_ = uint64_t(seconds) * 1000ULL;
        }
        toggle_running();
    } else if (action == "pomodoro_break") {
        set_mode(Mode::Pomodoro);
        pomo_is_break_ = true;
        target_ms_ = (seconds >= 30)
                     ? (uint64_t(seconds) * 1000ULL)
                     : (static_cast<uint64_t>(kPomoPresets[pomo_preset_idx_].break_sec) * 1000ULL);
        toggle_running();
    } else if (action == "pause" && is_running_) {
        toggle_running();
    } else if (action == "resume" && !is_running_ && !finished_) {
        toggle_running();
    } else if (action == "reset") {
        const auto target = target_ms_;
        const auto m = mode_;
        set_mode(m);
        if (m == Mode::Countdown) {
            target_ms_ = target;
            update_ui();
        }
    }
}

void ScreenTimer::cycle_preset()
{
    if (is_running_) {
        return;
    }
    elapsed_ms_ = 0;
    finished_ = false;
    if (mode_ == Mode::Pomodoro) {
        pomo_preset_idx_ = (pomo_preset_idx_ + 1) % 3;
        pomo_is_break_ = false;
        pomo_round_ = 1;
        target_ms_ = static_cast<uint64_t>(kPomoPresets[pomo_preset_idx_].focus_sec) * 1000ULL;
    } else {
        preset_idx_ = (preset_idx_ + 1) % 4;
        target_ms_ = static_cast<uint64_t>(kPresetsSec[preset_idx_]) * 1000ULL;
    }
    update_ui();
}

void ScreenTimer::cancel_alarm()
{
    ++*alarm_generation_;
    if (alarm_task_id_ != 0) {
        Display::get_instance().task_scheduler_->cancel(alarm_task_id_);
        alarm_task_id_ = 0;
    }
}

void ScreenTimer::schedule_alarm()
{
    const auto generation = alarm_generation_;
    const auto request = ++*generation;
    auto &display = Display::get_instance();
    const int remaining = (elapsed_ms_ < target_ms_)
        ? static_cast<int>(std::min<uint64_t>(target_ms_ - elapsed_ms_, 60000000ULL))
        : 1;
    if (!display.task_scheduler_->post_delayed([this, generation, request]() {
        if (*generation != request) return;
        alarm_task_id_ = 0;
        tick();
        if (is_running_) schedule_alarm();
    }, remaining, &alarm_task_id_, Display::TASK_GROUP_NAME)) {
        is_running_ = false;
        stop_emote_sync_timer();
        update_ui();
        ai_agents_refresh_bt_emote_banner();
    }
}

void ScreenTimer::toggle_running()
{
    const bool timed_mode = (mode_ == Mode::Countdown || mode_ == Mode::Pomodoro);
    if (is_running_) {
        tick();
        is_running_ = false;
        cancel_alarm();
        stop_emote_sync_timer();
    } else {
        if (finished_) elapsed_ms_ = 0;
        finished_ = false;
        is_running_ = true;
        last_tick_us_ = esp_timer_get_time();
        if (timed_mode) {
            schedule_alarm();
            start_emote_sync_timer();
        }
    }
    update_ui();
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::tick()
{
    if (!is_running_) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (last_tick_us_ > 0 && now > last_tick_us_) {
        const auto delta_ms = (now - last_tick_us_) / 1000;
        elapsed_ms_ += static_cast<uint64_t>(delta_ms);
        last_tick_us_ += delta_ms * 1000;
    }

    const bool timed_mode = (mode_ == Mode::Countdown || mode_ == Mode::Pomodoro);
    if (timed_mode && elapsed_ms_ >= target_ms_) {
        is_running_ = false;
        cancel_alarm();
        stop_emote_sync_timer();
        if (AudioPlaybackHelper::is_running()) {
            AudioHelper::PlayUrlConfig cfg{};
            cfg.interrupt = true;
            AudioPlaybackHelper::call_function_async(
                AudioPlaybackHelper::FunctionId::Play,
                std::string("file://littlefs/xiaozhi/vocat_alarm.mp3"),
                BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
        }
        if (mode_ == Mode::Pomodoro) {
            const auto &preset = kPomoPresets[pomo_preset_idx_];
            char nbuf[96];
            if (!pomo_is_break_) {
                std::snprintf(nbuf, sizeof(nbuf), "第 %u 轮专注完成，休息 %lu 分钟",
                              static_cast<unsigned>(pomo_round_),
                              static_cast<unsigned long>(preset.break_sec / 60));
                watch_alarm::AlarmManager::get_instance().push_notification("番茄专注完成", nbuf, "番茄钟");
                pomo_is_break_ = true;
                elapsed_ms_ = 0;
                finished_ = false;
                target_ms_ = static_cast<uint64_t>(preset.break_sec) * 1000ULL;
            } else {
                if (pomo_round_ < 99) ++pomo_round_;
                std::snprintf(nbuf, sizeof(nbuf), "休息结束，准备第 %u 轮专注",
                              static_cast<unsigned>(pomo_round_));
                watch_alarm::AlarmManager::get_instance().push_notification("番茄休息结束", nbuf, "番茄钟");
                pomo_is_break_ = false;
                elapsed_ms_ = 0;
                finished_ = false;
                target_ms_ = static_cast<uint64_t>(preset.focus_sec) * 1000ULL;
            }
        } else {
            elapsed_ms_ = target_ms_;
            finished_ = true;
            watch_alarm::AlarmManager::get_instance().push_notification("计时结束", "倒计时已到达设定时间", "计时器");
        }
        ai_agents_refresh_bt_emote_banner();
    }
    if (is_active_.load(std::memory_order_acquire)) update_ui(!is_running_);
}

ScreenTimer::TimerSnapshot ScreenTimer::snapshot() const
{
    TimerSnapshot s{};
    s.is_countdown = (mode_ == Mode::Countdown);
    s.is_pomodoro = (mode_ == Mode::Pomodoro);
    s.is_break = pomo_is_break_;
    s.round = pomo_round_;
    s.running = is_running_;
    s.finished = finished_;
    s.target_ms = target_ms_;
    uint64_t cur_elapsed = elapsed_ms_;
    if (is_running_ && last_tick_us_ > 0) {
        const int64_t now = esp_timer_get_time();
        if (now > last_tick_us_) {
            cur_elapsed += static_cast<uint64_t>((now - last_tick_us_) / 1000);
        }
    }
    const bool timed_mode = (mode_ == Mode::Countdown || mode_ == Mode::Pomodoro);
    s.remaining_ms = (timed_mode && cur_elapsed < target_ms_) ? (target_ms_ - cur_elapsed) : 0;
    return s;
}

void ScreenTimer::update_ui(bool update_controls)
{
    const auto &t = watch_ui::theme();
    const uint32_t active_accent = (mode_ == Mode::Pomodoro)
                                   ? (pomo_is_break_ ? t.success : kPomoFocusColor)
                                   : t.accent;
    const uint32_t active_fg = (mode_ == Mode::Pomodoro && !pomo_is_break_) ? 0xFFFFFF : t.accent_fg;
    if (update_controls && tab_sw_ && tab_cd_ && tab_pomo_) {
        auto style_tab = [&](lv_obj_t *btn, bool on, uint32_t bg, uint32_t fg) {
            lv_obj_set_style_bg_color(btn, col(on ? bg : t.surface), 0);
            if (lv_obj_t *l = lv_obj_get_child(btn, 0)) {
                lv_obj_set_style_text_color(l, col(on ? fg : t.text_sub), 0);
            }
        };
        style_tab(tab_sw_, mode_ == Mode::Stopwatch, t.accent, t.accent_fg);
        style_tab(tab_cd_, mode_ == Mode::Countdown, t.accent, t.accent_fg);
        style_tab(tab_pomo_, mode_ == Mode::Pomodoro, active_accent, active_fg);
    }
    if (update_controls && start_btn_) {
        lv_obj_set_style_bg_color(start_btn_, col(active_accent), 0);
    }
    if (update_controls && start_label_) {
        const char *btn_txt = is_running_ ? "暂停"
                              : ((mode_ == Mode::Pomodoro && elapsed_ms_ == 0 && pomo_is_break_) ? "休息" : "开始");
        lv_label_set_text(start_label_, btn_txt);
        lv_obj_set_style_text_color(start_label_, col(active_fg), 0);
    }
    if (update_controls && reset_btn_) {
        lv_obj_set_style_bg_color(reset_btn_, col(t.surface), 0);
    }
    if (update_controls && preset_btn_) {
        lv_obj_set_style_bg_color(preset_btn_, col(t.surface), 0);
        if (mode_ == Mode::Countdown || mode_ == Mode::Pomodoro) {
            lv_obj_remove_flag(preset_btn_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(preset_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (update_controls && preset_label_) {
        lv_label_set_text(preset_label_,
                          (mode_ == Mode::Pomodoro) ? kPomoPresets[pomo_preset_idx_].label : kPresetNames[preset_idx_]);
    }

    char buf[24];
    int arc_pct = 0;
    if (mode_ == Mode::Stopwatch) {
        const uint64_t total_ds = elapsed_ms_ / 100;
        const uint32_t ds = static_cast<uint32_t>(total_ds % 10);
        const uint32_t sec = static_cast<uint32_t>((total_ds / 10) % 60);
        const uint32_t min = static_cast<uint32_t>(total_ds / 600);
        snprintf(buf, sizeof(buf), "%02u:%02u.%u", (unsigned)min, (unsigned)sec, (unsigned)ds);
        arc_pct = static_cast<int>((elapsed_ms_ % 60000) * 100 / 60000);
    } else {
        const uint64_t rem = (elapsed_ms_ < target_ms_) ? (target_ms_ - elapsed_ms_) : 0;
        const uint32_t total_sec = static_cast<uint32_t>((rem + 999) / 1000);
        snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)(total_sec / 60), (unsigned)(total_sec % 60));
        arc_pct = target_ms_ > 0 ? static_cast<int>(rem * 100 / target_ms_) : 0;
    }
    if (time_label_ && strcmp(lv_label_get_text(time_label_), buf) != 0) {
        lv_label_set_text(time_label_, buf);
    }
    orbital_ring_.set_progress(arc_pct, finished_ ? t.success : active_accent);
    if (update_controls && sub_label_) {
        char sbuf[48];
        if (mode_ == Mode::Pomodoro) {
            const char *phase = pomo_is_break_ ? (is_running_ ? "休息中" : (elapsed_ms_ > 0 ? "休息暂停" : "准备休息"))
                                               : (is_running_ ? "专注中" : (elapsed_ms_ > 0 ? "专注暂停" : "准备专注"));
            std::snprintf(sbuf, sizeof(sbuf), "第 %u 轮 · %s", static_cast<unsigned>(pomo_round_), phase);
            lv_label_set_text(sub_label_, sbuf);
            lv_obj_set_style_text_color(sub_label_, col(is_running_ ? active_accent : t.text_sub), 0);
        } else {
            const char *st = finished_ ? "计时结束" : (is_running_ ? "运行中" : (elapsed_ms_ > 0 ? "已暂停" : "准备就绪"));
            lv_label_set_text(sub_label_, st);
            lv_obj_set_style_text_color(sub_label_, col(finished_ ? t.success : t.text_sub), 0);
        }
    }
}

bool ScreenTimer::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (root_) watch_ui::apply_screen_bg(root_);
    lv_screen_load(root_);
    tick();
    update_ui();

    if (timer_ == nullptr) {
        timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenTimer *>(lv_timer_get_user_data(t));
            if (self != nullptr && self->is_active_.load(std::memory_order_acquire)) {
                self->tick();
            }
        }, 80, this);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenTimer::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}

/* ============================================================================
 * ScreenGame (2048)
 * ========================================================================== */

namespace {
uint32_t tile_bg(int v)
{
    switch (v) {
    case 0:    return 0x1B4760;
    case 2:    return 0x266587;
    case 4:    return 0x3A86C8;
    case 8:    return 0xF59E0B;
    case 16:   return 0xF97316;
    case 32:   return 0xF43F5E;
    case 64:   return 0xEF4444;
    case 128:  return 0xA855F7;
    case 256:  return 0x7C6BF0;
    case 512:  return 0x29B6F6;
    case 1024: return 0x00BCD4;
    default:   return 0x22C55E;
    }
}
}  // namespace

ScreenGame::ScreenGame()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Game))
{
    init_screen_ = lv_screen_active();
    build_ui();
    reset_game();
}

ScreenGame::~ScreenGame()
{
    destroy_ui();
}

void ScreenGame::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(root_, col(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    make_pill_btn(panel_, 90, 39, 36, 36, WI_BACK, watch_ui::C_SURFACE, &font_icons, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToLauncher));
        }
    }, nullptr);

    lv_obj_t *title = lv_label_create(panel_);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(watch_ui::C_CYAN), 0);
    lv_label_set_text(title, "2048");
    lv_obj_set_pos(title, 134, 38);

    lv_obj_t *score_box = lv_obj_create(panel_);
    watch_ui::style_card(score_box, watch_ui::C_SURFACE, 17, 0);
    lv_obj_set_size(score_box, 78, 34);
    lv_obj_set_pos(score_box, 194, 33);
    score_label_ = lv_label_create(score_box);
    lv_obj_set_style_text_font(score_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(score_label_, col(watch_ui::C_TEXT), 0);
    lv_label_set_text(score_label_, "分 0");
    lv_obj_center(score_label_);

    lv_obj_t *board = lv_obj_create(panel_);
    watch_ui::style_card(board, 0x0F2B3D, 18, 0);
    lv_obj_set_size(board, 190, 190);
    lv_obj_set_pos(board, 85, 78);

    constexpr int kCell = 41;
    constexpr int kGap = 4;
    constexpr int kPad = 7;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            lv_obj_t *cell = lv_obj_create(board);
            lv_obj_remove_style_all(cell);
            lv_obj_set_size(cell, kCell, kCell);
            lv_obj_set_pos(cell, kPad + c * (kCell + kGap), kPad + r * (kCell + kGap));
            lv_obj_set_style_bg_color(cell, col(tile_bg(0)), 0);
            lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(cell, 10, 0);
            lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *lbl = lv_label_create(cell);
            lv_obj_set_style_text_font(lbl, &font_ui_14, 0);
            lv_obj_set_style_text_color(lbl, col(watch_ui::C_TEXT), 0);
            lv_label_set_text(lbl, "");
            lv_obj_center(lbl);

            cells_[r][c] = cell;
            cell_labels_[r][c] = lbl;
            rendered_board_[r][c] = -1;
        }
    }
    rendered_score_ = -1;
    rendered_game_over_ = -1;

    status_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(status_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(status_label_, col(watch_ui::C_SUB), 0);
    lv_label_set_text(status_label_, "边缘右滑退出");
    lv_obj_align(status_label_, LV_ALIGN_TOP_MID, -42, 286);

    make_pill_btn(panel_, 196, 278, 72, 34, "重玩", watch_ui::C_CYAN, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) {
            return;
        }
        auto *self = static_cast<ScreenGame *>(lv_event_get_user_data(e));
        if (self) {
            self->reset_game();
        }
    }, this);
}

void ScreenGame::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = score_label_ = status_label_ = nullptr;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            cells_[r][c] = nullptr;
            cell_labels_[r][c] = nullptr;
        }
    }
}

void ScreenGame::reset_game()
{
    memset(board_, 0, sizeof(board_));
    score_ = 0;
    game_over_ = false;
    spawn_tile();
    spawn_tile();
    render_board();
}

void ScreenGame::spawn_tile()
{
    std::vector<int> empty;
    empty.reserve(16);
    for (int i = 0; i < 16; ++i) {
        if (board_[i / 4][i % 4] == 0) {
            empty.push_back(i);
        }
    }
    if (empty.empty()) {
        return;
    }
    const int pick = empty[esp_random() % empty.size()];
    board_[pick / 4][pick % 4] = ((esp_random() % 10) == 0) ? 4 : 2;
}

bool ScreenGame::slide_board(int dir)
{
    bool moved = false;
    for (int i = 0; i < 4; ++i) {
        int line[4] = {};
        for (int j = 0; j < 4; ++j) {
            if (dir == 0) {
                line[j] = board_[i][j];
            } else if (dir == 1) {
                line[j] = board_[i][3 - j];
            } else if (dir == 2) {
                line[j] = board_[j][i];
            } else {
                line[j] = board_[3 - j][i];
            }
        }

        int out[4] = {};
        int pos = 0;
        for (int j = 0; j < 4; ++j) {
            if (line[j] != 0) {
                if (pos > 0 && out[pos - 1] == line[j]) {
                    out[pos - 1] *= 2;
                    score_ += out[pos - 1];
                    out[pos++] = -1;
                } else {
                    if (pos > 0 && out[pos - 1] == -1) {
                        out[pos - 1] = line[j];
                    } else {
                        out[pos++] = line[j];
                    }
                }
            }
        }
        int clean[4] = {};
        int cpos = 0;
        for (int j = 0; j < 4; ++j) {
            if (out[j] > 0) {
                clean[cpos++] = out[j];
            }
        }

        for (int j = 0; j < 4; ++j) {
            int *dst = (dir == 0) ? &board_[i][j]
                     : (dir == 1) ? &board_[i][3 - j]
                     : (dir == 2) ? &board_[j][i]
                                  : &board_[3 - j][i];
            if (*dst != clean[j]) {
                *dst = clean[j];
                moved = true;
            }
        }
    }
    return moved;
}

bool ScreenGame::can_move() const
{
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (board_[r][c] == 0) {
                return true;
            }
            if (r + 1 < 4 && board_[r][c] == board_[r + 1][c]) {
                return true;
            }
            if (c + 1 < 4 && board_[r][c] == board_[r][c + 1]) {
                return true;
            }
        }
    }
    return false;
}

void ScreenGame::move_dir(int dir)
{
    if (!is_active_.load(std::memory_order_acquire) || game_over_) {
        return;
    }
    if (slide_board(dir)) {
        spawn_tile();
        if (!can_move()) {
            game_over_ = true;
        }
        render_board();
    }
}

void ScreenGame::render_board()
{
    if (score_label_ != nullptr && rendered_score_ != score_) {
        rendered_score_ = score_;
        char buf[24];
        snprintf(buf, sizeof(buf), "分 %d", score_);
        lv_label_set_text(score_label_, buf);
    }
    const int go = game_over_ ? 1 : 0;
    if (status_label_ != nullptr && rendered_game_over_ != go) {
        rendered_game_over_ = go;
        lv_label_set_text(status_label_, game_over_ ? "游戏结束" : "边缘右滑退出");
        lv_obj_set_style_text_color(status_label_, col(game_over_ ? watch_ui::C_CORAL : watch_ui::C_SUB), 0);
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (cells_[r][c] == nullptr || cell_labels_[r][c] == nullptr) {
                continue;
            }
            const int v = board_[r][c];
            if (rendered_board_[r][c] == v) {
                continue;
            }
            rendered_board_[r][c] = v;
            lv_obj_set_style_bg_color(cells_[r][c], col(tile_bg(v)), 0);
            if (v == 0) {
                lv_label_set_text(cell_labels_[r][c], "");
            } else {
                char num[12];
                snprintf(num, sizeof(num), "%d", v);
                lv_label_set_text(cell_labels_[r][c], num);
            }
        }
    }
}

bool ScreenGame::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
        reset_game();
    }
    lv_screen_load(root_);
    render_board();

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenGame::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}

/* ============================================================================
 * ScreenAbout (Huawei Watch Style Dual-Arc Telemetry + Accurate SD Capacity)
 * ========================================================================== */

ScreenAbout::ScreenAbout()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::About))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
    });
}

ScreenAbout::~ScreenAbout()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenAbout::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    watch_ui::apply_screen_bg(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);


    /* Pinned clean title centered at top (right swipe returns smoothly) */
    title_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(title_label_, &font_ui_20, 0);
    lv_label_set_text(title_label_, "关于硬件");
    lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 16);

    /* Circular-safe vertical scrollable card list (y = 48..320, 244px solid cards, ZERO clipping!) */
    scroll_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(scroll_);
    lv_obj_set_size(scroll_, 360, 272);
    lv_obj_set_pos(scroll_, 0, 48);
    lv_obj_add_flag(scroll_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(scroll_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(scroll_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scroll_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(scroll_, 4, 0);
    lv_obj_set_style_pad_bottom(scroll_, 46, 0);
    lv_obj_set_style_pad_row(scroll_, 10, 0);
    lv_obj_add_event_cb(scroll_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    constexpr int kCardW = 244;

    /* 1. Solid Accent Brand Hero Card */
    hero_card_ = lv_obj_create(scroll_);
    lv_obj_remove_style_all(hero_card_);
    lv_obj_set_size(hero_card_, kCardW, 64);
    lv_obj_add_flag(hero_card_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(hero_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(hero_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hero_card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hero_card_, 2, 0);

    hero_title_ = lv_label_create(hero_card_);
    lv_obj_set_style_text_font(hero_title_, &font_ui_20, 0);
    lv_label_set_text(hero_title_, "ESP32-S31 喵伴");

    hero_sub_ = lv_label_create(hero_card_);
    lv_obj_set_style_text_font(hero_sub_, &font_ui_14, 0);
    char ver_line[64];
    snprintf(ver_line, sizeof(ver_line), "AI 桌面萌宠伙伴 · v%s", watch_config::firmware_version().c_str());
    lv_label_set_text(hero_sub_, ver_line);

    /* 2. Dual-Ring Memory Telemetry Card */
    mem_card_ = lv_obj_create(scroll_);
    lv_obj_remove_style_all(mem_card_);
    lv_obj_set_size(mem_card_, kCardW, 102);
    lv_obj_add_flag(mem_card_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(mem_card_, LV_OBJ_FLAG_SCROLLABLE);

    psram_arc_ = lv_arc_create(mem_card_);
    lv_obj_set_size(psram_arc_, 80, 80);
    lv_obj_set_pos(psram_arc_, 14, 11);
    lv_arc_set_rotation(psram_arc_, 270);
    lv_arc_set_bg_angles(psram_arc_, 0, 360);
    lv_arc_set_range(psram_arc_, 0, 100);
    lv_obj_remove_flag(psram_arc_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(psram_arc_, 7, LV_PART_MAIN);
    lv_obj_set_style_arc_width(psram_arc_, 7, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(psram_arc_, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(psram_arc_, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(psram_arc_, 0, LV_PART_KNOB);

    sram_arc_ = lv_arc_create(mem_card_);
    lv_obj_set_size(sram_arc_, 56, 56);
    lv_obj_set_pos(sram_arc_, 26, 23);
    lv_arc_set_rotation(sram_arc_, 270);
    lv_arc_set_bg_angles(sram_arc_, 0, 360);
    lv_arc_set_range(sram_arc_, 0, 100);
    lv_obj_remove_flag(sram_arc_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(sram_arc_, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(sram_arc_, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(sram_arc_, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sram_arc_, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sram_arc_, 0, LV_PART_KNOB);

    psram_lbl_ = lv_label_create(mem_card_);
    lv_obj_set_style_text_font(psram_lbl_, &font_ui_14, 0);
    lv_label_set_text(psram_lbl_, "PSRAM --");
    lv_obj_set_pos(psram_lbl_, 106, 18);

    sram_lbl_ = lv_label_create(mem_card_);
    lv_obj_set_style_text_font(sram_lbl_, &font_ui_14, 0);
    lv_label_set_text(sram_lbl_, "SRAM --");
    lv_obj_set_pos(sram_lbl_, 106, 44);

    uptime_lbl_ = lv_label_create(mem_card_);
    lv_obj_set_style_text_font(uptime_lbl_, &font_ui_14, 0);
    lv_label_set_text(uptime_lbl_, "运行 00:00:00");
    lv_obj_set_pos(uptime_lbl_, 106, 70);

    /* 3. Power & Storage Solid Card */
    pwr_card_ = lv_obj_create(scroll_);
    lv_obj_remove_style_all(pwr_card_);
    lv_obj_set_size(pwr_card_, kCardW, 66);
    lv_obj_add_flag(pwr_card_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(pwr_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(pwr_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(pwr_card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_hor(pwr_card_, 16, 0);
    lv_obj_set_style_pad_row(pwr_card_, 6, 0);

    batt_lbl_ = lv_label_create(pwr_card_);
    lv_obj_set_style_text_font(batt_lbl_, &font_ui_14, 0);
    lv_obj_set_width(batt_lbl_, kCardW - 32);
    lv_label_set_long_mode(batt_lbl_, LV_LABEL_LONG_DOT);
    lv_label_set_text(batt_lbl_, "电量 --");

    sd_lbl_ = lv_label_create(pwr_card_);
    lv_obj_set_style_text_font(sd_lbl_, &font_ui_14, 0);
    lv_obj_set_width(sd_lbl_, kCardW - 32);
    lv_label_set_long_mode(sd_lbl_, LV_LABEL_LONG_DOT);
    lv_label_set_text(sd_lbl_, "存储 --");

    /* 4. Network & Device ID Solid Card */
    net_card_ = lv_obj_create(scroll_);
    lv_obj_remove_style_all(net_card_);
    lv_obj_set_size(net_card_, kCardW, 88);
    lv_obj_add_flag(net_card_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(net_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(net_card_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(net_card_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_hor(net_card_, 16, 0);
    lv_obj_set_style_pad_row(net_card_, 5, 0);

    dev_id_lbl_ = lv_label_create(net_card_);
    lv_obj_set_style_text_font(dev_id_lbl_, &font_ui_14, 0);
    lv_obj_set_width(dev_id_lbl_, kCardW - 32);
    lv_label_set_long_mode(dev_id_lbl_, LV_LABEL_LONG_DOT);
    lv_label_set_text(dev_id_lbl_, "设备号 --");

    lan_lbl_ = lv_label_create(net_card_);
    lv_obj_set_style_text_font(lan_lbl_, &font_ui_14, 0);
    lv_obj_set_width(lan_lbl_, kCardW - 32);
    lv_label_set_long_mode(lan_lbl_, LV_LABEL_LONG_DOT);
    lv_label_set_text(lan_lbl_, "局域网 离线");

    phy_lbl_ = lv_label_create(net_card_);
    lv_obj_set_style_text_font(phy_lbl_, &font_ui_14, 0);
    lv_obj_set_width(phy_lbl_, kCardW - 32);
    lv_label_set_long_mode(phy_lbl_, LV_LABEL_LONG_DOT);
    lv_label_set_text(phy_lbl_, "无线 ESP32-S31");

    apply_theme_styles();
}

void ScreenAbout::apply_theme_styles()
{
    if (!root_) return;
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    if (title_label_) lv_obj_set_style_text_color(title_label_, col(t.text), 0);

    if (hero_card_) watch_ui::apply_solid_accent_card(hero_card_, false, 20);
    if (hero_title_) lv_obj_set_style_text_color(hero_title_, col(t.accent_fg), 0);
    if (hero_sub_) {
        lv_obj_set_style_text_color(hero_sub_, col(t.accent_fg), 0);
        lv_obj_set_style_text_opa(hero_sub_, LV_OPA_80, 0);
    }

    if (mem_card_) watch_ui::apply_theme_card(mem_card_, true, 20);
    if (psram_arc_) {
        lv_obj_set_style_arc_color(psram_arc_, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_arc_color(psram_arc_, col(t.accent), LV_PART_INDICATOR);
    }
    if (sram_arc_) {
        lv_obj_set_style_arc_color(sram_arc_, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_arc_color(sram_arc_, col(t.success), LV_PART_INDICATOR);
    }
    if (psram_lbl_) lv_obj_set_style_text_color(psram_lbl_, col(t.accent), 0);
    if (sram_lbl_) lv_obj_set_style_text_color(sram_lbl_, col(t.success), 0);
    if (uptime_lbl_) lv_obj_set_style_text_color(uptime_lbl_, col(t.text_sub), 0);

    if (pwr_card_) watch_ui::apply_theme_card(pwr_card_, false, 18);
    if (batt_lbl_) lv_obj_set_style_text_color(batt_lbl_, col(t.text), 0);
    if (sd_lbl_) lv_obj_set_style_text_color(sd_lbl_, col(t.text_sub), 0);

    if (net_card_) watch_ui::apply_theme_card(net_card_, false, 18);
    if (dev_id_lbl_) lv_obj_set_style_text_color(dev_id_lbl_, col(t.accent), 0);
    if (lan_lbl_) lv_obj_set_style_text_color(lan_lbl_, col(t.text), 0);
    if (phy_lbl_) lv_obj_set_style_text_color(phy_lbl_, col(t.text_sub), 0);
}

void ScreenAbout::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = scroll_ = title_label_ = hero_card_ = hero_title_ = hero_sub_ = nullptr;
    mem_card_ = psram_arc_ = sram_arc_ = psram_lbl_ = sram_lbl_ = uptime_lbl_ = nullptr;
    pwr_card_ = batt_lbl_ = sd_lbl_ = net_card_ = dev_id_lbl_ = lan_lbl_ = phy_lbl_ = nullptr;
}

void ScreenAbout::refresh_telemetry()
{
    const uint32_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    const uint32_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024;
    const uint32_t sram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024;
    const uint32_t sram_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024;

    const int psram_pct = psram_total > 0 ? static_cast<int>(((psram_total - psram_free) * 100) / psram_total) : 0;
    const int sram_pct = sram_total > 0 ? static_cast<int>(((sram_total - sram_free) * 100) / sram_total) : 0;

    if (psram_arc_) lv_arc_set_value(psram_arc_, psram_pct);
    if (sram_arc_) lv_arc_set_value(sram_arc_, sram_pct);

    char buf[96];
    if (psram_lbl_) {
        snprintf(buf, sizeof(buf), "PSRAM %.1fM", static_cast<double>(psram_free) / 1024.0);
        lv_label_set_text(psram_lbl_, buf);
    }
    if (sram_lbl_) {
        snprintf(buf, sizeof(buf), "SRAM %uK", (unsigned)sram_free);
        lv_label_set_text(sram_lbl_, buf);
    }

    const int64_t up_s = esp_timer_get_time() / 1000000;
    if (uptime_lbl_) {
        snprintf(buf, sizeof(buf), "运行 %02d:%02d:%02d",
                 static_cast<int>(up_s / 3600), static_cast<int>((up_s % 3600) / 60), static_cast<int>(up_s % 60));
        lv_label_set_text(uptime_lbl_, buf);
    }

    const auto batt = battery::get();
    if (batt_lbl_) {
        if (batt.valid) {
            snprintf(buf, sizeof(buf), "电量 %d%% · %.2fV%s",
                     batt.percent, static_cast<double>(batt.voltage_mv) / 1000.0,
                     batt.charging ? " 充电中" : "");
        } else {
            snprintf(buf, sizeof(buf), "电量 外部供电");
        }
        lv_label_set_text(batt_lbl_, buf);
    }

    if (sd_lbl_) {
        const size_t free_k = storage::free_kb();
        const size_t total_k = storage::total_kb();
        if (total_k >= 1024 * 1024) {
            snprintf(buf, sizeof(buf), "%s %.1f / %.1f GB",
                     storage::sd_ready() ? "MicroSD" : "Flash",
                     static_cast<double>(free_k) / (1024.0 * 1024.0),
                     static_cast<double>(total_k) / (1024.0 * 1024.0));
        } else if (total_k >= 1024) {
            snprintf(buf, sizeof(buf), "%s %.1f / %.1f MB",
                     storage::sd_ready() ? "MicroSD" : "Flash",
                     static_cast<double>(free_k) / 1024.0,
                     static_cast<double>(total_k) / 1024.0);
        } else {
            snprintf(buf, sizeof(buf), "%s %u KB",
                     storage::sd_ready() ? "MicroSD" : "Flash", static_cast<unsigned>(free_k));
        }
        lv_label_set_text(sd_lbl_, buf);
    }

    if (dev_id_lbl_) {
        snprintf(buf, sizeof(buf), "设备号 %s", watch_config::permanent_device_id().c_str());
        lv_label_set_text(dev_id_lbl_, buf);
    }

    wifi_ap_record_t ap{};
    const bool wifi_up = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    if (lan_lbl_) {
        const std::string ip = wifi_up ? web::WebConsole::current_ip() : std::string{};
        if (!ip.empty()) {
            snprintf(buf, sizeof(buf), "局域网 http://%s", ip.c_str());
        } else {
            snprintf(buf, sizeof(buf), "局域网 未连接");
        }
        lv_label_set_text(lan_lbl_, buf);
    }
    if (phy_lbl_) {
        if (wifi_up) {
            snprintf(buf, sizeof(buf), "无线 %s · %d dBm",
                     web::WebConsole::negotiated_phy_mode().c_str(), static_cast<int>(ap.rssi));
        } else {
            snprintf(buf, sizeof(buf), "芯片 ESP32-S31 RISC-V");
        }
        lv_label_set_text(phy_lbl_, buf);
    }
}

bool ScreenAbout::on_enter(const std::string &, const std::string &action)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    apply_theme_styles();
    if (scroll_) lv_obj_scroll_to_y(scroll_, 0, LV_ANIM_OFF);
    lv_screen_load(root_);
    refresh_telemetry();

    if (timer_ == nullptr) {
        timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenAbout *>(lv_timer_get_user_data(t));
            if (self != nullptr && self->is_active_.load(std::memory_order_acquire)) {
                self->refresh_telemetry();
            }
        }, 1000, this);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenAbout::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}
