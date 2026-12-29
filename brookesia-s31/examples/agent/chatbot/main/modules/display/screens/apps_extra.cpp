/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "apps_extra.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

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

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_weather_56;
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


}  // namespace

/* ============================================================================
 * ScreenStopwatch (Chrono Instrument Dial + 20-Lap Fastest/Slowest List)
 * ========================================================================== */

namespace {
constexpr uint32_t kStopwatchAmber = 0xF5A814;
constexpr uint32_t kStopwatchInk = 0x161205;
constexpr uint32_t kTimerGold = 0xF7BC1E;
constexpr uint32_t kPomoFocusColor = 0xFF6B4A;

lv_obj_t *make_round_ctrl_btn(lv_obj_t *parent, int x, int y, int d, const char *txt,
                              uint32_t bg, uint32_t fg, lv_event_cb_t cb, void *ud,
                              lv_obj_t **lbl_out = nullptr)
{
    lv_obj_t *btn = lv_obj_create(parent);
    watch_ui::style_card(btn, bg, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_size(btn, d, d);
    lv_obj_set_pos(btn, x, y);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(btn);
    lv_obj_set_style_text_font(l, &font_ui_14, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (lbl_out) *lbl_out = l;
    return btn;
}

lv_obj_t *make_colon_dot(lv_obj_t *parent, uint32_t color_hex)
{
    lv_obj_t *d = lv_obj_create(parent);
    lv_obj_remove_style_all(d);
    lv_obj_set_size(d, 5, 5);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d, col(color_hex), 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_remove_flag(d, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return d;
}

void style_timer_roller(lv_obj_t *r)
{
    const auto &t = watch_ui::theme();
    lv_obj_set_style_bg_color(r, col(t.surface), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(r, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(r, 14, LV_PART_MAIN);
    lv_obj_set_style_text_font(r, &font_ui_14, LV_PART_MAIN);
    lv_obj_set_style_text_color(r, col(t.text_sub), LV_PART_MAIN);
    lv_obj_set_style_text_line_space(r, 8, LV_PART_MAIN);

    lv_obj_set_style_bg_color(r, col(t.surface_hi), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_radius(r, 10, LV_PART_SELECTED);
    lv_obj_set_style_text_font(r, &font_ui_20, LV_PART_SELECTED);
    lv_obj_set_style_text_color(r, col(t.text), LV_PART_SELECTED);
}

const char *opts_00_23()
{
    static const char *k =
        "00\n01\n02\n03\n04\n05\n06\n07\n08\n09\n10\n11\n"
        "12\n13\n14\n15\n16\n17\n18\n19\n20\n21\n22\n23";
    return k;
}

const char *opts_00_59()
{
    static const char *k =
        "00\n01\n02\n03\n04\n05\n06\n07\n08\n09\n"
        "10\n11\n12\n13\n14\n15\n16\n17\n18\n19\n"
        "20\n21\n22\n23\n24\n25\n26\n27\n28\n29\n"
        "30\n31\n32\n33\n34\n35\n36\n37\n38\n39\n"
        "40\n41\n42\n43\n44\n45\n46\n47\n48\n49\n"
        "50\n51\n52\n53\n54\n55\n56\n57\n58\n59";
    return k;
}

constexpr uint32_t kPomoFocusChoices[] = {5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 60, 90};
constexpr const char *kPomoFocusOpts = "5\n10\n15\n20\n25\n30\n35\n40\n45\n50\n60\n90";
constexpr uint32_t kPomoBreakChoices[] = {1, 2, 3, 5, 8, 10, 15, 20, 30};
constexpr const char *kPomoBreakOpts = "1\n2\n3\n5\n8\n10\n15\n20\n30";
constexpr uint8_t kPomoRoundChoices[] = {1, 2, 3, 4, 5, 6, 8};
constexpr const char *kPomoRoundOpts = "1\n2\n3\n4\n5\n6\n8";
} // namespace

ScreenStopwatch::ScreenStopwatch()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Stopwatch))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        if (root_) watch_ui::apply_screen_bg(root_);
        rebuild_laps();
        update_ui(true);
    });
}

ScreenStopwatch::~ScreenStopwatch()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenStopwatch::build_ui()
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

    orbital_ring_.attach(panel_, 348, 4);

    lv_obj_t *badge = lv_obj_create(panel_);
    watch_ui::style_card(badge, t.surface, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(badge, 76, 26);
    lv_obj_align(badge, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_t *bl = lv_label_create(badge);
    lv_obj_set_style_text_font(bl, &font_ui_14, 0);
    lv_obj_set_style_text_color(bl, col(kStopwatchAmber), 0);
    lv_label_set_text(bl, "秒表");
    lv_obj_center(bl);

    /* Giant Chrono Dial: font_weather_56 MM + twin amber dots + SS + .cs */
    lv_obj_t *dial = lv_obj_create(panel_);
    lv_obj_remove_style_all(dial);
    lv_obj_set_size(dial, LV_SIZE_CONTENT, 68);
    lv_obj_set_flex_flow(dial, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dial, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dial, 4, 0);
    lv_obj_remove_flag(dial, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_align(dial, LV_ALIGN_TOP_MID, 6, 62);

    min_label_ = lv_label_create(dial);
    lv_obj_set_style_text_font(min_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(min_label_, col(t.text), 0);
    lv_label_set_text(min_label_, "00");

    lv_obj_t *colon_col = lv_obj_create(dial);
    lv_obj_remove_style_all(colon_col);
    lv_obj_set_size(colon_col, 8, 24);
    lv_obj_set_flex_flow(colon_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(colon_col, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(colon_col, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    make_colon_dot(colon_col, kStopwatchAmber);
    make_colon_dot(colon_col, kStopwatchAmber);

    sec_label_ = lv_label_create(dial);
    lv_obj_set_style_text_font(sec_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(sec_label_, col(t.text), 0);
    lv_label_set_text(sec_label_, "00");

    cs_label_ = lv_label_create(dial);
    lv_obj_set_style_text_font(cs_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(cs_label_, col(kStopwatchAmber), 0);
    lv_obj_set_style_pad_top(cs_label_, 18, 0);
    lv_label_set_text(cs_label_, ".00");

    sub_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(sub_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(sub_label_, col(t.text_sub), 0);
    lv_label_set_text(sub_label_, "准备就绪");
    lv_obj_align(sub_label_, LV_ALIGN_TOP_MID, 0, 134);

    /* Scrollable Lap List (up to 20 laps with fastest green / slowest coral badges) */
    lap_list_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(lap_list_);
    lv_obj_set_size(lap_list_, 238, 78);
    lv_obj_align(lap_list_, LV_ALIGN_TOP_MID, 0, 160);
    lv_obj_set_flex_flow(lap_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(lap_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(lap_list_, 5, 0);
    lv_obj_add_flag(lap_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(lap_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(lap_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(lap_list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* Symmetrical Bottom Twin Circular Controls (56x56 inside R_safe <= 168) */
    aux_btn_ = make_round_ctrl_btn(panel_, 110, 248, 56, "重置", t.surface, t.text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenStopwatch *>(lv_event_get_user_data(e))) self->lap_or_reset();
    }, this, &aux_label_);

    start_btn_ = make_round_ctrl_btn(panel_, 194, 248, 56, "开始", kStopwatchAmber, kStopwatchInk, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenStopwatch *>(lv_event_get_user_data(e))) self->toggle_running();
    }, this, &start_label_);
}

void ScreenStopwatch::destroy_ui()
{
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = min_label_ = sec_label_ = cs_label_ = sub_label_ = lap_list_ = nullptr;
    start_btn_ = start_label_ = aux_btn_ = aux_label_ = nullptr;
}

void ScreenStopwatch::toggle_running()
{
    if (is_running_) {
        tick();
        is_running_ = false;
    } else {
        is_running_ = true;
        last_tick_us_ = esp_timer_get_time();
    }
    update_ui(true);
}

void ScreenStopwatch::lap_or_reset()
{
    if (is_running_) {
        tick();
        ++lap_count_;
        const uint64_t split = elapsed_ms_ >= last_lap_ms_ ? (elapsed_ms_ - last_lap_ms_) : 0;
        last_lap_ms_ = elapsed_ms_;
        laps_.insert(laps_.begin(), LapEntry{lap_count_, split, elapsed_ms_});
        if (laps_.size() > 20) laps_.pop_back();
        rebuild_laps();
        update_ui(true);
        return;
    }
    elapsed_ms_ = 0;
    last_lap_ms_ = 0;
    lap_count_ = 0;
    laps_.clear();
    rebuild_laps();
    update_ui(true);
}

bool ScreenStopwatch::control(const std::string &action)
{
    if (action == "start" || action == "resume") {
        if (!is_running_) toggle_running();
        return true;
    }
    if (action == "pause") {
        if (is_running_) toggle_running();
        return true;
    }
    if (action == "lap") {
        if (!is_running_) return false;
        lap_or_reset();
        return true;
    }
    if (action == "reset") {
        if (is_running_) toggle_running();
        lap_or_reset();
        return true;
    }
    return false;
}

ScreenStopwatch::Snapshot ScreenStopwatch::snapshot() const
{
    uint64_t elapsed = elapsed_ms_;
    if (is_running_ && last_tick_us_ > 0) {
        const int64_t now = esp_timer_get_time();
        if (now > last_tick_us_) {
            elapsed += static_cast<uint64_t>((now - last_tick_us_) / 1000);
        }
    }
    return Snapshot{is_running_, elapsed, lap_count_};
}

void ScreenStopwatch::rebuild_laps()
{
    if (!lap_list_) return;
    lv_obj_clean(lap_list_);
    if (laps_.empty()) return;

    const auto &t = watch_ui::theme();
    uint64_t min_split = UINT64_MAX;
    uint64_t max_split = 0;
    if (laps_.size() >= 2) {
        for (const auto &lp : laps_) {
            min_split = std::min(min_split, lp.split_ms);
            max_split = std::max(max_split, lp.split_ms);
        }
    }

    auto fmt_ms = [](uint64_t ms, char *out, size_t n) {
        const uint32_t cs = static_cast<uint32_t>((ms / 10) % 100);
        const uint32_t sec = static_cast<uint32_t>((ms / 1000) % 60);
        const uint32_t min = static_cast<uint32_t>(ms / 60000);
        std::snprintf(out, n, "%02u:%02u.%02u", (unsigned)min, (unsigned)sec, (unsigned)cs);
    };

    for (const auto &lp : laps_) {
        const bool is_fast = (laps_.size() >= 2 && lp.split_ms == min_split && min_split != max_split);
        const bool is_slow = (laps_.size() >= 2 && lp.split_ms == max_split && min_split != max_split);
        lv_obj_t *row = lv_obj_create(lap_list_);
        watch_ui::apply_theme_card(row, is_fast || is_slow, 10);
        lv_obj_set_size(row, 232, 26);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

        char b1[20], b2[20];
        std::snprintf(b1, sizeof(b1), "#%02u", (unsigned)lp.idx);
        lv_obj_t *l1 = lv_label_create(row);
        lv_obj_set_style_text_font(l1, &font_ui_14, 0);
        lv_obj_set_style_text_color(l1, col(is_fast ? watch_ui::C_GREEN : (is_slow ? watch_ui::C_CORAL : t.text_sub)), 0);
        lv_label_set_text(l1, b1);
        lv_obj_align(l1, LV_ALIGN_LEFT_MID, 10, 0);

        if (is_fast || is_slow) {
            lv_obj_t *tag = lv_label_create(row);
            lv_obj_set_style_text_font(tag, &font_ui_14, 0);
            lv_obj_set_style_text_color(tag, col(is_fast ? watch_ui::C_GREEN : watch_ui::C_CORAL), 0);
            lv_label_set_text(tag, is_fast ? "最快" : "最慢");
            lv_obj_align(tag, LV_ALIGN_LEFT_MID, 46, 0);
        }

        fmt_ms(lp.split_ms, b2, sizeof(b2));
        lv_obj_t *l2 = lv_label_create(row);
        lv_obj_set_style_text_font(l2, &font_ui_14, 0);
        lv_obj_set_style_text_color(l2, col(is_fast ? watch_ui::C_GREEN : (is_slow ? watch_ui::C_CORAL : t.text)), 0);
        lv_label_set_text(l2, b2);
        lv_obj_align(l2, LV_ALIGN_RIGHT_MID, -10, 0);
    }
}

void ScreenStopwatch::tick()
{
    if (!is_running_) return;
    const int64_t now = esp_timer_get_time();
    if (last_tick_us_ > 0 && now > last_tick_us_) {
        const auto delta_ms = (now - last_tick_us_) / 1000;
        elapsed_ms_ += static_cast<uint64_t>(delta_ms);
        last_tick_us_ += delta_ms * 1000;
    }
    if (is_active_.load(std::memory_order_acquire)) update_ui(false);
}

void ScreenStopwatch::update_ui(bool update_controls)
{
    const auto &t = watch_ui::theme();
    if (update_controls && start_btn_ && start_label_) {
        lv_obj_set_style_bg_color(start_btn_, col(is_running_ ? 0xF97316 : kStopwatchAmber), 0);
        lv_label_set_text(start_label_, is_running_ ? "暂停" : "开始");
        lv_obj_set_style_text_color(start_label_, col(kStopwatchInk), 0);
    }
    if (update_controls && aux_btn_ && aux_label_) {
        lv_obj_set_style_bg_color(aux_btn_, col(t.surface), 0);
        lv_label_set_text(aux_label_, is_running_ ? "计次" : "重置");
        lv_obj_set_style_text_color(aux_label_, col(t.text), 0);
    }
    if (update_controls && sub_label_) {
        char sbuf[32];
        if (lap_count_ > 0) {
            std::snprintf(sbuf, sizeof(sbuf), "%s · 共 %u 圈",
                          is_running_ ? "计时中" : "已暂停", (unsigned)lap_count_);
            lv_label_set_text(sub_label_, sbuf);
        } else {
            lv_label_set_text(sub_label_, is_running_ ? "计时中" : (elapsed_ms_ > 0 ? "已暂停" : "准备就绪"));
        }
        lv_obj_set_style_text_color(sub_label_, col(is_running_ ? kStopwatchAmber : t.text_sub), 0);
    }
    const uint32_t cs = static_cast<uint32_t>((elapsed_ms_ / 10) % 100);
    const uint32_t sec = static_cast<uint32_t>((elapsed_ms_ / 1000) % 60);
    const uint32_t min = static_cast<uint32_t>((elapsed_ms_ / 60000) % 100);
    char mb[8], sb[8], cb[8];
    std::snprintf(mb, sizeof(mb), "%02u", (unsigned)min);
    std::snprintf(sb, sizeof(sb), "%02u", (unsigned)sec);
    std::snprintf(cb, sizeof(cb), ".%02u", (unsigned)cs);
    if (min_label_ && std::strcmp(lv_label_get_text(min_label_), mb) != 0) lv_label_set_text(min_label_, mb);
    if (sec_label_ && std::strcmp(lv_label_get_text(sec_label_), sb) != 0) lv_label_set_text(sec_label_, sb);
    if (cs_label_ && std::strcmp(lv_label_get_text(cs_label_), cb) != 0) lv_label_set_text(cs_label_, cb);
    const int arc_pct = static_cast<int>((elapsed_ms_ % 60000) * 100 / 60000);
    orbital_ring_.set_progress(arc_pct, kStopwatchAmber);
}

bool ScreenStopwatch::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (root_) watch_ui::apply_screen_bg(root_);
    lv_screen_load(root_);
    tick();
    update_ui(true);

    if (timer_ == nullptr) {
        timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenStopwatch *>(lv_timer_get_user_data(t));
            if (self != nullptr && self->is_active_.load(std::memory_order_acquire)) {
                self->tick();
            }
        }, 50, this);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
        }), false, "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenStopwatch::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
    if (init_screen_) lv_screen_load(init_screen_);
    return true;
}

/* ============================================================================
 * ScreenTimer (Chrono Instrument Countdown + Pomodoro + Compact 3-Roller Custom)
 * ========================================================================== */

namespace {
// One timer per display. Only the UI task touches the ScreenTimer instance;
// keep background status readers independent of LVGL and of the page lifetime.
std::mutex s_timer_snapshot_mu;
ScreenTimer::TimerSnapshot s_timer_view;
int64_t s_timer_anchor_us = 0;

struct CdPreset {
    uint32_t sec;
    const char *label;
};
constexpr CdPreset kCdPresets[] = {
    {30,   "30秒"},
    {60,   "1分"},
    {180,  "3分"},
    {300,  "5分"},
    {600,  "10分"},
    {900,  "15分"},
    {1200, "20分"},
    {1800, "30分"},
    {3600, "1小时"},
};
constexpr int kCdPresetCount = sizeof(kCdPresets) / sizeof(kCdPresets[0]);

struct PomoPreset {
    uint32_t focus_sec;
    uint32_t break_sec;
    uint8_t rounds;
    const char *label;
};
constexpr PomoPreset kPomoPresets[] = {
    {25 * 60, 5 * 60,  4, "25/5"},
    {45 * 60, 10 * 60, 4, "45/10"},
    {50 * 60, 10 * 60, 4, "50/10"},
    {15 * 60, 3 * 60,  4, "15/3"},
    {90 * 60, 20 * 60, 2, "90/20"},
};
constexpr int kPomoPresetCount = sizeof(kPomoPresets) / sizeof(kPomoPresets[0]);
} // namespace

extern void ai_agents_refresh_bt_emote_banner();

ScreenTimer::ScreenTimer()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Timer))
{
    init_screen_ = lv_screen_active();
    build_ui();
    publish_snapshot();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        if (root_) watch_ui::apply_screen_bg(root_);
        if (picker_view_) watch_ui::apply_screen_bg(picker_view_);
        for (int i = 0; i < 3; ++i) {
            if (picker_rollers_[i]) style_timer_roller(picker_rollers_[i]);
        }
        rebuild_presets();
        update_ui(true);
    });
}

ScreenTimer::~ScreenTimer()
{
    {
        std::lock_guard lock(s_timer_snapshot_mu);
        s_timer_view = {};
        s_timer_anchor_us = 0;
    }
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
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

    main_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(main_view_);
    lv_obj_set_size(main_view_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(main_view_, LV_OBJ_FLAG_SCROLLABLE);

    orbital_ring_.attach(main_view_, 348, 4);

    /* Top 2-way Segmented Pill: 倒计时 | 番茄钟 */
    lv_obj_t *seg = lv_obj_create(main_view_);
    watch_ui::style_card(seg, t.surface, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(seg, 166, 32);
    lv_obj_align(seg, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_set_style_pad_all(seg, 3, 0);
    lv_obj_set_style_pad_column(seg, 4, 0);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(seg, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    tab_cd_ = make_pill_btn(seg, 0, 0, 78, 26, "倒计时", kTimerGold, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(Mode::Countdown);
    }, this);
    tab_pomo_ = make_pill_btn(seg, 0, 0, 78, 26, "番茄钟", t.surface, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(Mode::Pomodoro);
    }, this);

    /* Giant MM:SS Readout (font_weather_56 + twin colon dots) */
    mm_ss_row_ = lv_obj_create(main_view_);
    lv_obj_remove_style_all(mm_ss_row_);
    lv_obj_set_size(mm_ss_row_, LV_SIZE_CONTENT, 68);
    lv_obj_set_flex_flow(mm_ss_row_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mm_ss_row_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(mm_ss_row_, 5, 0);
    lv_obj_remove_flag(mm_ss_row_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_align(mm_ss_row_, LV_ALIGN_TOP_MID, 0, 66);

    min_label_ = lv_label_create(mm_ss_row_);
    lv_obj_set_style_text_font(min_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(min_label_, col(t.text), 0);
    lv_label_set_text(min_label_, "03");

    lv_obj_t *ccol = lv_obj_create(mm_ss_row_);
    lv_obj_remove_style_all(ccol);
    lv_obj_set_size(ccol, 8, 26);
    lv_obj_set_flex_flow(ccol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ccol, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(ccol, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    colon_dot1_ = make_colon_dot(ccol, kTimerGold);
    colon_dot2_ = make_colon_dot(ccol, kTimerGold);

    sec_label_ = lv_label_create(mm_ss_row_);
    lv_obj_set_style_text_font(sec_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(sec_label_, col(t.text), 0);
    lv_label_set_text(sec_label_, "00");

    /* Fallback HH:MM:SS readout for >= 1 hour durations */
    hms_label_ = lv_label_create(main_view_);
    lv_obj_set_style_text_font(hms_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(hms_label_, col(t.text), 0);
    lv_label_set_text(hms_label_, "01:00:00");
    lv_obj_align(hms_label_, LV_ALIGN_TOP_MID, 0, 84);
    lv_obj_add_flag(hms_label_, LV_OBJ_FLAG_HIDDEN);

    sub_label_ = lv_label_create(main_view_);
    lv_obj_set_style_text_font(sub_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(sub_label_, col(t.text_sub), 0);
    lv_label_set_text(sub_label_, "准备就绪");
    lv_obj_align(sub_label_, LV_ALIGN_TOP_MID, 0, 140);

    /* Pomodoro Round Progress Dots (up to 8 dots) */
    pomo_dots_row_ = lv_obj_create(main_view_);
    lv_obj_remove_style_all(pomo_dots_row_);
    lv_obj_set_size(pomo_dots_row_, LV_SIZE_CONTENT, 12);
    lv_obj_set_flex_flow(pomo_dots_row_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pomo_dots_row_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(pomo_dots_row_, 7, 0);
    lv_obj_remove_flag(pomo_dots_row_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_align(pomo_dots_row_, LV_ALIGN_TOP_MID, 0, 162);
    for (int i = 0; i < 8; ++i) {
        pomo_dots_[i] = make_colon_dot(pomo_dots_row_, t.rim);
        lv_obj_set_size(pomo_dots_[i], 7, 7);
    }
    lv_obj_add_flag(pomo_dots_row_, LV_OBJ_FLAG_HIDDEN);

    /* Horizontal Scrollable Preset Strip (9 Countdown or 5 Pomodoro + 自定义) */
    preset_strip_ = lv_obj_create(main_view_);
    lv_obj_remove_style_all(preset_strip_);
    lv_obj_set_size(preset_strip_, 276, 36);
    lv_obj_align(preset_strip_, LV_ALIGN_TOP_MID, 0, 186);
    lv_obj_set_flex_flow(preset_strip_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(preset_strip_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(preset_strip_, 12, 0);
    lv_obj_set_style_pad_column(preset_strip_, 6, 0);
    lv_obj_add_flag(preset_strip_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(preset_strip_, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(preset_strip_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(preset_strip_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* Skip Phase Button (shown only during active Pomodoro cycle) */
    skip_btn_ = watch_ui::create_solid_pill(main_view_, "跳过本段", t.surface_hi, t.text, 108, 30);
    lv_obj_align(skip_btn_, LV_ALIGN_TOP_MID, 0, 189);
    lv_obj_add_flag(skip_btn_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN));
    lv_obj_add_event_cb(skip_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->skip_pomo_phase();
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Symmetrical Bottom Twin Circular Controls (56x56 inside R_safe <= 168) */
    reset_btn_ = make_round_ctrl_btn(main_view_, 110, 246, 56, "重置", t.surface, t.text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->set_mode(self->mode_);
    }, this);

    start_btn_ = make_round_ctrl_btn(main_view_, 194, 246, 56, "开始", kTimerGold, kStopwatchInk, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->toggle_running();
    }, this, &start_label_);

    /* ---------------- Compact Custom Picker Sub-View (Zero Wrapping!) ---------------- */
    picker_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(picker_view_);
    lv_obj_set_size(picker_view_, 360, 360);
    watch_ui::apply_screen_bg(picker_view_);
    lv_obj_remove_flag(picker_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(picker_view_, LV_OBJ_FLAG_HIDDEN);

    picker_title_ = lv_label_create(picker_view_);
    lv_obj_set_style_text_font(picker_title_, &font_ui_20, 0);
    lv_obj_set_style_text_color(picker_title_, col(t.text), 0);
    lv_obj_set_height(picker_title_, lv_font_get_line_height(&font_ui_20));
    lv_label_set_text(picker_title_, "自定义时长");
    lv_obj_align(picker_title_, LV_ALIGN_TOP_MID, 0, 24);

    constexpr int kRW = 68;
    constexpr int kRGap = 8;
    constexpr int kRX0 = (360 - (3 * kRW + 2 * kRGap)) / 2;
    for (int i = 0; i < 3; ++i) {
        const int x = kRX0 + i * (kRW + kRGap);
        lv_obj_t *cl = lv_label_create(picker_view_);
        lv_obj_set_style_text_font(cl, &font_ui_14, 0);
        lv_obj_set_style_text_color(cl, col(t.text_sub), 0);
        lv_obj_set_width(cl, kRW);
        lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(cl, i == 0 ? "时" : (i == 1 ? "分" : "秒"));
        lv_obj_set_pos(cl, x, 54);
        picker_col_lbls_[i] = cl;

        lv_obj_t *r = lv_roller_create(picker_view_);
        lv_roller_set_visible_row_count(r, 3);
        lv_obj_set_size(r, kRW, 118);
        lv_obj_set_pos(r, x, 78);
        style_timer_roller(r);
        lv_obj_add_event_cb(r, [](lv_event_t *) {
            Display::get_instance().notify_scroll_activity();
        }, LV_EVENT_SCROLL, nullptr);
        picker_rollers_[i] = r;
    }

    lv_obj_t *p_cancel = watch_ui::create_solid_pill(picker_view_, "取消", t.surface, t.text, 82, 38);
    lv_obj_set_pos(p_cancel, 90, 246);
    lv_obj_add_flag(p_cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(p_cancel, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->open_picker(false);
    }, LV_EVENT_SHORT_CLICKED, this);

    picker_ok_btn_ = watch_ui::create_solid_pill(picker_view_, "确定", kTimerGold, kStopwatchInk, 90, 38, &picker_ok_lbl_);
    lv_obj_set_pos(picker_ok_btn_, 180, 246);
    lv_obj_add_flag(picker_ok_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(picker_ok_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->apply_picker();
    }, LV_EVENT_SHORT_CLICKED, this);

    rebuild_presets();
}

void ScreenTimer::destroy_ui()
{
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = main_view_ = tab_cd_ = tab_pomo_ = mm_ss_row_ = min_label_ = sec_label_ = nullptr;
    colon_dot1_ = colon_dot2_ = hms_label_ = sub_label_ = pomo_dots_row_ = nullptr;
    for (int i = 0; i < 8; ++i) pomo_dots_[i] = nullptr;
    preset_strip_ = skip_btn_ = start_btn_ = start_label_ = reset_btn_ = nullptr;
    picker_view_ = picker_title_ = picker_ok_btn_ = picker_ok_lbl_ = nullptr;
    for (int i = 0; i < 3; ++i) {
        picker_col_lbls_[i] = nullptr;
        picker_rollers_[i] = nullptr;
    }
}

void ScreenTimer::handle_back()
{
    if (picker_open_) open_picker(false);
}

void ScreenTimer::open_picker(bool open)
{
    picker_open_ = open;
    if (!picker_view_) return;
    if (!open) {
        lv_obj_add_flag(picker_view_, LV_OBJ_FLAG_HIDDEN);
        if (main_view_) lv_obj_remove_flag(main_view_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (is_running_) toggle_running();
    const auto &t = watch_ui::theme();
    if (mode_ == Mode::Countdown) {
        if (picker_title_) lv_label_set_text(picker_title_, "自定义时长");
        const char *hdr[3] = {"时", "分", "秒"};
        for (int i = 0; i < 3; ++i) {
            if (picker_col_lbls_[i]) lv_label_set_text(picker_col_lbls_[i], hdr[i]);
        }
        const uint32_t tot = static_cast<uint32_t>(target_ms_ / 1000ULL);
        const uint32_t hh = std::min<uint32_t>(23, tot / 3600);
        const uint32_t mm = (tot / 60) % 60;
        const uint32_t ss = tot % 60;
        lv_roller_set_options(picker_rollers_[0], opts_00_23(), LV_ROLLER_MODE_INFINITE);
        lv_roller_set_options(picker_rollers_[1], opts_00_59(), LV_ROLLER_MODE_INFINITE);
        lv_roller_set_options(picker_rollers_[2], opts_00_59(), LV_ROLLER_MODE_INFINITE);
        lv_roller_set_selected(picker_rollers_[0], hh, LV_ANIM_OFF);
        lv_roller_set_selected(picker_rollers_[1], mm, LV_ANIM_OFF);
        lv_roller_set_selected(picker_rollers_[2], ss, LV_ANIM_OFF);
        if (picker_ok_btn_) lv_obj_set_style_bg_color(picker_ok_btn_, col(kTimerGold), 0);
        if (picker_ok_lbl_) lv_obj_set_style_text_color(picker_ok_lbl_, col(kStopwatchInk), 0);
    } else {
        if (picker_title_) lv_label_set_text(picker_title_, "自定义番茄");
        const char *hdr[3] = {"专注", "休息", "轮数"};
        for (int i = 0; i < 3; ++i) {
            if (picker_col_lbls_[i]) lv_label_set_text(picker_col_lbls_[i], hdr[i]);
        }
        lv_roller_set_options(picker_rollers_[0], kPomoFocusOpts, LV_ROLLER_MODE_NORMAL);
        lv_roller_set_options(picker_rollers_[1], kPomoBreakOpts, LV_ROLLER_MODE_NORMAL);
        lv_roller_set_options(picker_rollers_[2], kPomoRoundOpts, LV_ROLLER_MODE_NORMAL);
        auto find_idx = [](const auto *arr, size_t n, uint32_t val) -> uint32_t {
            uint32_t best = 0;
            for (size_t i = 0; i < n; ++i) {
                if (arr[i] == val) return static_cast<uint32_t>(i);
            }
            return best;
        };
        lv_roller_set_selected(picker_rollers_[0],
                               find_idx(kPomoFocusChoices, sizeof(kPomoFocusChoices) / sizeof(kPomoFocusChoices[0]),
                                        pomo_focus_sec_ / 60), LV_ANIM_OFF);
        lv_roller_set_selected(picker_rollers_[1],
                               find_idx(kPomoBreakChoices, sizeof(kPomoBreakChoices) / sizeof(kPomoBreakChoices[0]),
                                        pomo_break_sec_ / 60), LV_ANIM_OFF);
        lv_roller_set_selected(picker_rollers_[2],
                               find_idx(kPomoRoundChoices, sizeof(kPomoRoundChoices) / sizeof(kPomoRoundChoices[0]),
                                        pomo_total_rounds_), LV_ANIM_OFF);
        if (picker_ok_btn_) lv_obj_set_style_bg_color(picker_ok_btn_, col(kPomoFocusColor), 0);
        if (picker_ok_lbl_) lv_obj_set_style_text_color(picker_ok_lbl_, col(0xFFFFFF), 0);
    }
    watch_ui::apply_screen_bg(picker_view_);
    for (int i = 0; i < 3; ++i) {
        if (picker_col_lbls_[i]) lv_obj_set_style_text_color(picker_col_lbls_[i], col(t.text_sub), 0);
        if (picker_rollers_[i]) style_timer_roller(picker_rollers_[i]);
    }
    if (main_view_) lv_obj_add_flag(main_view_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(picker_view_, LV_OBJ_FLAG_HIDDEN);
    watch_ui::slide_in_y(picker_view_, 14, 140);
}

void ScreenTimer::apply_picker()
{
    if (mode_ == Mode::Countdown) {
        const uint32_t hh = lv_roller_get_selected(picker_rollers_[0]) % 24;
        const uint32_t mm = lv_roller_get_selected(picker_rollers_[1]) % 60;
        const uint32_t ss = lv_roller_get_selected(picker_rollers_[2]) % 60;
        uint32_t total = hh * 3600 + mm * 60 + ss;
        if (total < 5) total = 10;
        select_countdown_sec(total, -1);
    } else {
        const uint32_t fi = std::min<uint32_t>(lv_roller_get_selected(picker_rollers_[0]),
                                               sizeof(kPomoFocusChoices) / sizeof(kPomoFocusChoices[0]) - 1);
        const uint32_t bi = std::min<uint32_t>(lv_roller_get_selected(picker_rollers_[1]),
                                               sizeof(kPomoBreakChoices) / sizeof(kPomoBreakChoices[0]) - 1);
        const uint32_t ri = std::min<uint32_t>(lv_roller_get_selected(picker_rollers_[2]),
                                               sizeof(kPomoRoundChoices) / sizeof(kPomoRoundChoices[0]) - 1);
        select_pomodoro_cfg(kPomoFocusChoices[fi] * 60, kPomoBreakChoices[bi] * 60, kPomoRoundChoices[ri], -1);
    }
    open_picker(false);
}

void ScreenTimer::select_countdown_sec(uint32_t sec, int preset_idx)
{
    cancel_alarm();
    stop_emote_sync_timer();
    is_running_ = false;
    finished_ = false;
    elapsed_ms_ = 0;
    preset_idx_ = preset_idx;
    target_ms_ = static_cast<uint64_t>(sec) * 1000ULL;
    rebuild_presets();
    update_ui(true);
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::select_pomodoro_cfg(uint32_t focus_sec, uint32_t break_sec, uint8_t rounds, int preset_idx)
{
    cancel_alarm();
    stop_emote_sync_timer();
    is_running_ = false;
    finished_ = false;
    elapsed_ms_ = 0;
    pomo_is_break_ = false;
    pomo_round_ = 1;
    pomo_focus_sec_ = focus_sec;
    pomo_break_sec_ = break_sec;
    pomo_total_rounds_ = std::clamp<uint8_t>(rounds, 1, 8);
    pomo_preset_idx_ = preset_idx;
    target_ms_ = static_cast<uint64_t>(pomo_focus_sec_) * 1000ULL;
    rebuild_presets();
    update_ui(true);
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::rebuild_presets()
{
    if (!preset_strip_) return;
    lv_obj_clean(preset_strip_);
    const auto &t = watch_ui::theme();
    const uint32_t accent = (mode_ == Mode::Pomodoro) ? kPomoFocusColor : kTimerGold;
    const uint32_t accent_fg = (mode_ == Mode::Pomodoro) ? 0xFFFFFF : kStopwatchInk;

    auto add_chip = [&](const char *txt, bool active, intptr_t tag, lv_event_cb_t cb) {
        lv_obj_t *b = lv_obj_create(preset_strip_);
        watch_ui::style_card(b, active ? accent : t.surface, 15, 0);
        lv_obj_set_size(b, LV_SIZE_CONTENT, 30);
        lv_obj_set_style_pad_hor(b, 12, 0);
        lv_obj_add_flag(b, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
        lv_obj_set_user_data(b, reinterpret_cast<void *>(tag));
        lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(active ? accent_fg : t.text), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
    };

    if (mode_ == Mode::Countdown) {
        for (int i = 0; i < kCdPresetCount; ++i) {
            add_chip(kCdPresets[i].label, preset_idx_ == i, i, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e));
                auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                if (!self || !btn) return;
                const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
                if (idx >= 0 && idx < kCdPresetCount) self->select_countdown_sec(kCdPresets[idx].sec, idx);
            });
        }
        add_chip("自定义", preset_idx_ < 0, -1, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->open_picker(true);
        });
    } else {
        for (int i = 0; i < kPomoPresetCount; ++i) {
            add_chip(kPomoPresets[i].label, pomo_preset_idx_ == i, i, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e));
                auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                if (!self || !btn) return;
                const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
                if (idx >= 0 && idx < kPomoPresetCount) {
                    const auto &p = kPomoPresets[idx];
                    self->select_pomodoro_cfg(p.focus_sec, p.break_sec, p.rounds, idx);
                }
            });
        }
        add_chip("自定义", pomo_preset_idx_ < 0, -1, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            if (auto *self = static_cast<ScreenTimer *>(lv_event_get_user_data(e))) self->open_picker(true);
        });
    }
}

void ScreenTimer::skip_pomo_phase()
{
    if (mode_ != Mode::Pomodoro) return;
    cancel_alarm();
    stop_emote_sync_timer();
    is_running_ = false;
    finished_ = false;
    elapsed_ms_ = 0;
    if (!pomo_is_break_) {
        pomo_is_break_ = true;
        target_ms_ = static_cast<uint64_t>(pomo_break_sec_) * 1000ULL;
    } else {
        pomo_is_break_ = false;
        pomo_round_ = (pomo_round_ < pomo_total_rounds_) ? static_cast<uint8_t>(pomo_round_ + 1) : 1;
        target_ms_ = static_cast<uint64_t>(pomo_focus_sec_) * 1000ULL;
    }
    update_ui(true);
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::start_emote_sync_timer()
{
    if (emote_sync_timer_ == nullptr) {
        esp_timer_create_args_t args{};
        args.callback = [](void *) {
            ai_agents_refresh_bt_emote_banner();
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
    open_picker(false);
    cancel_alarm();
    stop_emote_sync_timer();
    mode_ = mode;
    is_running_ = false;
    finished_ = false;
    elapsed_ms_ = 0;
    if (mode_ == Mode::Pomodoro) {
        pomo_is_break_ = false;
        pomo_round_ = 1;
        target_ms_ = static_cast<uint64_t>(pomo_focus_sec_) * 1000ULL;
    } else {
        if (preset_idx_ >= 0 && preset_idx_ < kCdPresetCount) {
            target_ms_ = static_cast<uint64_t>(kCdPresets[preset_idx_].sec) * 1000ULL;
        }
    }
    rebuild_presets();
    update_ui(true);
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::control(const std::string &action, uint32_t seconds)
{
    if (action == "start") {
        set_mode(Mode::Countdown);
        preset_idx_ = -1;
        for (int i = 0; i < kCdPresetCount; ++i) {
            if (kCdPresets[i].sec == seconds) preset_idx_ = i;
        }
        target_ms_ = uint64_t(seconds) * 1000ULL;
        rebuild_presets();
        toggle_running();
    } else if (action == "pomodoro") {
        set_mode(Mode::Pomodoro);
        if (seconds >= 60) {
            pomo_focus_sec_ = seconds;
            target_ms_ = uint64_t(seconds) * 1000ULL;
        }
        toggle_running();
    } else if (action == "pomodoro_break") {
        set_mode(Mode::Pomodoro);
        pomo_is_break_ = true;
        target_ms_ = (seconds >= 30)
                     ? (uint64_t(seconds) * 1000ULL)
                     : (static_cast<uint64_t>(pomo_break_sec_) * 1000ULL);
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
            update_ui(true);
        }
    }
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
        update_ui(true);
        ai_agents_refresh_bt_emote_banner();
    }
}

void ScreenTimer::toggle_running()
{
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
        schedule_alarm();
        start_emote_sync_timer();
    }
    update_ui(true);
    ai_agents_refresh_bt_emote_banner();
}

void ScreenTimer::tick()
{
    if (!is_running_) return;
    const int64_t now = esp_timer_get_time();
    if (last_tick_us_ > 0 && now > last_tick_us_) {
        const auto delta_ms = (now - last_tick_us_) / 1000;
        elapsed_ms_ += static_cast<uint64_t>(delta_ms);
        last_tick_us_ += delta_ms * 1000;
    }

    if (elapsed_ms_ >= target_ms_) {
        is_running_ = false;
        cancel_alarm();
        stop_emote_sync_timer();
        watch_alarm::AlarmManager::get_instance().play_timer_tone();
        if (mode_ == Mode::Pomodoro) {
            char nbuf[96];
            if (!pomo_is_break_) {
                std::snprintf(nbuf, sizeof(nbuf), "第 %u/%u 轮专注完成，休息 %lu 分钟",
                              (unsigned)pomo_round_, (unsigned)pomo_total_rounds_,
                              (unsigned long)(pomo_break_sec_ / 60));
                watch_alarm::AlarmManager::get_instance().push_notification("番茄专注完成", nbuf, "番茄钟");
                pomo_is_break_ = true;
                elapsed_ms_ = 0;
                finished_ = false;
                target_ms_ = static_cast<uint64_t>(pomo_break_sec_) * 1000ULL;
            } else {
                if (pomo_round_ < pomo_total_rounds_) ++pomo_round_;
                else pomo_round_ = 1;
                std::snprintf(nbuf, sizeof(nbuf), "休息结束，准备第 %u/%u 轮专注",
                              (unsigned)pomo_round_, (unsigned)pomo_total_rounds_);
                watch_alarm::AlarmManager::get_instance().push_notification("番茄休息结束", nbuf, "番茄钟");
                pomo_is_break_ = false;
                elapsed_ms_ = 0;
                finished_ = false;
                target_ms_ = static_cast<uint64_t>(pomo_focus_sec_) * 1000ULL;
            }
        } else {
            elapsed_ms_ = target_ms_;
            finished_ = true;
            watch_alarm::AlarmManager::get_instance().push_notification("计时结束", "倒计时已到达设定时间", "计时器");
        }
        publish_snapshot(); // Also runs when the alarm finishes off screen.
        ai_agents_refresh_bt_emote_banner();
    }
    if (is_active_.load(std::memory_order_acquire)) update_ui(!is_running_);
}

void ScreenTimer::publish_snapshot() const
{
    TimerSnapshot s{};
    s.is_countdown = (mode_ == Mode::Countdown);
    s.is_pomodoro = (mode_ == Mode::Pomodoro);
    s.is_break = pomo_is_break_;
    s.round = pomo_round_;
    s.running = is_running_;
    s.finished = finished_;
    s.target_ms = target_ms_;
    s.remaining_ms = elapsed_ms_ < target_ms_ ? target_ms_ - elapsed_ms_ : 0;
    std::lock_guard lock(s_timer_snapshot_mu);
    s_timer_view = s;
    s_timer_anchor_us = last_tick_us_;
}

ScreenTimer::TimerSnapshot ScreenTimer::snapshot()
{
    TimerSnapshot s;
    int64_t anchor;
    {
        std::lock_guard lock(s_timer_snapshot_mu);
        s = s_timer_view;
        anchor = s_timer_anchor_us;
    }
    if (s.running && anchor > 0) {
        const int64_t now = esp_timer_get_time();
        if (now > anchor) {
            const auto delta = static_cast<uint64_t>((now - anchor) / 1000);
            s.remaining_ms = delta < s.remaining_ms ? s.remaining_ms - delta : 0;
        }
    }
    return s;
}

void ScreenTimer::update_ui(bool update_controls)
{
    publish_snapshot();
    const auto &t = watch_ui::theme();
    const uint32_t active_accent = (mode_ == Mode::Pomodoro)
                                   ? (pomo_is_break_ ? t.success : kPomoFocusColor)
                                   : kTimerGold;
    const uint32_t active_fg = (mode_ == Mode::Pomodoro && !pomo_is_break_) ? 0xFFFFFF : kStopwatchInk;

    if (update_controls && tab_cd_ && tab_pomo_) {
        auto style_tab = [&](lv_obj_t *btn, bool on, uint32_t bg, uint32_t fg) {
            lv_obj_set_style_bg_color(btn, col(on ? bg : t.surface), 0);
            if (lv_obj_t *l = lv_obj_get_child(btn, 0)) {
                lv_obj_set_style_text_color(l, col(on ? fg : t.text_sub), 0);
            }
        };
        style_tab(tab_cd_, mode_ == Mode::Countdown, kTimerGold, kStopwatchInk);
        style_tab(tab_pomo_, mode_ == Mode::Pomodoro, active_accent, active_fg);
    }
    if (update_controls && colon_dot1_ && colon_dot2_) {
        lv_obj_set_style_bg_color(colon_dot1_, col(active_accent), 0);
        lv_obj_set_style_bg_color(colon_dot2_, col(active_accent), 0);
    }
    if (update_controls && start_btn_ && start_label_) {
        lv_obj_set_style_bg_color(start_btn_, col(active_accent), 0);
        const char *btn_txt = is_running_ ? "暂停"
                              : ((mode_ == Mode::Pomodoro && elapsed_ms_ == 0 && pomo_is_break_) ? "休息" : "开始");
        lv_label_set_text(start_label_, btn_txt);
        lv_obj_set_style_text_color(start_label_, col(active_fg), 0);
    }
    if (update_controls && reset_btn_) {
        lv_obj_set_style_bg_color(reset_btn_, col(t.surface), 0);
    }

    /* Pomodoro dots + preset strip vs skip button */
    if (update_controls && pomo_dots_row_) {
        if (mode_ == Mode::Pomodoro) {
            lv_obj_remove_flag(pomo_dots_row_, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < 8; ++i) {
                if (!pomo_dots_[i]) continue;
                if (i < pomo_total_rounds_) {
                    lv_obj_remove_flag(pomo_dots_[i], LV_OBJ_FLAG_HIDDEN);
                    uint32_t dc = t.rim;
                    if (i + 1 < pomo_round_) dc = t.success;
                    else if (i + 1 == pomo_round_) dc = active_accent;
                    lv_obj_set_style_bg_color(pomo_dots_[i], col(dc), 0);
                } else {
                    lv_obj_add_flag(pomo_dots_[i], LV_OBJ_FLAG_HIDDEN);
                }
            }
        } else {
            lv_obj_add_flag(pomo_dots_row_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (update_controls && preset_strip_ && skip_btn_) {
        const bool show_skip = (mode_ == Mode::Pomodoro) && (is_running_ || elapsed_ms_ > 0 || pomo_is_break_);
        if (show_skip) {
            lv_obj_add_flag(preset_strip_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(skip_btn_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(preset_strip_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(skip_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    const uint64_t rem = (elapsed_ms_ < target_ms_) ? (target_ms_ - elapsed_ms_) : 0;
    const uint32_t total_sec = static_cast<uint32_t>((rem + 999) / 1000);
    const int arc_pct = target_ms_ > 0 ? static_cast<int>(rem * 100 / target_ms_) : 0;

    if (total_sec >= 3600) {
        if (mm_ss_row_) lv_obj_add_flag(mm_ss_row_, LV_OBJ_FLAG_HIDDEN);
        if (hms_label_) {
            lv_obj_remove_flag(hms_label_, LV_OBJ_FLAG_HIDDEN);
            char hbuf[20];
            std::snprintf(hbuf, sizeof(hbuf), "%02u:%02u:%02u",
                          (unsigned)(total_sec / 3600), (unsigned)((total_sec / 60) % 60), (unsigned)(total_sec % 60));
            if (std::strcmp(lv_label_get_text(hms_label_), hbuf) != 0) lv_label_set_text(hms_label_, hbuf);
        }
    } else {
        if (hms_label_) lv_obj_add_flag(hms_label_, LV_OBJ_FLAG_HIDDEN);
        if (mm_ss_row_) lv_obj_remove_flag(mm_ss_row_, LV_OBJ_FLAG_HIDDEN);
        char mb[8], sb[8];
        std::snprintf(mb, sizeof(mb), "%02u", (unsigned)(total_sec / 60));
        std::snprintf(sb, sizeof(sb), "%02u", (unsigned)(total_sec % 60));
        if (min_label_ && std::strcmp(lv_label_get_text(min_label_), mb) != 0) lv_label_set_text(min_label_, mb);
        if (sec_label_ && std::strcmp(lv_label_get_text(sec_label_), sb) != 0) lv_label_set_text(sec_label_, sb);
    }
    orbital_ring_.set_progress(arc_pct, finished_ ? t.success : active_accent);

    if (update_controls && sub_label_) {
        char sbuf[48];
        if (mode_ == Mode::Pomodoro) {
            const char *phase = pomo_is_break_ ? (is_running_ ? "休息中" : (elapsed_ms_ > 0 ? "休息暂停" : "准备休息"))
                                               : (is_running_ ? "专注中" : (elapsed_ms_ > 0 ? "专注暂停" : "准备专注"));
            std::snprintf(sbuf, sizeof(sbuf), "第 %u/%u 轮 · %s",
                          (unsigned)pomo_round_, (unsigned)pomo_total_rounds_, phase);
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
    open_picker(false);
    lv_screen_load(root_);
    tick();
    update_ui(true);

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

/* ScreenGame (Game Hub + 6 Games + Records) now lives in game_hub.cpp */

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
