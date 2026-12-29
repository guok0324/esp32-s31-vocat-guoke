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

class ScreenNotifications : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenNotifications();
    ~ScreenNotifications();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    /* Follow-the-finger drag support (slides DOWN from top: -360..0). */
    void set_drag_offset(int offset);
    void settle_drag(bool commit, bool dismissing = false);
    void mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling);
    bool poll_background_snapshot();
    void mark_snapshot_dirty() { compositor_.mark_dirty(); }
    bool can_drag_to_close(int x, int y) const;
    bool can_drag_short_content(int x, int y) const;
    void set_short_drag_offset(int offset);
    void settle_short_drag();
    bool can_tap_to_close(int x, int y) const;
    bool owns_slider(int x, int y) const;
    bool owns_notice_swipe(int x, int y) const;
    bool dismiss_notice_at(int x, int y);
    bool close_notice_detail();
    void on_incoming_cloud_alert();
    void refresh_music_lyric();

private:
    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void show_frozen_emote(bool show);
    void refresh_content();
    void schedule_rows_refresh();
    bool list_interaction_active() const;
    lv_obj_t *create_swipe_notice(uint32_t id);
    lv_obj_t *swipe_target_at(int x, int y) const;
    void dismiss_swipe_notice(lv_obj_t *row);
    void show_announcement(uint32_t id, lv_obj_t *card);
    void close_announcement(bool animate);
    void position_announcement(int progress);
    void refresh_announcement_titles();
    void dispatch_music_command(const std::string &act);
    void update_music_progress_ui(uint32_t elapsed_ms, uint32_t duration_ms);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *bg_emote_img_ = nullptr;
    lv_image_dsc_t bg_emote_dsc_{};
    lv_obj_t *panel_ = nullptr;

    lv_obj_t *top_pill_ = nullptr;
    lv_obj_t *top_pill_lbl_ = nullptr;
    lv_obj_t *bottom_grab_ = nullptr;

    lv_obj_t *empty_wrap_ = nullptr;
    lv_obj_t *empty_box_ = nullptr;
    lv_obj_t *empty_dot_ = nullptr;
    lv_obj_t *empty_txt_ = nullptr;
    lv_obj_t *list_ = nullptr;
    lv_obj_t *short_drag_target_ = nullptr;
    lv_obj_t *announcement_detail_ = nullptr;
    lv_obj_t *announcement_clip_ = nullptr;
    lv_area_t announcement_origin_{};
    lv_color_t announcement_color_{};
    int announcement_progress_ = 0;
    bool announcement_closing_ = false;
    std::vector<lv_obj_t *> announcement_titles_;

    /* Flagship Now-Playing Card with live 3-bar KineticEq + seekable progress slider */
    lv_obj_t *music_card_ = nullptr;
    lv_obj_t *music_header_ = nullptr;
    lv_obj_t *music_disc_ = nullptr;
    lv_obj_t *music_disc_ico_ = nullptr;
    lv_obj_t *music_title_ = nullptr;
    lv_obj_t *music_lyric_ = nullptr;
    lv_obj_t *music_sub_ = nullptr;
    lv_obj_t *music_seek_ = nullptr;
    lv_obj_t *music_cur_lbl_ = nullptr;
    lv_obj_t *music_dur_lbl_ = nullptr;
    lv_obj_t *music_prev_btn_ = nullptr;
    lv_obj_t *music_play_btn_ = nullptr;
    lv_obj_t *music_next_btn_ = nullptr;
    lv_obj_t *music_play_lbl_ = nullptr;

    std::atomic<bool> seek_dragging_{false};
    uint32_t music_duration_ms_ = 0;
    std::string duration_url_;
    uint32_t duration_epoch_ = 0;
    std::string dismissed_music_key_;
    uint32_t dismissed_music_epoch_ = 0;
    struct AgeLabel { lv_obj_t *label; int64_t created_us; std::string prefix; };
    std::vector<AgeLabel> age_labels_;
    bool duration_req_pending_ = false;
    std::atomic<bool> music_command_pending_{false};
    int64_t music_status_deadline_us_ = 0;
    uint32_t music_status_request_ = 0;

    /* Live ongoing progress cards container (transfers, music/OTA downloads, recording) */
    struct ActivityRow {
        std::string key;
        lv_obj_t *card = nullptr;
        lv_obj_t *title = nullptr;
        lv_obj_t *detail = nullptr;
        lv_obj_t *pct_lbl = nullptr;
        lv_obj_t *bar = nullptr;
    };
    lv_obj_t *activity_box_ = nullptr;
    std::vector<ActivityRow> activity_rows_;
    uint32_t last_activity_theme_ = 0xFFFFFFFFu;

    /* Dynamic notification/alarm/timer cards container */
    lv_obj_t *dynamic_box_ = nullptr;
    lv_obj_t *countdown_label_ = nullptr;
    lv_obj_t *notice_swiping_ = nullptr;
    lv_obj_t *monitor_permission_ = nullptr;
    lv_obj_t *monitor_permission_label_ = nullptr;
    lv_obj_t *active_monitor_duration_ = nullptr;
    lv_obj_t *notice_dismissing_ = nullptr;
    uint32_t last_dynamic_hash_ = 0;

    lv_timer_t *refresh_timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    bool deferred_enter_refresh_ = false;
    watch_ui::DialDragCompositor compositor_{};
    uint64_t last_snapshot_sig_ = 0;
    bool bg_services_primed_ = false;
    std::atomic<bool> is_active_{false};
};
