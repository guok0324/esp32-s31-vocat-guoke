/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "minus_one.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "private/utils.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/media/music_session.hpp"
#include "modules/weather/weather_service.hpp"

using namespace esp_brookesia;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

static constexpr const char *kWdays[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

/* Circular-safe stacked deck filling y = 152..302 cleanly (eliminating bottom void):
 * - Top centered date pill:  y = 18..46   (W = 164 <= W_safe(30) = 168)
 * - Weather Hero Card:       y = 54..142  (W = 252, H = 88; strictly inside R_safe=172)
 * - Front stacked card:      y = 152..266 (W = 268, H = 114)
 * - Behind peek layers:      +18 px each  (bottom reaches 284, 302; widths 240, 212) */
constexpr int kHeroW      = 252;
constexpr int kHeroH      = 88;
constexpr int kHeroY      = 54;
constexpr int kDeckBaseY  = 152;
constexpr int kCardH      = 114;
constexpr int kCardStride = 124;
constexpr int kFullW      = 268;
constexpr int kPeekStepY  = 18;
constexpr int kPeekShrink = 28;

} // namespace

ScreenMinusOne::ScreenMinusOne()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
    });
}

ScreenMinusOne::~ScreenMinusOne()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenMinusOne::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(root_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    bg_emote_img_ = lv_image_create(root_);
    lv_obj_set_pos(bg_emote_img_, 0, 0);
    lv_obj_set_size(bg_emote_img_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    /* Signature Watch OS v4.0 rotating perimeter orbital ring */
    orbital_ring_.attach(panel_, 344, 3);

    scroll_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(scroll_);
    lv_obj_set_size(scroll_, 360, 360);
    lv_obj_set_pos(scroll_, 0, 0);
    lv_obj_add_flag(scroll_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(scroll_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(scroll_, [](lv_event_t *e) {
        Display::get_instance().notify_scroll_activity();
        auto *self = static_cast<ScreenMinusOne *>(lv_event_get_user_data(e));
        if (self) self->layout_stacked_deck(false);
    }, LV_EVENT_SCROLL, this);

    /* Scroll range lets all 3 stacked cards rise smoothly into center focus */
    lv_obj_t *spacer = lv_obj_create(scroll_);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_size(spacer, 1, kDeckBaseY + kCardCount * kCardStride + 96);
    lv_obj_set_pos(spacer, 0, 0);
    lv_obj_remove_flag(spacer, LV_OBJ_FLAG_CLICKABLE);

    /* ================= Top Centered Date Pill (Zero Bezel Clipping) ================= */
    date_pill_ = watch_ui::create_top_pill(scroll_, "11月25日 · 周三", 18, 164, &date_label_, false);

    /* ================= Top Hero Card: Live Caiyun Weather ================= */
    weather_hero_ = lv_obj_create(scroll_);
    lv_obj_remove_style_all(weather_hero_);
    lv_obj_set_size(weather_hero_, kHeroW, kHeroH);
    lv_obj_set_pos(weather_hero_, (360 - kHeroW) / 2, kHeroY);
    lv_obj_add_flag(weather_hero_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(weather_hero_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(weather_hero_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(weather_hero_, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenWeather));
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    weather_ico_ = lv_label_create(weather_hero_);
    lv_obj_set_style_text_font(weather_ico_, &font_icons, 0);
    lv_label_set_text(weather_ico_, WI_CLOUD);
    lv_obj_set_pos(weather_ico_, 16, 17);

    weather_city_label_ = lv_label_create(weather_hero_);
    lv_obj_set_style_text_font(weather_city_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(weather_city_label_, lv_color_white(), 0);
    lv_obj_set_width(weather_city_label_, 116);
    lv_label_set_long_mode(weather_city_label_, LV_LABEL_LONG_DOT);
    lv_label_set_text(weather_city_label_, "实时天气");
    lv_obj_set_pos(weather_city_label_, 44, 14);

    weather_desc_label_ = lv_label_create(weather_hero_);
    lv_obj_set_style_text_font(weather_desc_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(weather_desc_label_, lv_color_hex(0xDCEBFF), 0);
    lv_obj_set_width(weather_desc_label_, 156);
    lv_label_set_long_mode(weather_desc_label_, LV_LABEL_LONG_DOT);
    lv_label_set_text(weather_desc_label_, "点击查看彩云预报");
    lv_obj_set_pos(weather_desc_label_, 16, 52);

    weather_temp_label_ = lv_label_create(weather_hero_);
    lv_obj_set_style_text_font(weather_temp_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(weather_temp_label_, lv_color_white(), 0);
    lv_label_set_text(weather_temp_label_, "--°");
    lv_obj_align(weather_temp_label_, LV_ALIGN_RIGHT_MID, -16, -2);

    /* ================= Stacked Card 2 (Deepest initially): Timer ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kFullW, kCardH);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *) {
            if (Display::get_instance().is_click_allowed()) {
                Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer));
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        deck_cards_[2] = c;

        timer_disc_ = watch_ui::create_solid_icon_disc(
            c, 46, watch_ui::theme().success, 0x000810, WI_TIMER, &font_icons, &timer_disc_ico_);
        lv_obj_align(timer_disc_, LV_ALIGN_LEFT_MID, 18, 0);

        timer_title_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(timer_title_label_, &font_ui_20, 0);
        lv_label_set_text(timer_title_label_, "计时器");
        lv_obj_set_pos(timer_title_label_, 78, 28);

        timer_sub_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(timer_sub_label_, &font_ui_14, 0);
        lv_obj_set_width(timer_sub_label_, 174);
        lv_label_set_long_mode(timer_sub_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(timer_sub_label_, "点击打开秒表或倒计时");
        lv_obj_set_pos(timer_sub_label_, 78, 60);
    }

    /* ================= Stacked Card 1: Alarm (NEVER shows current clock time!) ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kFullW, kCardH);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *) {
            if (Display::get_instance().is_click_allowed()) {
                Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlarm));
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        deck_cards_[1] = c;

        alarm_title_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(alarm_title_label_, &font_ui_28, 0);
        lv_label_set_text(alarm_title_label_, "暂无闹钟");
        lv_obj_set_pos(alarm_title_label_, 18, 24);

        alarm_sub_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(alarm_sub_label_, &font_ui_14, 0);
        lv_obj_set_width(alarm_sub_label_, 176);
        lv_label_set_long_mode(alarm_sub_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(alarm_sub_label_, "点击添加闹钟");
        lv_obj_set_pos(alarm_sub_label_, 18, 66);

        alarm_disc_ = watch_ui::create_solid_icon_disc(
            c, 46, watch_ui::theme().warn, 0x100800, WI_CLOCK, &font_icons, &alarm_disc_ico_);
        lv_obj_align(alarm_disc_, LV_ALIGN_RIGHT_MID, -16, 0);
    }

    /* ================= Stacked Card 0 (Front-most): Mini Music Player ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kFullW, kCardH);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *) {
            if (Display::get_instance().is_click_allowed()) {
                Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMusic));
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        deck_cards_[0] = c;

        /* Solid circular badge hosting live 3-bar KineticEq animation */
        music_disc_ = lv_obj_create(c);
        lv_obj_remove_style_all(music_disc_);
        lv_obj_set_size(music_disc_, 36, 36);
        lv_obj_set_style_radius(music_disc_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(music_disc_, LV_OPA_COVER, 0);
        lv_obj_set_pos(music_disc_, 16, 11);
        lv_obj_remove_flag(music_disc_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(music_disc_, LV_OBJ_FLAG_SCROLLABLE);
        music_eq_.create(music_disc_, 3, 4, 3, 18);
        if (music_eq_.wrap) lv_obj_center(music_eq_.wrap);

        music_title_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(music_title_label_, &font_ui_20, 0);
        lv_obj_set_width(music_title_label_, 146);
        lv_label_set_long_mode(music_title_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(music_title_label_, "待播放");
        lv_obj_set_pos(music_title_label_, 58, 15);

        music_time_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(music_time_label_, &font_ui_14, 0);
        lv_label_set_text(music_time_label_, "00:00");
        lv_obj_align(music_time_label_, LV_ALIGN_TOP_RIGHT, -16, 20);

        auto make_mus_btn = [&](int x, int d, const char *sym, const char *cmd, lv_obj_t **out_lbl = nullptr) {
            lv_obj_t *b = lv_obj_create(c);
            lv_obj_remove_style_all(b);
            lv_obj_set_size(b, d, d);
            lv_obj_set_pos(b, x, 56 + (48 - d) / 2);
            lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_user_data(b, const_cast<char *>(cmd));
            lv_obj_add_event_cb(b, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenMinusOne *>(lv_event_get_user_data(e));
                auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                if (!self || !btn) return;
                const char *cmd_str = static_cast<const char *>(lv_obj_get_user_data(btn));
                if (!cmd_str) return;
                std::string act = cmd_str;
                if (act == "toggle") {
                    const auto snap = media::MusicSession::get_instance().snapshot(false);
                    if (snap.state == media::PlayStatus::Playing || snap.state == media::PlayStatus::Buffering) {
                        act = "pause";
                    } else if (snap.state == media::PlayStatus::Paused) {
                        act = "resume";
                    } else {
                        act = "play";
                    }
                }
                Display::get_instance().post_backend_task([self, act]() {
                    media::MusicSession::get_instance().control(act);
                    Display::get_instance().send_display_task([self]() {
                        if (self && self->is_active_.load(std::memory_order_acquire)) {
                            self->refresh_widgets();
                        }
                    });
                });
            }, LV_EVENT_SHORT_CLICKED, this);

            lv_obj_t *l = lv_label_create(b);
            lv_obj_set_style_text_font(l, &font_icons, 0);
            lv_label_set_text(l, sym);
            lv_obj_center(l);
            if (out_lbl) *out_lbl = l;
            return b;
        };

        music_prev_btn_ = make_mus_btn(30, 44, WI_PREV, "previous");
        music_play_btn_ = make_mus_btn(110, 48, WI_PLAY, "toggle", &music_play_label_);
        music_next_btn_ = make_mus_btn(194, 44, WI_NEXT, "next");
    }

    apply_theme_styles();
    layout_stacked_deck(true);
}

void ScreenMinusOne::apply_theme_styles()
{
    if (!panel_) return;
    const auto &t = watch_ui::theme();

    watch_ui::apply_screen_bg(panel_);
    orbital_ring_.restyle();
    music_eq_.restyle();
    watch_ui::restyle_top_pill(date_pill_, date_label_, false);

    if (weather_hero_) {
        lv_obj_set_style_bg_grad_dir(weather_hero_, LV_GRAD_DIR_NONE, 0);
        lv_obj_set_style_bg_color(weather_hero_, watch_ui::lv_col(t.weather_day), 0);
        lv_obj_set_style_bg_opa(weather_hero_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(weather_hero_, t.card_radius, 0);
        lv_obj_set_style_border_width(weather_hero_, t.card_border_w, 0);
        if (t.card_border_w > 0) {
            lv_obj_set_style_border_color(weather_hero_, watch_ui::lv_col(t.rim), 0);
        }
        watch_ui::apply_theme_press(weather_hero_);
    }
    if (weather_ico_) {
        lv_obj_set_style_text_color(weather_ico_, watch_ui::lv_col(t.warn), 0);
    }

    for (int i = 0; i < kCardCount; ++i) {
        if (!deck_cards_[i]) continue;
        watch_ui::apply_theme_card(deck_cards_[i], i == 0);
        watch_ui::apply_theme_press(deck_cards_[i]);
    }

    if (music_disc_) {
        lv_obj_set_style_bg_color(music_disc_, watch_ui::lv_col(t.surface), 0);
    }
    if (music_disc_ico_) {
        lv_obj_set_style_text_color(music_disc_ico_, watch_ui::lv_col(t.accent_alt_fg), 0);
    }
    if (music_title_label_) lv_obj_set_style_text_color(music_title_label_, watch_ui::lv_col(t.text), 0);
    if (music_time_label_) lv_obj_set_style_text_color(music_time_label_, watch_ui::lv_col(t.text_sub), 0);

    watch_ui::apply_circle_button(music_prev_btn_, t.surface, t.surface_press);
    watch_ui::apply_circle_button(music_next_btn_, t.surface, t.surface_press);
    watch_ui::apply_circle_button(music_play_btn_, t.accent_alt, t.surface_press);
    if (music_prev_btn_) lv_obj_set_style_text_color(lv_obj_get_child(music_prev_btn_, 0), watch_ui::lv_col(t.text), 0);
    if (music_next_btn_) lv_obj_set_style_text_color(lv_obj_get_child(music_next_btn_, 0), watch_ui::lv_col(t.text), 0);
    if (music_play_label_) lv_obj_set_style_text_color(music_play_label_, watch_ui::lv_col(t.accent_alt_fg), 0);

    if (alarm_title_label_) lv_obj_set_style_text_color(alarm_title_label_, watch_ui::lv_col(t.text), 0);
    if (alarm_sub_label_) lv_obj_set_style_text_color(alarm_sub_label_, watch_ui::lv_col(t.text_sub), 0);
    if (alarm_disc_) lv_obj_set_style_bg_color(alarm_disc_, watch_ui::lv_col(t.warn), 0);
    if (alarm_disc_ico_) lv_obj_set_style_text_color(alarm_disc_ico_, lv_color_hex(0x100800), 0);

    if (timer_disc_) lv_obj_set_style_bg_color(timer_disc_, watch_ui::lv_col(t.success), 0);
    if (timer_disc_ico_) lv_obj_set_style_text_color(timer_disc_ico_, lv_color_hex(0x001008), 0);
    if (timer_title_label_) lv_obj_set_style_text_color(timer_title_label_, watch_ui::lv_col(t.text), 0);
    if (timer_sub_label_) lv_obj_set_style_text_color(timer_sub_label_, watch_ui::lv_col(t.text_sub), 0);
}

void ScreenMinusOne::layout_stacked_deck(bool force_z)
{
    if (!scroll_) return;
    const int sy = static_cast<int>(lv_obj_get_scroll_y(scroll_));
    const int anchor_y = sy + kDeckBaseY;

    for (int i = 0; i < kCardCount; ++i) {
        lv_obj_t *c = deck_cards_[i];
        if (!c) continue;

        const int natural_y = kDeckBaseY + i * kCardStride;
        const float behind = static_cast<float>(natural_y - anchor_y) / static_cast<float>(kCardStride);

        int y_pos = natural_y;
        int shrink = 0;
        if (behind > 0.0f) {
            const float depth = std::min(behind, 2.0f);
            y_pos = anchor_y + static_cast<int>(depth * kPeekStepY + 0.5f);
            /* Use even transform_width deltas so LVGL skips child layout re-measurement! */
            shrink = (static_cast<int>(depth * kPeekShrink + 0.5f)) & ~1;
            shrink = std::clamp(shrink, 0, kFullW - 208);
        }

        const int x_base = (360 - kFullW) / 2;
        if (lv_obj_get_style_x(c, LV_PART_MAIN) != x_base ||
            lv_obj_get_style_y(c, LV_PART_MAIN) != y_pos) {
            lv_obj_set_pos(c, x_base, y_pos);
        }
        /* Quantize transform_width to 2px steps so micro-coasting doesn't spam full card redraws */
        const int32_t want_tw = -((shrink / 2) & ~1);
        if (lv_obj_get_style_transform_width(c, LV_PART_MAIN) != want_tw) {
            lv_obj_set_style_transform_width(c, want_tw, LV_PART_MAIN);
        }
    }

    /* CRITICAL 60 FPS FIX: only mutate child Z-order when active card index actually changes! */
    const int front_idx = std::clamp(sy / kCardStride, 0, kCardCount - 1);
    if (force_z || front_idx != last_front_idx_) {
        last_front_idx_ = front_idx;
        for (int i = kCardCount - 1; i >= front_idx; --i) {
            if (deck_cards_[i]) lv_obj_move_foreground(deck_cards_[i]);
        }
        for (int i = 0; i < front_idx; ++i) {
            if (deck_cards_[i]) lv_obj_move_background(deck_cards_[i]);
        }
        if (weather_hero_) lv_obj_move_foreground(weather_hero_);
        if (date_pill_) lv_obj_move_foreground(date_pill_);
    }
}

void ScreenMinusOne::destroy_ui()
{
    orbital_ring_.destroy();
    music_eq_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    bg_emote_img_ = panel_ = scroll_ = date_pill_ = date_label_ = nullptr;
    weather_hero_ = weather_ico_ = weather_city_label_ = weather_desc_label_ = weather_temp_label_ = nullptr;
    for (int i = 0; i < kCardCount; ++i) deck_cards_[i] = nullptr;
    music_disc_ = music_disc_ico_ = music_title_label_ = music_time_label_ = nullptr;
    music_prev_btn_ = music_play_btn_ = music_next_btn_ = music_play_label_ = nullptr;
    alarm_title_label_ = alarm_sub_label_ = alarm_disc_ = alarm_disc_ico_ = nullptr;
    timer_disc_ = timer_disc_ico_ = timer_title_label_ = timer_sub_label_ = nullptr;
}

void ScreenMinusOne::refresh_widgets()
{
    if (!root_) return;
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);

    char buf[64];
    if (tm_now.tm_year + 1900 >= 2024 && date_label_) {
        std::snprintf(buf, sizeof(buf), "%d月%d日 · %s",
                      tm_now.tm_mon + 1, tm_now.tm_mday, kWdays[tm_now.tm_wday % 7]);
        if (std::strcmp(lv_label_get_text(date_label_), buf) != 0) {
            lv_label_set_text(date_label_, buf);
        }
    }

    /* Top Hero: Live Caiyun Weather (NO battery info) */
    if (weather_city_label_ && weather_temp_label_ && weather_desc_label_) {
        const auto ws = watch_weather::WeatherService::get_instance().snapshot();
        const char *cname = ws.city_name.empty() ? "实时天气" : ws.city_name.c_str();
        if (std::strcmp(lv_label_get_text(weather_city_label_), cname) != 0) {
            lv_label_set_text(weather_city_label_, cname);
        }
        if (ws.valid) {
            std::snprintf(buf, sizeof(buf), "%d°", ws.temp);
            if (std::strcmp(lv_label_get_text(weather_temp_label_), buf) != 0) {
                lv_label_set_text(weather_temp_label_, buf);
            }
            std::snprintf(buf, sizeof(buf), "%s · %d~%d°C",
                          ws.skycon_cn.c_str(), ws.min_temp, ws.max_temp);
            if (std::strcmp(lv_label_get_text(weather_desc_label_), buf) != 0) {
                lv_label_set_text(weather_desc_label_, buf);
            }
        } else {
            lv_label_set_text(weather_temp_label_, "--°");
            lv_label_set_text(weather_desc_label_, ws.fetching ? "正在获取天气..." : "点击查看彩云天气");
        }
    }

    /* Card 0: Mini Music */
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    if (music_title_label_) {
        std::string title = msnap.title.empty() ? "待播放" : watch_ui::sanitize_text(msnap.title, &font_ui_20);
        if (title.empty()) title = "待播放";
        if (std::strcmp(lv_label_get_text(music_title_label_), title.c_str()) != 0) {
            lv_label_set_text(music_title_label_, title.c_str());
        }
    }
    if (music_time_label_) {
        const uint32_t s = msnap.elapsed_ms / 1000U;
        std::snprintf(buf, sizeof(buf), "%02lu:%02lu",
                      static_cast<unsigned long>(s / 60U), static_cast<unsigned long>(s % 60U));
        if (std::strcmp(lv_label_get_text(music_time_label_), buf) != 0) {
            lv_label_set_text(music_time_label_, buf);
        }
    }
    if (music_play_label_) {
        const bool playing = (msnap.state == media::PlayStatus::Playing || msnap.state == media::PlayStatus::Buffering);
        lv_label_set_text(music_play_label_, playing ? WI_PAUSE : WI_PLAY);
        if (is_active_.load(std::memory_order_acquire)) {
            music_eq_.set_playing(playing);
        }
    }

    /* Card 1: Alarm — strictly "暂无闹钟" when none set */
    if (alarm_title_label_ && alarm_sub_label_) {
        const auto nearest = watch_alarm::AlarmManager::get_instance().nearest_alarm();
        if (nearest.has_value()) {
            std::snprintf(buf, sizeof(buf), "%02u:%02u", nearest->item.hour, nearest->item.minute);
            lv_label_set_text(alarm_title_label_, buf);
            std::snprintf(buf, sizeof(buf), "%s · %s",
                          watch_alarm::format_repeat_mask(nearest->item.repeat_mask).c_str(),
                          nearest->item.label.c_str());
            lv_label_set_text(alarm_sub_label_, buf);
        } else {
            lv_label_set_text(alarm_title_label_, "暂无闹钟");
            lv_label_set_text(alarm_sub_label_, "点击添加闹钟");
        }
    }

    /* Card 2: Timer */
    if (timer_sub_label_) {
        const auto ts = Display::get_instance().timer_snapshot();
        if (ts.is_countdown && ts.running && ts.remaining_ms > 0) {
            const uint64_t s = (ts.remaining_ms + 999ULL) / 1000ULL;
            std::snprintf(buf, sizeof(buf), "倒计时剩余 %02llu:%02llu",
                          static_cast<unsigned long long>(s / 60ULL),
                          static_cast<unsigned long long>(s % 60ULL));
            lv_label_set_text(timer_sub_label_, buf);
        } else {
            lv_label_set_text(timer_sub_label_, "点击打开秒表或倒计时");
        }
    }
}

void ScreenMinusOne::show_frozen_emote(bool show)
{
    if (!bg_emote_img_) return;
    if (!show) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(bg_emote_img_, 0, 0);
        return;
    }
    const uint8_t *data = nullptr;
    uint32_t w = 0, h = 0;
    if (brookesia_emote_get_frozen_frame(&data, &w, &h) && data && w > 0 && h > 0) {
        bg_emote_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        bg_emote_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        bg_emote_dsc_.header.w = w;
        bg_emote_dsc_.header.h = h;
        bg_emote_dsc_.header.stride = w * 2;
        bg_emote_dsc_.data_size = w * h * 2;
        bg_emote_dsc_.data = data;
        lv_image_set_src(bg_emote_img_, &bg_emote_dsc_);
        lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenMinusOne::set_drag_offset(int offset)
{
    if (!panel_) return;
    if (refresh_timer_) lv_timer_pause(refresh_timer_);
    lv_anim_delete(panel_, nullptr);
    const int clamped = std::clamp(offset, -round_ui::kScreenSize, 0);
    show_frozen_emote(clamped < 0);
    watch_ui::apply_round_dial_drag(panel_, bg_emote_img_, watch_ui::DragAxis::Horizontal, clamped);
}

void ScreenMinusOne::settle_drag(bool commit, bool dismissing)
{
    if (!panel_) {
        Display::get_instance().follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int cur = lv_obj_get_style_x(panel_, LV_PART_MAIN);
    const bool go_emote = dismissing ? commit : !commit;
    const int target = go_emote ? -round_ui::kScreenSize : 0;
    const int dist = std::abs(target - cur);

    if (dist <= 2) {
        lv_obj_set_x(panel_, target);
        watch_ui::reset_round_dial_drag(panel_, bg_emote_img_);
        if (go_emote) {
            /* Keep frozen Emote visible until DrawSource::Emote takes over (zero black flash!) */
            show_frozen_emote(true);
            Display::get_instance().follow_settling_ = false;
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote));
            return;
        }
        show_frozen_emote(false);
        Display::get_instance().follow_settling_ = false;
        if (refresh_timer_) {
            lv_timer_resume(refresh_timer_);
        }
        return;
    }

    show_frozen_emote(true);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, panel_);
    lv_anim_set_user_data(&a, this);
    lv_anim_set_values(&a, cur, target);
    lv_anim_set_duration(&a, std::clamp(dist * 150 / round_ui::kScreenSize + 45, 70, 175));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, [](void *obj, int32_t v) {
        auto *p = static_cast<lv_obj_t *>(obj);
        auto *r = lv_obj_get_parent(p);
        lv_obj_t *bg = (r && lv_obj_get_child_count(r) > 0) ? lv_obj_get_child(r, 0) : nullptr;
        watch_ui::apply_round_dial_drag(p, bg, watch_ui::DragAxis::Horizontal, v);
    });
    lv_anim_set_completed_cb(&a, [](lv_anim_t *anim) {
        auto *self = static_cast<ScreenMinusOne *>(anim->user_data);
        auto &disp = Display::get_instance();
        disp.follow_settling_ = false;
        if (!self || !self->panel_) return;
        const bool went_emote = (lv_obj_get_style_x(self->panel_, LV_PART_MAIN) <= -round_ui::kScreenSize / 2);
        watch_ui::reset_round_dial_drag(self->panel_, self->bg_emote_img_);
        if (went_emote) {
            /* Keep frozen Emote backdrop visible while DrawSource switches to live Emote */
            if (disp.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
            lv_obj_set_x(self->panel_, 0);
        }
        self->show_frozen_emote(false);
        if (self->refresh_timer_) {
            lv_timer_resume(self->refresh_timer_);
        }
    });
    lv_anim_start(&a);
}

bool ScreenMinusOne::on_enter(const std::string &from_state, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    apply_theme_styles();
    if (scroll_) {
        if (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
            saved_scroll_y_ = 0;
        }
        lv_obj_scroll_to_y(scroll_, saved_scroll_y_, LV_ANIM_OFF);
        layout_stacked_deck(true);
    }
    watch_weather::WeatherService::get_instance().request_refresh(false);
    refresh_widgets();

    auto &disp = Display::get_instance();
    const bool follow = disp.is_follow_drag();
    const int init_x = follow ? std::clamp(disp.follow_offset(), -round_ui::kScreenSize, 0)
                              : (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) ? -48 : 0);
    lv_anim_delete(panel_, nullptr);
    show_frozen_emote(follow && init_x < 0);
    watch_ui::apply_round_dial_drag(panel_, bg_emote_img_, watch_ui::DragAxis::Horizontal, init_x);

    lv_screen_load(root_);
    orbital_ring_.start_spin(false);

    if (!refresh_timer_) {
        refresh_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenMinusOne *>(lv_timer_get_user_data(t));
            if (self && self->is_active_.load(std::memory_order_acquire) &&
                !Display::get_instance().is_follow_drag()) {
                self->refresh_widgets();
            }
        }, 1500, this);
    }
    if (follow && refresh_timer_) {
        lv_timer_pause(refresh_timer_);
    } else if (refresh_timer_) {
        lv_timer_resume(refresh_timer_);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        disp.set_active_source_role(Display::DrawSource::Lvgl, [this, follow, init_x]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
            if (!follow && init_x < 0) {
                lv_anim_t a;
                lv_anim_init(&a);
                lv_anim_set_var(&a, panel_);
                lv_anim_set_user_data(&a, this);
                lv_anim_set_values(&a, init_x, 0);
                lv_anim_set_duration(&a, 140);
                lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
                lv_anim_set_exec_cb(&a, [](void *obj, int32_t v) {
                    auto *p = static_cast<lv_obj_t *>(obj);
                    auto *r = lv_obj_get_parent(p);
                    lv_obj_t *bg = (r && lv_obj_get_child_count(r) > 0) ? lv_obj_get_child(r, 0) : nullptr;
                    watch_ui::apply_round_dial_drag(p, bg, watch_ui::DragAxis::Horizontal, v);
                });
                lv_anim_set_completed_cb(&a, [](lv_anim_t *anim) {
                    auto *self = static_cast<ScreenMinusOne *>(anim->user_data);
                    if (self) {
                        watch_ui::reset_round_dial_drag(self->panel_, self->bg_emote_img_);
                        self->show_frozen_emote(false);
                    }
                });
                lv_anim_start(&a);
            }
        }), false, "Failed to activate LVGL display source");

    return true;
}

bool ScreenMinusOne::on_exit(const std::string &to_state, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    orbital_ring_.stop_spin();
    music_eq_.stop();
    if (scroll_) {
        saved_scroll_y_ = lv_obj_get_scroll_y(scroll_);
    }
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    const bool to_emote = (to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        watch_ui::reset_round_dial_drag(panel_, bg_emote_img_);
        if (!to_emote) {
            lv_obj_set_x(panel_, 0);
        }
    }
    if (!to_emote) {
        show_frozen_emote(false);
        if (init_screen_) {
            lv_screen_load(init_screen_);
        }
    }
    return true;
}
