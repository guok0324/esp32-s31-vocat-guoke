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
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "common.hpp"

class ScreenAlarm : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenAlarm();
    ~ScreenAlarm();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    bool is_editor_open() const { return editor_open_; }
    void handle_back();
    lv_obj_t *root_obj() const { return root_; }

private:
    void build_ui();
    void destroy_ui();
    void rebuild_list();
    void open_editor(const watch_alarm::AlarmItem *existing);
    void close_editor();
    void update_editor_ui();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *list_view_ = nullptr;
    lv_obj_t *list_container_ = nullptr;
    lv_obj_t *empty_label_ = nullptr;
    lv_obj_t *add_btn_ = nullptr;
    lv_obj_t *add_lbl_ = nullptr;

    lv_obj_t *editor_view_ = nullptr;
    lv_obj_t *ed_title_label_ = nullptr;
    lv_obj_t *ed_hour_roller_ = nullptr;
    lv_obj_t *ed_min_roller_ = nullptr;
    lv_obj_t *ed_day_btns_[7]{};
    lv_obj_t *ed_day_lbls_[7]{};
    lv_obj_t *ed_repeat_label_ = nullptr;
    lv_obj_t *ed_delete_btn_ = nullptr;
    lv_obj_t *ed_cancel_btn_ = nullptr;
    lv_obj_t *ed_save_btn_ = nullptr;

    bool editor_open_ = false;
    watch_alarm::AlarmItem editing_{};
    uint32_t theme_listener_ = 0;
    std::atomic<bool> is_active_{false};
};

class ScreenWeather : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenWeather();
    ~ScreenWeather();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    bool is_subview_open() const;
    void handle_back();
    void handle_swipe_left();
    lv_obj_t *root_obj() const { return root_; }

private:
    void build_ui();
    void destroy_ui();
    void open_city_view(bool open);
    void open_hourly_24h_view(bool open);
    void rebuild_city_list();
    void rebuild_hourly_24h_list();
    void refresh_weather_ui();
    void update_page_dots();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;

    /* 4 discrete non-nested swipe-up sub-pages */
    lv_obj_t *main_scroll_ = nullptr;
    lv_obj_t *page_dots_[4]{};

    /* Page 0: Realtime hero */
    lv_obj_t *city_pill_ = nullptr;
    lv_obj_t *city_label_ = nullptr;
    lv_obj_t *hero_icon_box_ = nullptr;
    lv_obj_t *hero_temp_label_ = nullptr;
    lv_obj_t *hero_cond_pill_ = nullptr;
    lv_obj_t *hero_cond_dot_ = nullptr;
    lv_obj_t *hero_cond_label_ = nullptr;
    lv_obj_t *hero_range_label_ = nullptr;
    lv_obj_t *hero_hum_label_ = nullptr;
    lv_obj_t *hero_wind_label_ = nullptr;
    lv_obj_t *status_hint_label_ = nullptr;

    /* Page 1: Hourly forecast (5 static rows + dedicated 24h overlay) */
    lv_obj_t *hourly_box_ = nullptr;
    lv_obj_t *hourly_more_btn_ = nullptr;
    lv_obj_t *hourly_more_lbl_ = nullptr;

    /* Page 2: Daily forecast (static rows) */
    lv_obj_t *daily_box_ = nullptr;

    /* Page 3: Compact 2x2 Metrics + 2x2 Life Indices (non-scrollable) */
    lv_obj_t *metrics_box_ = nullptr;

    /* Dedicated full-screen overlays */
    lv_obj_t *hourly_24h_view_ = nullptr;
    lv_obj_t *hourly_24h_list_ = nullptr;
    lv_obj_t *city_view_ = nullptr;
    lv_obj_t *city_list_ = nullptr;

    bool city_view_open_ = false;
    bool hourly_24h_open_ = false;
    int64_t last_rendered_update_us_ = -1;
    bool last_rendered_fetching_ = false;
    std::string last_rendered_city_;

    lv_timer_t *refresh_timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    std::atomic<bool> is_active_{false};
};
