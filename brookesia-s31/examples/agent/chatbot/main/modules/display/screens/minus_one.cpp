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
#include "modules/memo/memo_manager.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/media/music_session.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/power/clock_sync.hpp"
#include "modules/weather/weather_service.hpp"

using namespace esp_brookesia;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

static constexpr const char *kWdays[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

/* Clean non-overlapping circular-safe vertical card flow (zero Z-clipping / zero ring collision):
 * - Pinned top date pill: y = 14..42 (outside scroll_ so cards never scroll over it)
 * - Scrollable viewport:  y = 48..320 (clipped inside the round display)
 * - Card width:           244px (strictly inside circular chord for y = 52..314)
 * - Cards stacked cleanly with 10px gaps: Weather (82) -> Music (108) -> Alarm (86) -> Timer (86) */
constexpr int kCardW      = 244;
constexpr int kHeroH      = 82;
constexpr int kMusicH     = 108;
constexpr int kSmallH     = 86;
constexpr int kCardGap    = 10;
constexpr int kHeroY      = 6;
constexpr int kMusicY     = kHeroY + kHeroH + kCardGap;          /* 98 */
constexpr int kAlarmY     = kMusicY + kMusicH + kCardGap;        /* 216 */
constexpr int kTimerY     = kAlarmY + kSmallH + kCardGap;        /* 312 */
constexpr int kMemoY      = kTimerY + kSmallH + kCardGap;        /* 408 */

} // namespace

ScreenMinusOne::ScreenMinusOne()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::MinusOne))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
        compositor_.mark_dirty();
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


    /* ================= Top Centered Date Pill (Pinned cleanly above scroll viewport) ================= */
    date_pill_ = watch_ui::create_top_pill(panel_, watch_clock::offline_status_label(), 14, 160, &date_label_, false);

    scroll_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(scroll_);
    lv_obj_set_size(scroll_, 360, 272);
    lv_obj_set_pos(scroll_, 0, 48);
    lv_obj_add_flag(scroll_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(scroll_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(scroll_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, this);

    /* Bottom scroll spacer so the lowest card rises comfortably into center focus */
    lv_obj_t *spacer = lv_obj_create(scroll_);
    lv_obj_remove_style_all(spacer);
    lv_obj_set_size(spacer, 1, kMemoY + kSmallH + 56);
    lv_obj_set_pos(spacer, 0, 0);
    lv_obj_remove_flag(spacer, LV_OBJ_FLAG_CLICKABLE);

    /* ================= Top Hero Card: Live Caiyun Weather ================= */
    weather_hero_ = lv_obj_create(scroll_);
    lv_obj_remove_style_all(weather_hero_);
    lv_obj_set_size(weather_hero_, kCardW, kHeroH);
    lv_obj_set_pos(weather_hero_, (360 - kCardW) / 2, kHeroY);
    lv_obj_add_flag(weather_hero_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(weather_hero_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(weather_hero_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(weather_hero_, [](lv_event_t *e) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().reveal_action(e, DisplayAction::OpenWeather);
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

    /* ================= Card 2: Timer (clean non-overlapping slot) ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kCardW, kSmallH);
        lv_obj_set_pos(c, (360 - kCardW) / 2, kTimerY);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *e) {
            if (Display::get_instance().is_click_allowed()) {
                Display::get_instance().reveal_action(e, DisplayAction::OpenTimer);
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        deck_cards_[2] = c;

        timer_disc_ = watch_ui::create_solid_icon_disc(
            c, 42, watch_ui::theme().success, 0x000810, WI_TIMER, &font_icons, &timer_disc_ico_);
        lv_obj_align(timer_disc_, LV_ALIGN_LEFT_MID, 14, 0);

        timer_title_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(timer_title_label_, &font_ui_20, 0);
        lv_label_set_text(timer_title_label_, "计时器");
        lv_obj_set_pos(timer_title_label_, 68, 18);

        timer_sub_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(timer_sub_label_, &font_ui_14, 0);
        lv_obj_set_width(timer_sub_label_, 162);
        lv_label_set_long_mode(timer_sub_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(timer_sub_label_, "秒表 · 倒计 · 番茄钟");
        lv_obj_set_pos(timer_sub_label_, 68, 48);
    }

    /* ================= Card 3: Voice Memos ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kCardW, kSmallH);
        lv_obj_set_pos(c, (360 - kCardW) / 2, kMemoY);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *e) {
            if (Display::get_instance().is_click_allowed()) {
                Display::get_instance().reveal_action(e, DisplayAction::OpenMemo);
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        deck_cards_[3] = c;

        memo_title_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(memo_title_label_, &font_ui_20, 0);
        lv_label_set_text(memo_title_label_, "语音便签");
        lv_obj_set_pos(memo_title_label_, 16, 18);

        memo_sub_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(memo_sub_label_, &font_ui_14, 0);
        lv_obj_set_width(memo_sub_label_, 156);
        lv_label_set_long_mode(memo_sub_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(memo_sub_label_, "点击查看或语音记事");
        lv_obj_set_pos(memo_sub_label_, 16, 48);

        memo_disc_ = watch_ui::create_solid_icon_disc(
            c, 42, watch_ui::theme().accent, 0x000810, WI_PEN, &font_icons, &memo_disc_ico_);
        lv_obj_align(memo_disc_, LV_ALIGN_RIGHT_MID, -14, 0);
    }

    /* ================= Card 1: Alarm (clean non-overlapping slot) ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kCardW, kSmallH);
        lv_obj_set_pos(c, (360 - kCardW) / 2, kAlarmY);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *e) {
            if (Display::get_instance().is_click_allowed()) {
                Display::get_instance().reveal_action(e, DisplayAction::OpenAlarm);
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        deck_cards_[1] = c;

        alarm_title_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(alarm_title_label_, &font_ui_20, 0);
        lv_label_set_text(alarm_title_label_, "暂无闹钟");
        lv_obj_set_pos(alarm_title_label_, 16, 18);

        alarm_sub_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(alarm_sub_label_, &font_ui_14, 0);
        lv_obj_set_width(alarm_sub_label_, 156);
        lv_label_set_long_mode(alarm_sub_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(alarm_sub_label_, "点击添加闹钟");
        lv_obj_set_pos(alarm_sub_label_, 16, 48);

        alarm_disc_ = watch_ui::create_solid_icon_disc(
            c, 42, watch_ui::theme().warn, 0x100800, LV_SYMBOL_BELL, &lv_font_montserrat_14, &alarm_disc_ico_);
        lv_obj_align(alarm_disc_, LV_ALIGN_RIGHT_MID, -14, 0);
    }

    /* ================= Card 0: Mini Music Player (clean non-overlapping slot) ================= */
    {
        lv_obj_t *c = lv_obj_create(scroll_);
        lv_obj_remove_style_all(c);
        lv_obj_set_size(c, kCardW, kMusicH);
        lv_obj_set_pos(c, (360 - kCardW) / 2, kMusicY);
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(c, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(c, [](lv_event_t *e) {
            if (Display::get_instance().is_click_allowed()) {
                const auto source = media::MusicSession::get_instance().snapshot(false).source;
            const bool cloud = source == media::MusicSource::Netease ||
                (source == media::MusicSource::None && watch_config::get().default_music_app == watch_config::MusicApp::Netease);
            Display::get_instance().reveal_action(e, cloud ? DisplayAction::OpenNetease : DisplayAction::OpenMusic);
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
        lv_obj_set_width(music_title_label_, 122);
        lv_label_set_long_mode(music_title_label_, LV_LABEL_LONG_DOT);
        lv_label_set_text(music_title_label_, "待播放");
        lv_obj_set_pos(music_title_label_, 58, 15);

        music_time_label_ = lv_label_create(c);
        lv_obj_set_style_text_font(music_time_label_, &font_ui_14, 0);
        lv_label_set_text(music_time_label_, "00:00");
        lv_obj_align(music_time_label_, LV_ALIGN_TOP_RIGHT, -14, 20);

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
                const auto snap = media::MusicSession::get_instance().snapshot(false);
                if (act == "toggle") {
                    if (snap.state == media::PlayStatus::Playing || snap.state == media::PlayStatus::Buffering) {
                        act = "pause";
                    } else if (snap.state == media::PlayStatus::Paused) {
                        act = "resume";
                    } else {
                        act = "play";
                    }
                }
                Display::get_instance().post_backend_task([self, act, epoch = snap.session_epoch]() {
                    media::MusicSession::get_instance().control(act, epoch);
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

        music_prev_btn_ = make_mus_btn(26, 42, WI_PREV, "previous");
        music_play_btn_ = make_mus_btn(99, 46, WI_PLAY, "toggle", &music_play_label_);
        music_next_btn_ = make_mus_btn(176, 42, WI_NEXT, "next");
    }

    apply_theme_styles();
    layout_stacked_deck(true);
    compositor_.attach(root_, panel_, bg_emote_img_, watch_ui::DragAxis::Horizontal);
}

void ScreenMinusOne::apply_theme_styles()
{
    if (!panel_) return;
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    const auto &t = watch_ui::theme();

    watch_ui::apply_screen_bg(panel_);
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

    if (memo_disc_) lv_obj_set_style_bg_color(memo_disc_, watch_ui::lv_col(t.accent), 0);
    if (memo_disc_ico_) lv_obj_set_style_text_color(memo_disc_ico_, watch_ui::lv_col(t.accent_fg), 0);
    if (memo_title_label_) lv_obj_set_style_text_color(memo_title_label_, watch_ui::lv_col(t.text), 0);
    if (memo_sub_label_) lv_obj_set_style_text_color(memo_sub_label_, watch_ui::lv_col(t.text_sub), 0);
}

void ScreenMinusOne::layout_stacked_deck(bool)
{
    /* Cards use clean non-overlapping vertical layout (zero sibling overlap / zero Z-thrash). */
}

void ScreenMinusOne::destroy_ui()
{
    applied_theme_ = 0xFFFFFFFFu;
    deferred_enter_refresh_ = false;
    compositor_.detach();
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
    memo_disc_ = memo_disc_ico_ = memo_title_label_ = memo_sub_label_ = nullptr;
}

void ScreenMinusOne::refresh_widgets()
{
    if (!root_) return;
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);

    char buf[64];
    if (date_label_) {
        if (watch_clock::is_calibrated()) {
            std::snprintf(buf, sizeof(buf), "%d月%d日 · %s",
                          tm_now.tm_mon + 1, tm_now.tm_mday, kWdays[tm_now.tm_wday % 7]);
            if (std::strcmp(lv_label_get_text(date_label_), buf) != 0) {
                lv_label_set_text(date_label_, buf);
            }
        } else {
            const char *txt = watch_clock::offline_status_label();
            if (std::strcmp(lv_label_get_text(date_label_), txt) != 0) {
                lv_label_set_text(date_label_, txt);
            }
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
            if (std::strcmp(lv_label_get_text(weather_temp_label_), "--°") != 0) {
                lv_label_set_text(weather_temp_label_, "--°");
            }
            const char *desc = ws.fetching ? "正在获取天气..." : "点击查看彩云天气";
            if (std::strcmp(lv_label_get_text(weather_desc_label_), desc) != 0) {
                lv_label_set_text(weather_desc_label_, desc);
            }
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
        const char *icon = playing ? WI_PAUSE : WI_PLAY;
        if (std::strcmp(lv_label_get_text(music_play_label_), icon) != 0) {
            lv_label_set_text(music_play_label_, icon);
        }
        if (is_active_.load(std::memory_order_acquire) && !Display::get_instance().is_follow_drag()) {
            music_eq_.set_playing(playing);
        } else {
            music_eq_.stop();
        }
    }

    /* Card 1: Alarm — strictly "暂无闹钟" when none set */
    if (alarm_title_label_ && alarm_sub_label_) {
        const auto nearest = watch_alarm::AlarmManager::get_instance().nearest_alarm();
        if (nearest.has_value()) {
            std::snprintf(buf, sizeof(buf), "%02u:%02u", nearest->item.hour, nearest->item.minute);
            if (std::strcmp(lv_label_get_text(alarm_title_label_), buf) != 0) {
                lv_label_set_text(alarm_title_label_, buf);
            }
            std::snprintf(buf, sizeof(buf), "%s · %s",
                          watch_alarm::format_repeat_mask(nearest->item.repeat_mask).c_str(),
                          nearest->item.label.c_str());
            if (std::strcmp(lv_label_get_text(alarm_sub_label_), buf) != 0) {
                lv_label_set_text(alarm_sub_label_, buf);
            }
        } else {
            if (std::strcmp(lv_label_get_text(alarm_title_label_), "暂无闹钟") != 0) {
                lv_label_set_text(alarm_title_label_, "暂无闹钟");
            }
            if (std::strcmp(lv_label_get_text(alarm_sub_label_), "点击添加闹钟") != 0) {
                lv_label_set_text(alarm_sub_label_, "点击添加闹钟");
            }
        }
    }

    /* Card 2: Timer / Pomodoro */
    if (timer_title_label_ && timer_sub_label_) {
        const auto ts = Display::get_instance().timer_snapshot();
        const auto &t = watch_ui::theme();
        if (ts.is_pomodoro && ts.running && ts.remaining_ms > 0) {
            const uint64_t s = (ts.remaining_ms + 999ULL) / 1000ULL;
            const char *title = ts.is_break ? "番茄休息" : "番茄专注";
            if (std::strcmp(lv_label_get_text(timer_title_label_), title) != 0) {
                lv_label_set_text(timer_title_label_, title);
            }
            std::snprintf(buf, sizeof(buf), "第%u轮 · 剩余 %02llu:%02llu",
                          static_cast<unsigned>(ts.round),
                          static_cast<unsigned long long>(s / 60ULL),
                          static_cast<unsigned long long>(s % 60ULL));
            if (std::strcmp(lv_label_get_text(timer_sub_label_), buf) != 0) {
                lv_label_set_text(timer_sub_label_, buf);
            }
            if (timer_disc_) lv_obj_set_style_bg_color(timer_disc_, watch_ui::lv_col(ts.is_break ? t.success : 0xFF6B4A), 0);
        } else if (ts.is_countdown && ts.running && ts.remaining_ms > 0) {
            const uint64_t s = (ts.remaining_ms + 999ULL) / 1000ULL;
            if (std::strcmp(lv_label_get_text(timer_title_label_), "计时器") != 0) {
                lv_label_set_text(timer_title_label_, "计时器");
            }
            std::snprintf(buf, sizeof(buf), "倒计时剩余 %02llu:%02llu",
                          static_cast<unsigned long long>(s / 60ULL),
                          static_cast<unsigned long long>(s % 60ULL));
            if (std::strcmp(lv_label_get_text(timer_sub_label_), buf) != 0) {
                lv_label_set_text(timer_sub_label_, buf);
            }
            if (timer_disc_) lv_obj_set_style_bg_color(timer_disc_, watch_ui::lv_col(t.success), 0);
        } else {
            const char *title = ts.is_pomodoro ? "番茄钟" : "计时器";
            if (std::strcmp(lv_label_get_text(timer_title_label_), title) != 0) {
                lv_label_set_text(timer_title_label_, title);
            }
            const char *sub = "秒表 · 倒计 · 番茄钟";
            if (std::strcmp(lv_label_get_text(timer_sub_label_), sub) != 0) {
                lv_label_set_text(timer_sub_label_, sub);
            }
            if (timer_disc_) lv_obj_set_style_bg_color(timer_disc_, watch_ui::lv_col(t.success), 0);
        }
    }

    /* Card 3: Voice Memos */
    if (memo_title_label_ && memo_sub_label_) {
        auto &mm = watch_memo::MemoManager::get_instance();
        const size_t undone = mm.undone_count();
        const auto latest = undone > 0 ? mm.latest_undone() : std::nullopt;
        if (undone > 0 && latest.has_value()) {
            std::snprintf(buf, sizeof(buf), "便签 · %u条", static_cast<unsigned>(undone));
            if (std::strcmp(lv_label_get_text(memo_title_label_), buf) != 0) {
                lv_label_set_text(memo_title_label_, buf);
            }
            const std::string sub = watch_ui::sanitize_text(latest->text, &font_ui_14);
            if (std::strcmp(lv_label_get_text(memo_sub_label_), sub.c_str()) != 0) {
                lv_label_set_text(memo_sub_label_, sub.c_str());
            }
        } else {
            if (std::strcmp(lv_label_get_text(memo_title_label_), "语音便签") != 0) {
                lv_label_set_text(memo_title_label_, "语音便签");
            }
            const char *sub = "暂无待办 · 点击记一条";
            if (std::strcmp(lv_label_get_text(memo_sub_label_), sub) != 0) {
                lv_label_set_text(memo_sub_label_, sub);
            }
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

void ScreenMinusOne::mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling)
{
    if (!is_active_.load(std::memory_order_acquire)) return;
    compositor_.mirror_live_flush(display, area, is_scrolling);
}

bool ScreenMinusOne::poll_background_snapshot()
{
    if (is_active_.load(std::memory_order_acquire) || !root_ || !panel_) return false;
    const uint32_t theme_id = static_cast<uint32_t>(watch_ui::current_theme_id());
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);
    const auto ws = watch_weather::WeatherService::get_instance().snapshot();
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    const auto nearest = watch_alarm::AlarmManager::get_instance().nearest_alarm();
    const auto ts = Display::get_instance().timer_snapshot();
    auto &mm = watch_memo::MemoManager::get_instance();
    const size_t undone = mm.undone_count();
    const auto latest_memo = undone > 0 ? mm.latest_undone() : std::nullopt;

    uint64_t sig = 1469598103934665603ULL;
    auto mix = [&sig](uint64_t v) { sig ^= v; sig *= 1099511628211ULL; };
    mix(theme_id);
    const bool calibrated = watch_clock::is_calibrated();
    const char *offline_txt = calibrated ? nullptr : watch_clock::offline_status_label();
    mix(calibrated ? static_cast<uint64_t>((tm_now.tm_mon + 1) * 40 + tm_now.tm_mday)
                   : (0x10000ULL | (std::strcmp(offline_txt, "无网络连接") == 0 ? 1ULL : 2ULL)));
    mix((ws.valid ? 1u : 0u) | (ws.fetching ? 2u : 0u) |
        (static_cast<uint64_t>((ws.temp + 200) & 0x3FF) << 4) |
        (static_cast<uint64_t>((ws.min_temp + 200) & 0x3FF) << 16) |
        (static_cast<uint64_t>((ws.max_temp + 200) & 0x3FF) << 28));
    for (unsigned char c : ws.city_name) mix(c);
    for (unsigned char c : ws.skycon_cn) mix(c);
    mix(static_cast<uint64_t>(static_cast<uint8_t>(msnap.state)));
    for (unsigned char c : msnap.title) mix(c);
    if (nearest.has_value()) {
        mix(1u | (static_cast<uint64_t>(nearest->item.hour) << 8) |
            (static_cast<uint64_t>(nearest->item.minute) << 16) |
            (static_cast<uint64_t>(nearest->item.repeat_mask) << 24));
        for (unsigned char c : nearest->item.label) mix(c);
    } else {
        mix(0u);
    }
    mix((ts.running ? 1u : 0u) | (ts.is_pomodoro ? 2u : 0u) | (ts.is_countdown ? 4u : 0u) |
        (ts.is_break ? 8u : 0u) | (static_cast<uint64_t>(ts.round & 0xFF) << 8) |
        (static_cast<uint64_t>((ts.remaining_ms / 60000ULL) & 0xFFF) << 16));
    mix(undone);
    mix(mm.revision());
    if (latest_memo.has_value()) {
        for (unsigned char c : latest_memo->text) mix(c);
    }

    const bool dirty = compositor_.consume_dirty();
    if (compositor_.has_snapshot() && !dirty && sig == last_snapshot_sig_) {
        return false;
    }
    if (applied_theme_ != theme_id) {
        apply_theme_styles();
    }
    if (scroll_ && lv_obj_get_scroll_y(scroll_) != 0) {
        lv_obj_scroll_to_y(scroll_, 0, LV_ANIM_OFF);
    }
    saved_scroll_y_ = 0;
    refresh_widgets();
    if (compositor_.capture_from_panel()) {
        last_snapshot_sig_ = sig;
        return true;
    }
    return false;
}

void ScreenMinusOne::set_drag_offset(int offset)
{
    if (!panel_) return;
    if (!refresh_timer_ || !lv_timer_get_paused(refresh_timer_)) {
        if (refresh_timer_) lv_timer_pause(refresh_timer_);
        lv_anim_delete(panel_, nullptr);
    }
    const int clamped = std::clamp(offset, -round_ui::kScreenSize, 0);
    compositor_.set_offset(clamped);
}

void ScreenMinusOne::settle_drag(bool commit, bool dismissing)
{
    if (!panel_ || !is_active_.load(std::memory_order_acquire)) {
        Display::get_instance().follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int cur = compositor_.offset();
    const bool go_emote = dismissing ? commit : !commit;
    const int target = go_emote ? -round_ui::kScreenSize : 0;
    const int dist = std::abs(target - cur);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, panel_);
    lv_anim_set_user_data(&a, this);
    lv_anim_set_values(&a, cur, target);
    lv_anim_set_duration(&a, std::clamp(dist * 150 / round_ui::kScreenSize + 45, 70, 175));
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_custom_exec_cb(&a, [](lv_anim_t *anim, int32_t v) {
        auto *self = static_cast<ScreenMinusOne *>(lv_anim_get_user_data(anim));
        self->compositor_.set_offset(v);
    });
    const auto complete = [](lv_anim_t *anim) {
        auto *self = static_cast<ScreenMinusOne *>(anim->user_data);
        auto &disp = Display::get_instance();
        disp.follow_settling_ = false;
        if (!self || !self->panel_ || !self->is_active_.load(std::memory_order_acquire)) return;
        const bool went_emote = (self->compositor_.offset() <= -round_ui::kScreenSize / 2);
        if (went_emote) {
            self->compositor_.finish_drag(false);
            /* Keep frozen Emote backdrop visible while DrawSource switches to live Emote */
            if (disp.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
        }
        self->compositor_.finish_drag(true);
        const bool need_refresh = self->deferred_enter_refresh_ || self->compositor_.consume_dirty();
        if (self->deferred_enter_refresh_) {
            self->deferred_enter_refresh_ = false;
            watch_weather::WeatherService::get_instance().request_refresh(false);
        }
        if (need_refresh) {
            self->refresh_widgets();
        }
        if (self->refresh_timer_) {
            lv_timer_resume(self->refresh_timer_);
        }
    };
    lv_anim_set_completed_cb(&a, complete);
    if (dist <= 2 || lv_anim_start(&a) == nullptr) {
        compositor_.set_offset(target);
        complete(&a);
    }
}

bool ScreenMinusOne::on_enter(const std::string &from_state, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }
    if (scroll_) {
        if (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote)) {
            saved_scroll_y_ = 0;
        }
        if (lv_obj_get_scroll_y(scroll_) != saved_scroll_y_) {
            lv_obj_scroll_to_y(scroll_, saved_scroll_y_, LV_ANIM_OFF);
        }
        layout_stacked_deck(true);
    }

    auto &disp = Display::get_instance();
    const bool follow = disp.is_follow_drag();
    const int init_x = follow ? std::clamp(disp.follow_offset(), -round_ui::kScreenSize, 0)
                              : (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) ? -48 : 0);
    const bool fast_snap = (follow || init_x < 0) && compositor_.has_snapshot();
    if (fast_snap) {
        deferred_enter_refresh_ = true;
    } else if (follow) {
        deferred_enter_refresh_ = true;
        refresh_widgets();
    } else {
        deferred_enter_refresh_ = false;
        watch_weather::WeatherService::get_instance().request_refresh(false);
        refresh_widgets();
    }
    lv_anim_delete(panel_, nullptr);
    if (follow || init_x < 0) {
        compositor_.set_offset(init_x);
    } else {
        compositor_.reset();
    }

    lv_screen_load(root_);

    if (!refresh_timer_) {
        refresh_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenMinusOne *>(lv_timer_get_user_data(t));
            if (self && self->is_active_.load(std::memory_order_acquire) &&
                !Display::get_instance().is_interaction_busy()) {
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
                lv_anim_set_custom_exec_cb(&a, [](lv_anim_t *anim, int32_t v) {
                    auto *self = static_cast<ScreenMinusOne *>(lv_anim_get_user_data(anim));
                    self->compositor_.set_offset(v);
                });
                const auto complete = [](lv_anim_t *anim) {
                    auto *self = static_cast<ScreenMinusOne *>(anim->user_data);
                    if (self) {
                        self->compositor_.finish_drag(true);
                        if (self->deferred_enter_refresh_) {
                            self->deferred_enter_refresh_ = false;
                            watch_weather::WeatherService::get_instance().request_refresh(false);
                        }
                        self->refresh_widgets();
                    }
                };
                lv_anim_set_completed_cb(&a, complete);
                if (!lv_anim_start(&a)) {
                    compositor_.set_offset(0);
                    complete(&a);
                }
            }
        }), false, "Failed to activate LVGL display source");

    return true;
}

bool ScreenMinusOne::on_exit(const std::string &to_state, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    deferred_enter_refresh_ = false;
    music_eq_.stop();
    Display::get_instance().follow_settling_ = false;
    if (scroll_) {
        saved_scroll_y_ = lv_obj_get_scroll_y(scroll_);
    }
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    const bool to_emote = (to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
    if (to_emote && saved_scroll_y_ != 0) {
        compositor_.mark_dirty();
    }
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        if (!to_emote) {
            compositor_.reset(false);
        } else {
            compositor_.pause_live_anims();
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
