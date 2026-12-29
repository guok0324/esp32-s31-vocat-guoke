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
#include "modules/display/ui/ui_transition.hpp"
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
    void mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling);
    bool poll_background_snapshot();
    void mark_snapshot_dirty() { compositor_.mark_dirty(); }
    void refresh_header(bool background = false);
    void sync_focused_icon_sprites(int32_t prev_idx, int32_t next_idx);
    void sync_icon_sprite(int32_t idx);

private:
    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void show_frozen_emote(bool show);
    void open_from_icon(const char *action, lv_obj_t *icon);
    void start_app_motion(bool opening);
    void finish_app_motion();
    void position_app_motion(int progress);
    void compose_app_return_frame(int progress);
    void clear_app_motion();
    void prepare_app_return();
    void clear_app_frame();
    void build_icon_sprites(bool force_rebuild = false);
    void free_icon_sprites();
    void schedule_app_frame_refresh();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *bg_emote_img_ = nullptr;
    lv_image_dsc_t bg_emote_dsc_{};
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *menu_ = nullptr;
    lv_obj_t *app_motion_ = nullptr;
    lv_obj_t *motion_backdrop_ = nullptr;
    lv_timer_t *app_open_hold_ = nullptr;
    lv_obj_t *motion_icon_ = nullptr;
    lv_obj_t *motion_page_ = nullptr;
    lv_obj_t *source_icon_ = nullptr;
    uint16_t *app_frame_ = nullptr;
    lv_obj_t *app_frame_screen_ = nullptr;
    std::bitset<round_ui::kScreenSize / 2> app_frame_rows_;
    lv_point_t icon_origin_{};
    uint16_t motion_erase_color_ = 0;
    bool motion_using_comp_ = false;
    bool motion_hiding_panel_ = false;
    std::string launch_action_;
    std::string launched_state_;
    bool opening_app_ = false;
    bool capture_app_frame_ = false;
    bool app_frame_stale_ = false;
    int64_t app_frame_last_capture_us_ = 0;
    bool frozen_preview_ready_ = false;
    lv_timer_t *app_frame_refresh_timer_ = nullptr;
    uint8_t *icon_sprite_slab_ = nullptr;
    lv_draw_buf_t icon_sprites_[16]{};
    lv_draw_buf_t icon_sprites_hi_[16]{};
    lv_draw_buf_t icon_sprites_press_[16]{};
    uint32_t icon_sprites_theme_ = 0xFFFFFFFFu;
    bool icon_sprites_ready_ = false;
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
    watch_ui::DialDragCompositor compositor_{};
    uint64_t last_snapshot_sig_ = 0;
    bool bg_services_primed_ = false;
    std::atomic<bool> is_active_{false};
};
