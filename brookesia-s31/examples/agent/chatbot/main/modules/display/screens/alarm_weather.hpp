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

private:
    void build_ui();
    void destroy_ui();
    void rebuild_list();
    void open_editor(const watch_alarm::AlarmItem *existing);
    void close_editor();
    void update_editor_labels();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *list_view_ = nullptr;
    lv_obj_t *list_container_ = nullptr;
    lv_obj_t *empty_label_ = nullptr;
    lv_obj_t *add_btn_ = nullptr;
    lv_obj_t *add_lbl_ = nullptr;
    watch_ui::OrbitalRing orbital_ring_{};

    lv_obj_t *editor_view_ = nullptr;
    lv_obj_t *ed_hour_label_ = nullptr;
    lv_obj_t *ed_min_label_ = nullptr;
    lv_obj_t *ed_repeat_label_ = nullptr;
    lv_obj_t *ed_delete_btn_ = nullptr;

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

private:
    void build_ui();
    void destroy_ui();
    void open_city_view(bool open);
    void rebuild_city_list();
    void refresh_weather_ui();
    void update_page_dots();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;

    /* Main 4-page vertical paged weather view (Photos 2, 3, 4, 5) */
    lv_obj_t *main_scroll_ = nullptr;
    lv_obj_t *clock_label_ = nullptr;
    lv_obj_t *page_dots_[4]{};

    /* Page 0: Realtime hero (Orbital Kinetic v4.0) */
    watch_ui::OrbitalRing orbital_ring_{};
    lv_obj_t *city_pill_ = nullptr;
    lv_obj_t *city_label_ = nullptr;
    lv_obj_t *hero_cond_label_ = nullptr;
    lv_obj_t *hero_temp_label_ = nullptr;
    lv_obj_t *thermal_bars_[5]{};
    lv_obj_t *hero_desc_label_ = nullptr;
    lv_obj_t *status_hint_label_ = nullptr;

    /* Page 1: Hourly forecast (Photo 3) */
    lv_obj_t *hourly_box_ = nullptr;
    lv_obj_t *hourly_more_btn_ = nullptr;
    lv_obj_t *hourly_more_lbl_ = nullptr;
    bool hourly_expanded_ = false;

    /* Page 2: Daily forecast (Photo 4) */
    lv_obj_t *daily_box_ = nullptr;

    /* Page 3: AQI / UV / Wind / Humidity & 4 Life Indices (Photo 5) */
    lv_obj_t *metrics_box_ = nullptr;

    /* City Switcher View (Photo 6 — opened from top-left button on Page 0) */
    lv_obj_t *city_view_ = nullptr;
    lv_obj_t *city_clock_label_ = nullptr;
    lv_obj_t *city_list_ = nullptr;

    bool city_view_open_ = false;
    int64_t last_rendered_update_us_ = -1;
    bool last_rendered_fetching_ = false;
    std::string last_rendered_city_;

    lv_timer_t *refresh_timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    std::atomic<bool> is_active_{false};
};
