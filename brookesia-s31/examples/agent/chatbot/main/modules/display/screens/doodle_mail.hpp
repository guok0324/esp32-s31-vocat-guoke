/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/doodle/doodle_store.hpp"

class ScreenDoodleMail : public esp_brookesia::lib_utils::StateBase {
public:
    enum class EntryMode : uint8_t {
        Inbox = 0,
        Compose = 1,
        Replay = 2,
    };

    ScreenDoodleMail();
    ~ScreenDoodleMail();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    lv_obj_t *root_obj() const { return screen_; }
    lv_obj_t *prewarm_root();
    bool can_handle_back_internally() const;
    bool handle_back();
    bool owns_canvas_drag() const { return active_ && view_ == View::Compose; }
    bool incoming_visible() const { return inc_overlay_ != nullptr; }
    bool owns_incoming_gesture(int64_t sample_us) const
    {
        return inc_overlay_ || (inc_hidden_us_ > 0 && sample_us <= inc_hidden_us_);
    }

    void set_pending_entry(EntryMode mode, uint64_t replay_id = 0, bool direct_from_emote = false);
    void open_direct(EntryMode mode, uint64_t replay_id = 0);

    /** Live cloud arrival / send confirmation notifications (must run on LVGL thread). */
    void show_incoming_overlay(uint64_t letter_id);
    void hide_incoming_overlay(bool restore_emote = true);
    void refresh_inbox_if_visible();
    void show_toast(const char *msg, uint32_t color_hex = 0x34E58C);

private:
    enum class View : uint8_t {
        Inbox = 0,
        Replay = 1,
        Compose = 2,
    };

    struct ThumbSlot {
        uint16_t *buf = nullptr;
        lv_image_dsc_t dsc{};
    };

    bool has_active_draft() const;
    void ensure_ui();
    void switch_view(View v);
    void clear_canvas();
    void clear_body();
    void stop_replay_timer();

    void build_inbox_view(bool prewarm = false);
    void build_replay_view(uint64_t letter_id);
    void build_compose_view();

    void start_black_expand(int ox, int oy, uint64_t replay_id);
    void cancel_expand();
    void finish_incoming_open();
    void start_replay_playback();
    void step_replay_frame();
    void set_replay_hud_visible(bool visible);
    void show_letter_actions(uint64_t letter_id);

    void compose_update_chrome();
    void compose_toggle_palette(bool open);
    void compose_redraw_all();
    void compose_send_now();

    lv_obj_t *screen_ = nullptr;
    lv_obj_t *body_ = nullptr;
    lv_obj_t *curtain_ = nullptr;
    lv_timer_t *expand_timer_ = nullptr;
    int expand_x_ = 0, expand_y_ = 0, expand_step_ = 0;
    lv_obj_t *toast_pill_ = nullptr;
    lv_obj_t *toast_lbl_ = nullptr;
    lv_timer_t *toast_timer_ = nullptr;

    /* Incoming letter top-layer modal */
    lv_obj_t *inc_overlay_ = nullptr;
    lv_timer_t *inc_anim_timer_ = nullptr;
    uint16_t *inc_hero_buf_ = nullptr;
    lv_image_dsc_t inc_hero_dsc_{};
    lv_obj_t *inc_hero_img_ = nullptr;
    lv_obj_t *inc_top_row_ = nullptr;
    lv_obj_t *inc_title_lbl_ = nullptr;
    lv_obj_t *inc_meta_lbl_ = nullptr;
    lv_obj_t *inc_btn_later_ = nullptr;
    lv_obj_t *inc_btn_open_ = nullptr;
    lv_obj_t *inc_iris_ = nullptr;
    uint64_t inc_letter_id_ = 0;
    uint32_t inc_accent_hex_ = 0xF5F5F7;
    int64_t inc_show_us_ = 0;
    int64_t inc_open_us_ = 0;
    int64_t inc_hidden_us_ = 0;
    bool inc_opening_ = false;
    bool inc_was_emote_ = false;

    bool active_ = false;
    bool direct_from_emote_ = false;
    View view_ = View::Inbox;
    bool tab_sent_ = false;
    EntryMode pending_mode_ = EntryMode::Inbox;
    uint64_t pending_replay_id_ = 0;
    bool has_pending_entry_ = false;

    /* Shared 360x360 PSRAM RGB565 canvas (allocated only in Replay/Compose, freed on exit) */
    uint16_t *canvas_buf_ = nullptr;
    lv_image_dsc_t canvas_dsc_{};
    lv_obj_t *canvas_img_ = nullptr;

    /* Replay state */
    uint64_t replay_id_ = 0;
    bool replay_from_cloud_ = true;
    std::vector<watch_doodle::Stroke> replay_strokes_;
    uint16_t replay_total_ms_ = 1000;
    int64_t replay_start_us_ = 0;
    uint32_t replay_last_ms_ = 0;
    uint32_t replay_timeline_ms_ = 0;
    bool replay_playing_ = false;
    bool replay_hud_visible_ = false;
    int tip_prev_x_ = -1;
    int tip_prev_y_ = -1;
    uint16_t tip_backup_[17 * 17]{};
    bool tip_has_backup_ = false;
    lv_timer_t *replay_timer_ = nullptr;
    lv_obj_t *replay_hud_back_ = nullptr;
    lv_obj_t *replay_hud_tag_ = nullptr;
    lv_obj_t *replay_hud_btn_replay_ = nullptr;
    lv_obj_t *replay_hud_btn_reply_ = nullptr;

    /* Compose state */
    std::vector<watch_doodle::Stroke> draw_strokes_;
    uint8_t draw_color_ = 0;
    uint8_t draw_width_ = 1;
    bool drawing_now_ = false;
    bool palette_open_ = false;
    int64_t draw_last_end_us_ = 0;
    int64_t draw_last_pt_us_ = 0;
    int draw_last_x_ = -1;
    int draw_last_y_ = -1;
    lv_obj_t *cmp_back_btn_ = nullptr;
    lv_obj_t *cmp_send_pill_ = nullptr;
    lv_obj_t *cmp_send_lbl_ = nullptr;
    lv_obj_t *cmp_clear_btn_ = nullptr;
    lv_obj_t *cmp_bar_ = nullptr;
    lv_obj_t *cmp_color_orb_ = nullptr;
    lv_obj_t *cmp_palette_ = nullptr;
    lv_obj_t *cmp_placeholder_ = nullptr;

    /* Inbox miniature vector thumbnail slots (PSRAM, freed on leave) */
    std::vector<ThumbSlot> thumbs_;
    std::vector<uint64_t> row_ids_; // LVGL stores pointers, not 64-bit values on RV32.
    uint64_t modal_letter_id_ = 0;
    lv_obj_t *del_modal_ = nullptr;
};
