/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "common.hpp"

class ScreenMinusOne : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenMinusOne();
    ~ScreenMinusOne();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    /* Follow-the-finger drag support (slides RIGHT from left edge: -360..0). */
    void set_drag_offset(int offset);
    void settle_drag(bool commit, bool dismissing = false);
    void mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling);
    bool poll_background_snapshot();
    void mark_snapshot_dirty() { compositor_.mark_dirty(); }

private:
    static constexpr int kCardCount = 4;

    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void show_frozen_emote(bool show);
    void refresh_widgets();
    void layout_stacked_deck(bool force_z = false);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *bg_emote_img_ = nullptr;
    lv_image_dsc_t bg_emote_dsc_{};
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *scroll_ = nullptr;

    lv_obj_t *date_pill_ = nullptr;
    lv_obj_t *date_label_ = nullptr;

    /* Top Hero Card: Live Caiyun Weather (replaces XiaoZhi per user preference) */
    lv_obj_t *weather_hero_ = nullptr;
    lv_obj_t *weather_ico_ = nullptr;
    lv_obj_t *weather_city_label_ = nullptr;
    lv_obj_t *weather_desc_label_ = nullptr;
    lv_obj_t *weather_temp_label_ = nullptr;

    /* 60 FPS Stacked Card Deck (0 = Music, 1 = Alarm, 2 = Timer) */
    lv_obj_t *deck_cards_[kCardCount]{};
    int last_front_idx_ = -1;

    /* Card 0: Mini Music (with live KineticEq!) */
    watch_ui::KineticEq music_eq_{};
    lv_obj_t *music_disc_ = nullptr;
    lv_obj_t *music_disc_ico_ = nullptr;
    lv_obj_t *music_title_label_ = nullptr;
    lv_obj_t *music_time_label_ = nullptr;
    lv_obj_t *music_prev_btn_ = nullptr;
    lv_obj_t *music_play_btn_ = nullptr;
    lv_obj_t *music_next_btn_ = nullptr;
    lv_obj_t *music_play_label_ = nullptr;

    /* Card 1: Alarm (strictly "暂无闹钟" when none set) */
    lv_obj_t *alarm_title_label_ = nullptr;
    lv_obj_t *alarm_sub_label_ = nullptr;
    lv_obj_t *alarm_disc_ = nullptr;
    lv_obj_t *alarm_disc_ico_ = nullptr;

    /* Card 2: Timer / Pomodoro */
    lv_obj_t *timer_disc_ = nullptr;
    lv_obj_t *timer_disc_ico_ = nullptr;
    lv_obj_t *timer_title_label_ = nullptr;
    lv_obj_t *timer_sub_label_ = nullptr;

    /* Card 3: Voice Memos */
    lv_obj_t *memo_disc_ = nullptr;
    lv_obj_t *memo_disc_ico_ = nullptr;
    lv_obj_t *memo_title_label_ = nullptr;
    lv_obj_t *memo_sub_label_ = nullptr;

    int32_t saved_scroll_y_ = 0;
    lv_timer_t *refresh_timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    bool deferred_enter_refresh_ = false;
    watch_ui::DialDragCompositor compositor_{};
    uint64_t last_snapshot_sig_ = 0;
    std::atomic<bool> is_active_{false};
};
