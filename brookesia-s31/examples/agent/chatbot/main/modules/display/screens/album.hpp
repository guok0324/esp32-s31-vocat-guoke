/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/media_decoder.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "common.hpp"

/*
 * Unified Chronological Media Gallery on the 360x360 round panel:
 *  - Mode 0 (Grid): 2-column circular-safe thumbnail preview grid mixing
 *    photos (.jpg/.jpeg) and recorded videos (.mjpg) sorted newest-first
 *    by modification timestamp (st_mtime), with All / Photo / Video filters.
 *  - Mode 1 (Photo Viewer): Full-screen 360x360 viewer with 1.0x <-> 1.8x
 *    pannable zoom inspection, prev/next navigation, and confirm-delete.
 *  - Mode 2 (Video Player): Embedded MJPEG player with play/pause, live
 *    progress bar, prev/next across all media, and confirm-delete.
 */
class ScreenAlbum : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenAlbum();
    ~ScreenAlbum();
    void on_storage_changed();
    void on_media_saved();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    bool is_subview_open() const;
    bool is_video_playing() const { return view_mode_ == ViewMode::Video && video_player_ != nullptr && !video_paused_ && !video_ended_; }
    bool is_zoomed() const { return zoomed_ && view_mode_ == ViewMode::Photo; }
    bool owns_zoom_gesture() const;
    bool is_delete_modal_open() const { return delete_modal_open_; }
    bool owns_video_seek_at(const lv_point_t &point) const;
    void navigate_media(int delta);
    bool handle_back();

private:
    enum class MediaType : uint8_t { Photo = 0, Video = 1 };
    enum class FilterMode : uint8_t { All = 0, Photo = 1, Video = 2 };
    enum class ViewMode : uint8_t { Grid = 0, Photo = 1, Video = 2 };

    struct MediaItem {
        std::string path;
        std::string name;
        MediaType type = MediaType::Photo;
        time_t mtime = 0;
        int est_dur_sec = 0;
    };

    enum class ThumbState : uint8_t { Pending = 0, Decoding = 1, Ready = 2, Failed = 3 };

    struct ThumbSlot {
        std::shared_ptr<uint16_t> pixels;
        lv_image_dsc_t dsc{};
        lv_obj_t *tile = nullptr;
        lv_obj_t *ph = nullptr;
        lv_obj_t *img = nullptr;
        lv_obj_t *badge = nullptr;
        ThumbState state = ThumbState::Pending;
    };

    void build_ui();
    void destroy_ui();
    void apply_theme_styles();

    void scan_media();
    void rebuild_filtered();
    void render_grid();
    void resume_thumbnail_decoding();
    void decode_thumb_slot(uint32_t req_id, size_t slot_idx);
    std::shared_ptr<uint16_t> evict_farthest_thumb_if_needed();
    void release_thumbnails();

    void open_media_index(int filtered_idx);
    void show_grid_view(bool animate = false);
    void show_photo_item(const MediaItem &item);
    void release_photo();
    void load_zoom_detail(int width, int height);
    void show_video_item(const MediaItem &item, uint32_t position = 0, bool paused = false, bool keep_fit = false);
    void stop_video_playback();
    void toggle_video_fit_mode();
    void apply_video_fit();
    void update_video_time(uint32_t position);
    void set_zoom(bool zoomed);
    void set_zoom_scale(float scale, bool allow_scroll = true);
    void show_zoom_pill(float scale, uint32_t auto_hide_ms);
    void hide_zoom_pill();
    void cancel_tap_timers();
    void set_hud_visible(bool visible);
    void schedule_hud_autohide();
    void cancel_hud_autohide();
    void open_delete_modal();
    void close_delete_modal();
    void confirm_delete_current();
    void update_filter_buttons();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;

    /* ---- Grid Preview View ---- */
    lv_obj_t *grid_view_ = nullptr;
    lv_obj_t *grid_scroll_ = nullptr;
    lv_obj_t *grid_pill_ = nullptr;
    lv_obj_t *grid_pill_lbl_ = nullptr;
    lv_obj_t *filter_btns_[3]{};
    lv_obj_t *grid_box_ = nullptr;
    lv_obj_t *grid_empty_lbl_ = nullptr;

    /* ---- Full-Screen Photo / Video Viewer ---- */
    lv_obj_t *viewer_view_ = nullptr;
    lv_obj_t *zoom_scroll_ = nullptr;
    lv_obj_t *media_img_ = nullptr;
    lv_obj_t *viewer_status_lbl_ = nullptr;
    lv_obj_t *counter_pill_ = nullptr;
    lv_obj_t *zoom_pill_ = nullptr;
    lv_obj_t *back_btn_ = nullptr;
    lv_obj_t *action_btn_ = nullptr; // Play/Pause (Video only)
    lv_obj_t *action_lbl_ = nullptr;
    lv_obj_t *del_btn_ = nullptr;
    lv_obj_t *del_lbl_ = nullptr;
    lv_obj_t *del_modal_ = nullptr;
    lv_obj_t *del_modal_card_ = nullptr;
    lv_obj_t *del_modal_title_ = nullptr;
    lv_obj_t *del_modal_sub_ = nullptr;
    lv_obj_t *del_cancel_btn_ = nullptr;
    lv_obj_t *del_confirm_btn_ = nullptr;

    /* Video progress HUD */
    lv_obj_t *vid_hud_ = nullptr;
    lv_obj_t *vid_bar_ = nullptr;
    lv_obj_t *vid_time_lbl_ = nullptr;

    std::vector<MediaItem> all_items_;
    uint32_t scanned_sd_generation_ = 0;
    std::vector<int> filtered_indices_;
    std::vector<ThumbSlot> thumb_slots_;
    size_t grid_offset_ = 0;
    std::shared_ptr<std::atomic<uint32_t>> scan_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    int32_t saved_grid_scroll_y_ = 0;
    bool rescan_on_grid_ = false;

    FilterMode filter_ = FilterMode::All;
    ViewMode view_mode_ = ViewMode::Grid;
    int current_filtered_idx_ = 0;
    bool zoomed_ = false;
    float zoom_scale_ = 1.0f;
    float drag_start_zoom_ = 1.0f;
    float drag_center_x_ = 0.5f;
    float drag_center_y_ = 0.5f;
    int64_t tap_pending_us_ = 0;
    int64_t press_us_ = 0;
    int64_t zoom_gesture_guard_until_us_ = 0;
    lv_point_t last_tap_pt_{0, 0};
    lv_point_t press_pt_{0, 0};
    bool second_tap_armed_ = false;
    bool zoom_dragging_ = false;
    lv_timer_t *single_tap_timer_ = nullptr;
    lv_timer_t *zoom_hide_timer_ = nullptr;
    bool hud_visible_ = true;
    bool delete_modal_open_ = false;
    bool thumb_worker_busy_ = false;
    std::shared_ptr<std::atomic<bool>> thumb_handoff_failed_;
    lv_timer_t *thumb_retry_timer_ = nullptr;

    std::shared_ptr<uint16_t> photo_pixels_;
    lv_image_dsc_t photo_dsc_{};
    std::shared_ptr<uint16_t> detail_pixels_;
    lv_image_dsc_t detail_dsc_{};

    std::shared_ptr<media_decoder::VideoPlayer> video_player_;
    std::shared_ptr<const uint16_t> video_pixels_;
    lv_image_dsc_t video_dsc_{};
    lv_timer_t *hud_hide_timer_ = nullptr;
    bool video_paused_ = false;
    bool video_fullscreen_ = false;
    bool video_ended_ = false;
    bool video_seeking_ = false;
    uint32_t video_duration_ms_ = 0;

    std::shared_ptr<std::atomic<uint32_t>> decode_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    std::shared_ptr<std::atomic<uint32_t>> thumb_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    uint32_t theme_listener_ = 0;
    std::atomic<bool> is_active_{false};
};
