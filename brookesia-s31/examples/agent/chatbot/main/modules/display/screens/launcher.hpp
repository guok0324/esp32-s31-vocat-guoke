/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <bitset>
#include <string>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "common.hpp"

class ScreenLauncher : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenLauncher();
    ~ScreenLauncher();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    void dump_screenshot();

    /* Follow-the-finger drag support (driven by Display). */
    void set_drag_offset(int offset);
    void settle_drag(bool commit, bool dismissing = false);
    void cache_app_frame(lv_display_t *display, const lv_area_t &area);

private:
    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void refresh_header();
    void show_frozen_emote(bool show);
    void open_from_icon(const char *action, lv_obj_t *icon);
    void start_app_motion(bool opening);
    void finish_app_motion();
    void position_app_motion(int progress);
    void clear_app_motion();
    void prepare_app_return();
    void clear_app_frame();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *bg_emote_img_ = nullptr;
    lv_image_dsc_t bg_emote_dsc_{};
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *menu_ = nullptr;
    lv_obj_t *app_motion_ = nullptr;
    lv_timer_t *app_open_hold_ = nullptr;
    lv_obj_t *motion_icon_ = nullptr;
    lv_obj_t *motion_page_ = nullptr;
    lv_obj_t *source_icon_ = nullptr;
    lv_draw_buf_t exit_snapshot_{};
    uint16_t *app_frame_ = nullptr;
    lv_obj_t *app_frame_screen_ = nullptr;
    std::bitset<round_ui::kScreenSize / 2> app_frame_rows_;
    lv_point_t icon_origin_{};
    std::string launch_action_;
    std::string launched_state_;
    bool opening_app_ = false;
    bool capture_app_frame_ = false;
    bool frozen_preview_ready_ = false;
    lv_obj_t *top_bar_{nullptr};
    lv_obj_t *time_label_ = nullptr;
    lv_obj_t *wifi_icon_ = nullptr;
    lv_obj_t *bt_icon_ = nullptr;
    lv_obj_t *batt_body_ = nullptr;
    lv_obj_t *batt_fill_ = nullptr;
    lv_obj_t *batt_nub_ = nullptr;
    bool wifi_connected_ = false;
    bool bt_connected_ = false;
    int32_t saved_scroll_y_ = 0;
    lv_timer_t *clock_timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    std::atomic<bool> is_active_{false};
};
