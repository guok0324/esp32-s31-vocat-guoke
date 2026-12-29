/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "album.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <utility>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "brookesia/service_helper.hpp"
#include "modules/camera_capture.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/ai_agents.hpp"
#include "modules/display/ui/media_sort.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media_resample.hpp"
#include "modules/storage/storage_manager.hpp"
#include "private/utils.hpp"
#include "src/misc/cache/instance/lv_image_cache.h"

using namespace esp_brookesia;
using AudioHelper = service::helper::Audio;
using AudioPlaybackHelper = service::helper::AudioPlayback;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;

namespace {

constexpr int kScreenSize = 360;
constexpr int kPhotoW = 360;
constexpr int kPhotoH = 360;
constexpr int kThumbSize = 112;    // 112x112 RGB565 = 25,088 B per thumbnail
constexpr size_t kMediaPageItems = 64;
constexpr int kPagerHeight = 36;
constexpr int kGridGap = 12;
constexpr int kTileSize = 118;
constexpr int kGridPitch = kTileSize + kGridGap;
constexpr int kThumbRadius = 3 * kScreenSize / 2;
// Two columns across three viewports plus a spare row for reversing a scroll.
constexpr size_t kMaxThumbCache = 2 * ((2 * kThumbRadius + kGridPitch - 1) / kGridPitch + 1);

bool has_ext_ci(const char *name, const char *ext)
{
    if (!name || !ext) return false;
    const size_t nlen = std::strlen(name);
    const size_t elen = std::strlen(ext);
    return nlen > elen && strcasecmp(name + nlen - elen, ext) == 0;
}

bool is_photo_file(const char *name)
{
    return has_ext_ci(name, ".jpg") || has_ext_ci(name, ".jpeg");
}

bool is_video_file(const char *name)
{
    return media_decoder::is_supported_video_file(name);
}

std::string format_short_time(time_t t, const std::string &fallback_name)
{
    if (media_decoder::valid_media_time(t)) {
        struct tm tm_v{};
        localtime_r(&t, &tm_v);
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%02d-%02d %02d:%02d",
                      tm_v.tm_mon + 1, tm_v.tm_mday, tm_v.tm_hour, tm_v.tm_min);
        return buf;
    }
    std::string out = fallback_name;
    const size_t dot = out.find_last_of('.');
    if (dot != std::string::npos) out.resize(dot);
    return out;
}

} // namespace

ScreenAlbum::ScreenAlbum()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Album))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
    });
}

ScreenAlbum::~ScreenAlbum()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    ++*decode_request_;
    ++*scan_request_;
    ++*thumb_request_;
    stop_video_playback();
    close_delete_modal();
    release_thumbnails();
    release_photo();
    destroy_ui();
}

bool ScreenAlbum::is_subview_open() const
{
    return view_mode_ != ViewMode::Grid;
}

bool ScreenAlbum::handle_back()
{
    if (delete_modal_open_) {
        close_delete_modal();
        return true;
    }
    if (view_mode_ != ViewMode::Grid) {
        show_grid_view(true);
        if (rescan_on_grid_) scan_media();
        return true;
    }
    return false;
}

void ScreenAlbum::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, kScreenSize, kScreenSize);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* ======================= VIEW 1: THUMBNAIL PREVIEW GRID ======================= */
    grid_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(grid_view_);
    lv_obj_set_size(grid_view_, kScreenSize, kScreenSize);
    lv_obj_remove_flag(grid_view_, LV_OBJ_FLAG_SCROLLABLE);

    grid_scroll_ = lv_obj_create(grid_view_);
    lv_obj_remove_style_all(grid_scroll_);
    lv_obj_set_size(grid_scroll_, kScreenSize, kScreenSize);
    lv_obj_add_flag(grid_scroll_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(grid_scroll_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(grid_scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_bottom(grid_scroll_, 64, 0);
    lv_obj_add_event_cb(grid_scroll_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL_BEGIN, nullptr);
    lv_obj_add_event_cb(grid_scroll_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);
    lv_obj_add_event_cb(grid_scroll_, [](lv_event_t *e) {
        Display::get_instance().notify_scroll_activity();
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self) self->resume_thumbnail_decoding();
    }, LV_EVENT_SCROLL_END, this);

    grid_pill_ = watch_ui::create_top_pill(grid_scroll_, "相册", 26, 152, &grid_pill_lbl_, false);

    /* Filter chips row: 全部 / 照片 / 录像 (solid rounded pills, ZERO border) */
    static constexpr const char *kFilterLabels[3] = {"全部", "照片", "录像"};
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *b = lv_obj_create(grid_scroll_);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 62, 30);
        lv_obj_set_pos(b, 79 + i * 70, 62);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_ext_click_area(b, 6);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(b, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const int f = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(btn)));
            self->filter_ = static_cast<FilterMode>(std::clamp(f, 0, 2));
            self->grid_offset_ = 0;
            self->saved_grid_scroll_y_ = 0;
            self->update_filter_buttons();
            self->rebuild_filtered();
            self->render_grid();
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_label_set_text(l, kFilterLabels[i]);
        lv_obj_center(l);
        filter_btns_[i] = b;
    }

    /* 2-column thumbnail wrap container (2 * 118 + 12 = 248 px centered inside R_safe=172) */
    grid_box_ = lv_obj_create(grid_scroll_);
    lv_obj_remove_style_all(grid_box_);
    lv_obj_set_size(grid_box_, 248, LV_SIZE_CONTENT);
    lv_obj_set_pos(grid_box_, (kScreenSize - 248) / 2, 100);
    lv_obj_set_flex_flow(grid_box_, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(grid_box_, kGridGap, 0);
    lv_obj_set_style_pad_row(grid_box_, kGridGap, 0);
    lv_obj_remove_flag(grid_box_, LV_OBJ_FLAG_SCROLLABLE);

    grid_empty_lbl_ = lv_label_create(grid_view_);
    lv_obj_set_style_text_font(grid_empty_lbl_, &font_ui_20, 0);
    lv_label_set_text(grid_empty_lbl_, "正在读取相册...");
    lv_obj_center(grid_empty_lbl_);
    lv_obj_add_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);


    /* ======================= VIEW 2/3: FULL-SCREEN PHOTO ZOOM & VIDEO PLAYER ======================= */
    viewer_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(viewer_view_);
    lv_obj_set_size(viewer_view_, kScreenSize, kScreenSize);
    lv_obj_set_style_bg_color(viewer_view_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(viewer_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(viewer_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(viewer_view_, LV_OBJ_FLAG_HIDDEN);

    /* Unified viewer gesture handler:
       - Single tap (Photo & Video): toggle HUD visibility
       - Double tap: toggle centred view / fill with pan, preserving the original aspect ratio.
       - Double-tap-and-hold vertical drag (Photo): continuous zoom 1.0x..2.5x (up = zoom in) */
    lv_obj_add_event_cb(viewer_view_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self || self->delete_modal_open_ || !self->is_subview_open()) return;
        lv_obj_t *tgt = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (tgt != self->viewer_view_ && tgt != self->zoom_scroll_ && tgt != self->media_img_) return;

        const lv_event_code_t code = lv_event_get_code(e);
        if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
            code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) {
            return;
        }
        lv_indev_t *indev = lv_event_get_indev(e);
        lv_point_t pt = self->press_pt_;
        if (indev != nullptr) {
            lv_indev_get_point(indev, &pt);
        }
        const int64_t now_us = esp_timer_get_time();

        if (code == LV_EVENT_PRESSED) {
            self->press_pt_ = pt;
            self->press_us_ = now_us;
            const int dx = std::abs(pt.x - self->last_tap_pt_.x);
            const int dy = std::abs(pt.y - self->last_tap_pt_.y);
            if (self->tap_pending_us_ > 0 && (now_us - self->tap_pending_us_) <= 340000LL &&
                dx <= 44 && dy <= 44) {
                if (self->single_tap_timer_) {
                    lv_timer_delete(self->single_tap_timer_);
                    self->single_tap_timer_ = nullptr;
                }
                self->second_tap_armed_ = true;
                self->zoom_dragging_ = false;
                self->drag_start_zoom_ = self->zoom_scale_;
                if (self->view_mode_ == ViewMode::Photo && self->zoom_scroll_) {
                    lv_obj_stop_scroll_anim(self->zoom_scroll_);
                    lv_obj_remove_flag(self->zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
                }
            } else {
                self->second_tap_armed_ = false;
                self->zoom_dragging_ = false;
                if (self->view_mode_ == ViewMode::Photo && self->zoomed_ && self->zoom_scroll_) {
                    lv_obj_add_flag(self->zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
                    lv_obj_set_scroll_dir(self->zoom_scroll_, LV_DIR_ALL);
                }
            }
        } else if (code == LV_EVENT_PRESSING) {
            if (!self->second_tap_armed_ || self->view_mode_ != ViewMode::Photo) return;
            const int dy = self->press_pt_.y - pt.y; // drag UP = zoom IN
            if (!self->zoom_dragging_ && std::abs(dy) >= 6) {
                // Keep the same photo point under the screen centre throughout the drag.
                const auto center = [](int32_t size, int32_t scroll) {
                    return size > kScreenSize ? static_cast<float>(scroll + kScreenSize / 2) / size : 0.5f;
                };
                self->drag_center_x_ = center(lv_obj_get_width(self->media_img_),
                                              lv_obj_get_scroll_x(self->zoom_scroll_));
                self->drag_center_y_ = center(lv_obj_get_height(self->media_img_),
                                              lv_obj_get_scroll_y(self->zoom_scroll_));
                self->zoom_dragging_ = true;
                self->show_zoom_pill(self->zoom_scale_, 0);
            }
            if (self->zoom_dragging_) {
                const float next_z = std::clamp(self->drag_start_zoom_ + static_cast<float>(dy) * (1.5f / 120.0f),
                                                1.0f, 2.5f);
                self->set_zoom_scale(next_z, false);
                self->show_zoom_pill(self->zoom_scale_, 0);
            }
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            if (self->zoom_dragging_) {
                self->second_tap_armed_ = false;
                self->tap_pending_us_ = 0;
                self->zoom_gesture_guard_until_us_ = now_us + 260000LL;
                const float final_z = (self->zoom_scale_ < 1.08f) ? 1.0f : self->zoom_scale_;
                self->set_zoom_scale(final_z, true);
                self->zoom_dragging_ = false;
                self->show_zoom_pill(self->zoom_scale_, 1200);
            } else if (self->second_tap_armed_) {
                self->second_tap_armed_ = false;
                self->tap_pending_us_ = 0;
                if (code == LV_EVENT_RELEASED) {
                    if (self->view_mode_ == ViewMode::Photo) {
                        self->set_zoom(!self->zoomed_);
                        self->show_zoom_pill(self->zoom_scale_, 1200);
                    } else if (self->view_mode_ == ViewMode::Video) {
                        self->toggle_video_fit_mode();
                    }
                }
            } else if (code == LV_EVENT_RELEASED) {
                const int dx = std::abs(pt.x - self->press_pt_.x);
                const int dy = std::abs(pt.y - self->press_pt_.y);
                if (Display::get_instance().is_click_allowed() &&
                    (now_us - self->press_us_) <= 280000LL && dx <= 18 && dy <= 18) {
                    self->tap_pending_us_ = now_us;
                    self->last_tap_pt_ = pt;
                    if (self->single_tap_timer_) {
                        lv_timer_delete(self->single_tap_timer_);
                        self->single_tap_timer_ = nullptr;
                    }
                    self->single_tap_timer_ = lv_timer_create([](lv_timer_t *t) {
                        auto *s = static_cast<ScreenAlbum *>(lv_timer_get_user_data(t));
                        if (!s) return;
                        s->single_tap_timer_ = nullptr;
                        s->tap_pending_us_ = 0;
                        if (s->delete_modal_open_ || !s->is_subview_open() || s->second_tap_armed_) return;
                        s->set_hud_visible(!s->hud_visible_);
                        if (s->hud_visible_ && s->view_mode_ == ViewMode::Video && !s->video_paused_) {
                            s->schedule_hud_autohide();
                        }
                    }, 230, self);
                    if (self->single_tap_timer_) lv_timer_set_repeat_count(self->single_tap_timer_, 1);
                } else {
                    self->tap_pending_us_ = 0;
                }
            }
            /* Always guarantee pan scrolling remains enabled whenever photo is zoomed and finger is up. */
            if (self->view_mode_ == ViewMode::Photo && self->zoomed_ && self->zoom_scroll_) {
                lv_obj_add_flag(self->zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_scroll_dir(self->zoom_scroll_, LV_DIR_ALL);
            }
        }
    }, LV_EVENT_ALL, this);

    /* Pannable zoom container for 1.0x..2.5x photo inspection.
       Disable elastic overscroll & momentum so panning stops cleanly at image edges (no negative-coord lockup). */
    zoom_scroll_ = lv_obj_create(viewer_view_);
    lv_obj_remove_style_all(zoom_scroll_);
    lv_obj_set_size(zoom_scroll_, kScreenSize, kScreenSize);
    lv_obj_set_pos(zoom_scroll_, 0, 0);
    lv_obj_set_scrollbar_mode(zoom_scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(zoom_scroll_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(zoom_scroll_, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_add_event_cb(zoom_scroll_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self) return;
        self->tap_pending_us_ = 0;
        if (self->single_tap_timer_) {
            lv_timer_delete(self->single_tap_timer_);
            self->single_tap_timer_ = nullptr;
        }
    }, LV_EVENT_SCROLL_BEGIN, this);

    media_img_ = lv_image_create(zoom_scroll_);
    lv_obj_set_pos(media_img_, 0, 0);
    lv_obj_set_size(media_img_, kPhotoW, kPhotoH);
    lv_image_set_scale(media_img_, 256);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(media_img_, LV_OBJ_FLAG_SCROLLABLE);

    viewer_status_lbl_ = lv_label_create(viewer_view_);
    lv_obj_set_style_text_font(viewer_status_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(viewer_status_lbl_, lv_color_hex(0xA5B4C4), 0);
    lv_label_set_text(viewer_status_lbl_, "");
    lv_obj_center(viewer_status_lbl_);
    lv_obj_add_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);

    /* Top counter + timestamp capsule (y=14..35, strictly clear above non-fullscreen 16:9 media @ y=79) */
    counter_pill_ = lv_label_create(viewer_view_);
    lv_label_set_text(counter_pill_, "");
    lv_obj_set_style_text_font(counter_pill_, &font_ui_14, 0);
    lv_obj_set_style_text_color(counter_pill_, lv_color_white(), 0);
    lv_obj_set_style_bg_color(counter_pill_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(counter_pill_, 175, 0);
    lv_obj_set_style_radius(counter_pill_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(counter_pill_, 10, 0);
    lv_obj_set_style_pad_ver(counter_pill_, 3, 0);
    lv_obj_align(counter_pill_, LV_ALIGN_TOP_MID, 0, 14);

    /* Transient photo zoom indicator */
    zoom_pill_ = lv_label_create(viewer_view_);
    lv_label_set_text(zoom_pill_, "1.0x");
    lv_obj_set_style_text_font(zoom_pill_, &font_ui_14, 0);
    lv_obj_set_style_text_color(zoom_pill_, lv_color_hex(watch_ui::C_AMBER), 0);
    lv_obj_set_style_bg_color(zoom_pill_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(zoom_pill_, 190, 0);
    lv_obj_set_style_border_width(zoom_pill_, 1, 0);
    lv_obj_set_style_border_color(zoom_pill_, lv_color_hex(watch_ui::C_AMBER), 0);
    lv_obj_set_style_border_opa(zoom_pill_, 120, 0);
    lv_obj_set_style_radius(zoom_pill_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(zoom_pill_, 10, 0);
    lv_obj_set_style_pad_ver(zoom_pill_, 3, 0);
    lv_obj_align(zoom_pill_, LV_ALIGN_TOP_MID, 0, 294);
    lv_obj_add_flag(zoom_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(zoom_pill_, LV_OBJ_FLAG_CLICKABLE);

    auto make_hud_btn = [this](int size, int x, int y, const char *sym, const lv_font_t *font,
                               lv_obj_t **lbl_out = nullptr) -> lv_obj_t * {
        lv_obj_t *btn = lv_obj_create(viewer_view_);
        lv_obj_remove_style_all(btn);
        lv_obj_set_pos(btn, x, y);
        lv_obj_set_size(btn, size, size);
        lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(btn, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(btn, 180, 0);
        lv_obj_set_style_bg_opa(btn, 235, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, lv_color_white(), 0);
        lv_obj_set_style_border_opa(btn, 85, 0);
        lv_obj_set_ext_click_area(btn, 8);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *l = lv_label_create(btn);
        lv_obj_set_style_text_font(l, font, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
        if (lbl_out) *lbl_out = l;
        return btn;
    };

    /* Top-left Back and Top-right Trash Delete pushed cleanly outward near the circular rim
       (y=39..77 strictly above non-fullscreen media @ y=79; outer circle radius = 172.4px,
       leaving a crisp ~7.6px gap inside R=180 without clipping). */
    back_btn_ = make_hud_btn(38, 68, 39, WI_BACK, &font_icons);
    lv_obj_add_event_cb(back_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self) self->handle_back();
    }, LV_EVENT_SHORT_CLICKED, this);

    del_btn_ = make_hud_btn(38, 254, 39, WI_DELETE, &font_icons, &del_lbl_);
    lv_obj_add_event_cb(del_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self || self->filtered_indices_.empty()) return;
        self->open_delete_modal();
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Video-only bottom transport bar (y=284..320, strictly below non-fullscreen 16:9 video @ y=279
       and strictly inside R_safe 172px: farthest corner (88,320) -> r=167.5px) */
    action_btn_ = make_hud_btn(36, 88, 284, WI_PAUSE, &font_icons, &action_lbl_);
    lv_obj_add_event_cb(action_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self || self->view_mode_ != ViewMode::Video) return;
        if (self->video_ended_) {
            const auto &item = self->all_items_[self->filtered_indices_[self->current_filtered_idx_]];
            self->show_video_item(item, 0, false, true);
            return;
        }
        self->video_paused_ = !self->video_paused_;
        if (self->video_player_) {
            self->video_player_->set_paused(self->video_paused_);
        }
        if (self->action_lbl_) {
            lv_label_set_text(self->action_lbl_, self->video_paused_ ? WI_PLAY : WI_PAUSE);
        }
        if (self->video_paused_) {
            self->cancel_hud_autohide();
        } else {
            self->schedule_hud_autohide();
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    vid_hud_ = lv_obj_create(viewer_view_);
    lv_obj_remove_style_all(vid_hud_);
    lv_obj_set_size(vid_hud_, 150, 36);
    lv_obj_set_pos(vid_hud_, 128, 284);
    lv_obj_set_style_bg_color(vid_hud_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(vid_hud_, 175, 0);
    lv_obj_set_style_radius(vid_hud_, 18, 0);
    lv_obj_remove_flag(vid_hud_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(vid_hud_, LV_OBJ_FLAG_HIDDEN);

    /* Vertically centered inside vid_hud_ (center y=302, aligned on the exact same
       horizontal line as the Play/Pause button center & triangle tip). */
    vid_bar_ = lv_slider_create(vid_hud_);
    lv_obj_set_size(vid_bar_, 126, 6);
    lv_obj_center(vid_bar_);
    lv_slider_set_range(vid_bar_, 0, 1);
    lv_slider_set_value(vid_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(vid_bar_, 12);
    lv_obj_set_style_bg_color(vid_bar_, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_pad_all(vid_bar_, 3, LV_PART_KNOB);
    lv_obj_set_style_bg_color(vid_bar_, lv_color_hex(0x2A3240), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(vid_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(vid_bar_, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(vid_bar_, 3, LV_PART_INDICATOR);
    lv_obj_add_event_cb(vid_bar_, [](lv_event_t *e) {
        auto &self = *static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self.view_mode_ != ViewMode::Video || !self.video_duration_ms_) return;
        const auto code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            self.video_seeking_ = true;
            self.cancel_hud_autohide();
        } else if (code == LV_EVENT_VALUE_CHANGED && self.video_seeking_) {
            self.update_video_time(lv_slider_get_value(self.vid_bar_));
        } else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && self.video_seeking_) {
            self.video_seeking_ = false;
            if (code == LV_EVENT_RELEASED) {
                const uint32_t raw_pos = lv_slider_get_value(self.vid_bar_);
                const uint32_t safe_pos = (self.video_duration_ms_ > 300 && raw_pos + 300 >= self.video_duration_ms_)
                    ? (self.video_duration_ms_ > 500 ? self.video_duration_ms_ - 500 : 0)
                    : raw_pos;
                if (self.video_ended_) {
                    const auto &item = self.all_items_[self.filtered_indices_[self.current_filtered_idx_]];
                    self.show_video_item(item, safe_pos, true, true);
                } else if (self.video_player_) {
                    self.video_player_->seek(safe_pos);
                }
            }
            self.schedule_hud_autohide();
        }
    }, LV_EVENT_ALL, this);

    vid_time_lbl_ = lv_label_create(viewer_view_);
    lv_obj_set_style_text_font(vid_time_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(vid_time_lbl_, lv_color_white(), 0);
    lv_obj_set_style_bg_color(vid_time_lbl_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(vid_time_lbl_, 160, 0);
    lv_obj_set_style_radius(vid_time_lbl_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(vid_time_lbl_, 8, 0);
    lv_obj_set_style_pad_ver(vid_time_lbl_, 1, 0);
    lv_label_set_text(vid_time_lbl_, "播放中");
    lv_obj_align(vid_time_lbl_, LV_ALIGN_TOP_MID, 0, 325);
    lv_obj_remove_flag(vid_time_lbl_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(vid_time_lbl_, LV_OBJ_FLAG_HIDDEN);

    /* Centered circular-safe delete confirmation modal (strictly inside R_safe=172) */
    del_modal_ = lv_obj_create(viewer_view_);
    lv_obj_remove_style_all(del_modal_);
    lv_obj_set_size(del_modal_, kScreenSize, kScreenSize);
    lv_obj_set_pos(del_modal_, 0, 0);
    lv_obj_set_style_bg_color(del_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(del_modal_, 190, 0);
    lv_obj_add_flag(del_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(del_modal_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(del_modal_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(del_modal_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self && lv_event_get_target(e) == self->del_modal_) {
            self->close_delete_modal();
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    del_modal_card_ = lv_obj_create(del_modal_);
    lv_obj_remove_style_all(del_modal_card_);
    lv_obj_set_size(del_modal_card_, 248, 152);
    lv_obj_center(del_modal_card_);
    lv_obj_remove_flag(del_modal_card_, LV_OBJ_FLAG_SCROLLABLE);

    del_modal_title_ = lv_label_create(del_modal_card_);
    lv_obj_set_style_text_font(del_modal_title_, &font_ui_20, 0);
    lv_obj_set_width(del_modal_title_, 220);
    lv_obj_set_style_text_align(del_modal_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(del_modal_title_, "删除此照片?");
    lv_obj_align(del_modal_title_, LV_ALIGN_TOP_MID, 0, 20);

    del_modal_sub_ = lv_label_create(del_modal_card_);
    lv_obj_set_style_text_font(del_modal_sub_, &font_ui_14, 0);
    lv_obj_set_width(del_modal_sub_, 216);
    lv_label_set_long_mode(del_modal_sub_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(del_modal_sub_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(del_modal_sub_, "");
    lv_obj_align(del_modal_sub_, LV_ALIGN_TOP_MID, 0, 52);

    del_cancel_btn_ = lv_obj_create(del_modal_card_);
    lv_obj_remove_style_all(del_cancel_btn_);
    lv_obj_set_size(del_cancel_btn_, 102, 44);
    lv_obj_set_pos(del_cancel_btn_, 16, 92);
    lv_obj_set_style_radius(del_cancel_btn_, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_flag(del_cancel_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(del_cancel_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(del_cancel_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self) self->close_delete_modal();
    }, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_t *cancel_lbl = lv_label_create(del_cancel_btn_);
    lv_obj_set_style_text_font(cancel_lbl, &font_ui_14, 0);
    lv_label_set_text(cancel_lbl, "取消");
    lv_obj_center(cancel_lbl);

    del_confirm_btn_ = lv_obj_create(del_modal_card_);
    lv_obj_remove_style_all(del_confirm_btn_);
    lv_obj_set_size(del_confirm_btn_, 102, 44);
    lv_obj_set_pos(del_confirm_btn_, 130, 92);
    lv_obj_set_style_radius(del_confirm_btn_, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_flag(del_confirm_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(del_confirm_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(del_confirm_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self) self->confirm_delete_current();
    }, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_t *confirm_lbl = lv_label_create(del_confirm_btn_);
    lv_obj_set_style_text_font(confirm_lbl, &font_ui_14, 0);
    lv_obj_set_style_text_color(confirm_lbl, lv_color_white(), 0);
    lv_label_set_text(confirm_lbl, "删除");
    lv_obj_center(confirm_lbl);

    apply_theme_styles();
}

void ScreenAlbum::apply_theme_styles()
{
    if (!root_) return;
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    watch_ui::apply_screen_bg(grid_view_);
    watch_ui::restyle_top_pill(grid_pill_, grid_pill_lbl_, false);
    if (grid_empty_lbl_) {
        lv_obj_set_style_text_color(grid_empty_lbl_, watch_ui::lv_col(t.text_sub), 0);
    }
    if (vid_bar_) {
        lv_obj_set_style_bg_color(vid_bar_, watch_ui::lv_col(t.accent), LV_PART_INDICATOR);
    }
    if (del_modal_card_) {
        watch_ui::apply_theme_card(del_modal_card_, true, 22);
    }
    if (del_modal_title_) lv_obj_set_style_text_color(del_modal_title_, watch_ui::lv_col(t.text), 0);
    if (del_modal_sub_) lv_obj_set_style_text_color(del_modal_sub_, watch_ui::lv_col(t.text_sub), 0);
    if (del_cancel_btn_) {
        watch_ui::apply_circle_button(del_cancel_btn_, t.surface_hi, t.surface_press);
        lv_obj_t *l = lv_obj_get_child(del_cancel_btn_, 0);
        if (l) lv_obj_set_style_text_color(l, watch_ui::lv_col(t.text), 0);
    }
    if (del_confirm_btn_) {
        watch_ui::apply_circle_button(del_confirm_btn_, t.danger, t.surface_press);
    }
    update_filter_buttons();
}

void ScreenAlbum::update_filter_buttons()
{
    const auto &t = watch_ui::theme();
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *b = filter_btns_[i];
        if (!b) continue;
        const bool active = (static_cast<int>(filter_) == i);
        lv_obj_set_style_bg_color(b, watch_ui::lv_col(active ? t.accent : t.surface), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(b, watch_ui::lv_col(t.surface_press), LV_STATE_PRESSED);
        lv_obj_t *l = lv_obj_get_child(b, 0);
        if (l) {
            lv_obj_set_style_text_color(l, watch_ui::lv_col(active ? t.accent_fg : t.text_sub), 0);
        }
    }
}

void ScreenAlbum::destroy_ui()
{
    cancel_tap_timers();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    grid_view_ = grid_scroll_ = grid_pill_ = grid_pill_lbl_ = grid_box_ = grid_empty_lbl_ = nullptr;
    for (int i = 0; i < 3; ++i) filter_btns_[i] = nullptr;
    viewer_view_ = zoom_scroll_ = media_img_ = viewer_status_lbl_ = counter_pill_ = zoom_pill_ = nullptr;
    back_btn_ = action_btn_ = action_lbl_ = del_btn_ = del_lbl_ = nullptr;
    del_modal_ = del_modal_card_ = del_modal_title_ = del_modal_sub_ = del_cancel_btn_ = del_confirm_btn_ = nullptr;
    vid_hud_ = vid_bar_ = vid_time_lbl_ = nullptr;
}

void ScreenAlbum::release_thumbnails()
{
    ++*thumb_request_;
    thumb_worker_busy_ = false;
    thumb_handoff_failed_.reset();
    if (thumb_retry_timer_) {
        lv_timer_delete(thumb_retry_timer_);
        thumb_retry_timer_ = nullptr;
    }
    for (auto &slot : thumb_slots_) {
        if (slot.img) {
            lv_image_set_src(slot.img, nullptr);
        }
        lv_image_cache_drop(&slot.dsc);
        slot.pixels.reset();
    }
    thumb_slots_.clear();
}

void ScreenAlbum::open_delete_modal()
{
    if (!del_modal_ || filtered_indices_.empty()) return;
    const auto &item = all_items_[filtered_indices_[current_filtered_idx_]];
    if (del_modal_title_) {
        lv_label_set_text(del_modal_title_,
                          item.type == MediaType::Video ? "删除这段录像?" : "删除这张照片?");
    }
    if (del_modal_sub_) {
        lv_label_set_text(del_modal_sub_, format_short_time(item.mtime, item.name).c_str());
    }
    delete_modal_open_ = true;
    lv_obj_remove_flag(del_modal_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(del_modal_);
    watch_ui::slide_in_y(del_modal_card_, 10, 125);
}

void ScreenAlbum::close_delete_modal()
{
    delete_modal_open_ = false;
    if (del_modal_) {
        lv_obj_add_flag(del_modal_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenAlbum::confirm_delete_current()
{
    if (!delete_modal_open_) return;
    close_delete_modal();
    if (filtered_indices_.empty() || current_filtered_idx_ < 0 ||
        current_filtered_idx_ >= static_cast<int>(filtered_indices_.size())) {
        return;
    }

    const int fidx = current_filtered_idx_;
    const int all_idx = filtered_indices_[fidx];
    const std::string victim = all_items_[all_idx].path;

    ++*decode_request_;
    stop_video_playback();
    release_photo();

    const bool on_sd = victim.starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    const bool removed = on_sd
        ? (sd && storage::sd_generation() == scanned_sd_generation_ && std::remove(victim.c_str()) == 0)
        : watch_config::run_on_internal_stack([&victim]() { return std::remove(victim.c_str()) == 0; });
    if (!removed) {
        BROOKESIA_LOGW("Album: failed to remove %1%", victim);
        if (viewer_status_lbl_) {
            lv_label_set_text(viewer_status_lbl_, on_sd && !storage::sd_ready() ?
                              storage::sd_unavailable_message() : "删除失败");
            lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    BROOKESIA_LOGI("Album: deleted %1%", victim);

    /* Rebuild the page so a deletion pulls in the next item at its boundary. */
    all_items_.erase(all_items_.begin() + all_idx);
    filtered_indices_.erase(filtered_indices_.begin() + fidx);
    for (int &idx : filtered_indices_) {
        if (idx > all_idx) --idx;
    }

    render_grid();

    if (filtered_indices_.empty()) {
        show_grid_view(true);
        return;
    }

    /* Stay in viewer: advance to next item, or previous if deleted item was the last one */
    const int next_fidx = (fidx < static_cast<int>(filtered_indices_.size()))
                              ? fidx
                              : static_cast<int>(filtered_indices_.size()) - 1;
    open_media_index(next_fidx);
}

void ScreenAlbum::scan_media()
{
    rescan_on_grid_ = false;
    all_items_.clear();
    filtered_indices_.clear();
    release_thumbnails();
    if (grid_box_) lv_obj_clean(grid_box_);
    if (grid_empty_lbl_) {
        lv_label_set_text(grid_empty_lbl_, "正在读取相册...");
        lv_obj_remove_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);
    }

    const auto gen = scan_request_;
    const uint32_t req = ++*gen;

    if (!Display::get_instance().send_storage_task([this, gen, req]() {
        if (gen->load() != req) return;
        storage::mount();
        storage::SdAccess sd;
        const auto card_generation = storage::sd_generation();
        const std::string pdir = storage::photo_dir();
        std::vector<MediaItem> found;

        auto scan_folder = [&](const std::string &dir_path) {
            if (dir_path.empty() || (dir_path.starts_with("/sdcard/") && !sd)) return;
            auto do_scan = [&]() -> bool {
                DIR *dir = opendir(dir_path.c_str());
                if (!dir) return false;
                while (const auto *ent = readdir(dir)) {
                    if (gen->load() != req) break;
                    if (ent->d_name[0] == '.') continue;
                    const bool video = is_video_file(ent->d_name);
                    if (!video && !is_photo_file(ent->d_name)) continue;
                    MediaItem it;
                    it.name = ent->d_name;
                    it.path = dir_path + "/" + it.name;
                    it.type = video ? MediaType::Video : MediaType::Photo;
                    struct stat st{};
                    if (stat(it.path.c_str(), &st) != 0 || st.st_size <= 0 || !S_ISREG(st.st_mode)) continue;
                    it.mtime = media_decoder::media_file_time(it.path.c_str(), st.st_mtime);
                    found.push_back(std::move(it));
                }
                closedir(dir);
                return true;
            };
            if (dir_path.starts_with("/sdcard/")) {
                (void)do_scan();
            } else {
                (void)watch_config::run_on_internal_stack(do_scan);
            }
        };

        scan_folder(pdir);
        if (sd && pdir != storage::record_dir()) scan_folder(storage::record_dir());

        /* Sort chronologically newest-first with sequence-anchored placement for any undated captures */
        media_sort::sort_media_chronologically(
            found,
            [](const MediaItem &item) { return std::string_view(item.name); },
            [](const MediaItem &item) { return item.type == MediaType::Video; },
            [](const MediaItem &item) { return item.mtime; });
        const auto videos = std::count_if(found.begin(), found.end(), [](const MediaItem &item) {
            return item.type == MediaType::Video;
        });
        const auto undated = std::count_if(found.begin(), found.end(), [](const MediaItem &item) {
            return !media_decoder::valid_media_time(item.mtime);
        });
        ESP_LOGI("Album", "Scanned %u items (%u videos, %u undated)",
                 static_cast<unsigned>(found.size()), static_cast<unsigned>(videos),
                 static_cast<unsigned>(undated));

        Display::get_instance().send_display_task([this, gen, req, card_generation, items = std::move(found)]() mutable {
            if (gen->load() != req || !is_active_.load(std::memory_order_acquire)) return;
            scanned_sd_generation_ = card_generation;
            all_items_ = std::move(items);
            rebuild_filtered();
            render_grid();
        });
    })) {
        if (grid_empty_lbl_) {
            lv_label_set_text(grid_empty_lbl_, "相册忙，请重试");
            lv_obj_remove_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenAlbum::rebuild_filtered()
{
    filtered_indices_.clear();
    for (int i = 0; i < static_cast<int>(all_items_.size()); ++i) {
        if (filter_ == FilterMode::Photo && all_items_[i].type != MediaType::Photo) continue;
        if (filter_ == FilterMode::Video && all_items_[i].type != MediaType::Video) continue;
        filtered_indices_.push_back(i);
    }
}

void ScreenAlbum::render_grid()
{
    if (!grid_box_) return;
    release_thumbnails();
    lv_obj_clean(grid_box_);

    const auto &t = watch_ui::theme();
    const size_t count = filtered_indices_.size();
    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "相册 · %u项", static_cast<unsigned>(count));
    if (grid_pill_lbl_) lv_label_set_text(grid_pill_lbl_, hdr);

    if (filtered_indices_.empty()) {
        if (grid_empty_lbl_) {
            lv_label_set_text(grid_empty_lbl_,
                              filter_ == FilterMode::Video ? (storage::sd_ready() ? "暂无录像" : storage::sd_unavailable_message())
                              : (filter_ == FilterMode::Photo ? "暂无照片" : "暂无照片或录像"));
            lv_obj_remove_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (grid_empty_lbl_) lv_obj_add_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);

    grid_offset_ = std::min(grid_offset_, ((count - 1) / kMediaPageItems) * kMediaPageItems);
    const size_t show_count = std::min(count - grid_offset_, kMediaPageItems);
    thumb_slots_.resize(show_count);

    if (count > kMediaPageItems) {
        auto *pager = lv_obj_create(grid_box_);
        lv_obj_remove_style_all(pager);
        lv_obj_set_size(pager, 248, kPagerHeight);
        lv_obj_remove_flag(pager, LV_OBJ_FLAG_SCROLLABLE);
        auto *page = lv_label_create(pager);
        lv_obj_set_style_text_font(page, &font_ui_14, 0);
        lv_obj_set_style_text_color(page, watch_ui::lv_col(t.text_sub), 0);
        lv_label_set_text_fmt(page, "%u / %u", static_cast<unsigned>(grid_offset_ / kMediaPageItems + 1),
                             static_cast<unsigned>((count + kMediaPageItems - 1) / kMediaPageItems));
        lv_obj_center(page);
        const auto page_button = [this, &t, pager](const char *label, size_t offset, lv_align_t align) {
            auto *button = lv_button_create(pager);
            watch_ui::apply_theme_card(button, true, 14);
            lv_obj_set_size(button, 78, kPagerHeight);
            lv_obj_align(button, align, 0, 0);
            auto *text = lv_label_create(button);
            lv_obj_set_style_text_font(text, &font_ui_14, 0);
            lv_obj_set_style_text_color(text, watch_ui::lv_col(t.text), 0);
            lv_label_set_text(text, label);
            lv_obj_center(text);
            lv_obj_set_user_data(button, reinterpret_cast<void *>(offset));
            lv_obj_add_event_cb(button, [](lv_event_t *e) {
                auto &display = Display::get_instance();
                if (!display.is_click_allowed()) return;
                auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
                auto *obj = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                const auto offset = reinterpret_cast<size_t>(lv_obj_get_user_data(obj));
                const auto gen = self->thumb_request_;
                const auto req = gen->load();
                display.send_display_task([self, gen, req, offset] {
                    if (gen->load() != req) return;
                    if (!self->is_active_.load() || self->view_mode_ != ViewMode::Grid) return;
                    self->grid_offset_ = offset;
                    self->saved_grid_scroll_y_ = 0;
                    self->render_grid();
                });
            }, LV_EVENT_SHORT_CLICKED, this);
        };
        if (grid_offset_ > 0) page_button("上一页", grid_offset_ - kMediaPageItems, LV_ALIGN_LEFT_MID);
        if (grid_offset_ + show_count < count) page_button("下一页", grid_offset_ + show_count, LV_ALIGN_RIGHT_MID);
    }

    for (size_t i = 0; i < show_count; ++i) {
        const size_t index = grid_offset_ + i;
        const auto &item = all_items_[filtered_indices_[index]];
        const bool is_vid = (item.type == MediaType::Video);

        lv_obj_t *tile = lv_obj_create(grid_box_);
        lv_obj_remove_style_all(tile);
        watch_ui::apply_theme_card(tile, false, 16);
        watch_ui::apply_theme_press(tile);
        lv_obj_set_size(tile, kTileSize, kTileSize);
        /* Zero clip_corner! Rounded corners are baked directly into decoded RGB565 thumbnails
         * for 60 FPS scroll without LVGL offscreen ARGB8888 layers. */
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_SCROLL_CHAIN);
        /* LVGL GitHub best practice: clear PRESS_LOCK so dragging off/scrolling never fires click */
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(tile, reinterpret_cast<void *>(static_cast<uintptr_t>(index)));
        lv_obj_add_event_cb(tile, [](lv_event_t *e) {
            auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
            auto *obj = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !obj || !Display::get_instance().is_click_allowed()) return;
            if (self->grid_scroll_ &&
                (lv_obj_is_scrolling(self->grid_scroll_) ||
                 lv_obj_has_state(self->grid_scroll_, LV_STATE_SCROLLED))) {
                return;
            }
            const int fidx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(obj)));
            self->open_media_index(fidx);
        }, LV_EVENT_SHORT_CLICKED, this);

        /* Placeholder icon shown until background HW JPEG thumbnail arrives */
        lv_obj_t *ph = lv_label_create(tile);
        lv_obj_set_style_text_font(ph, &font_icons, 0);
        lv_obj_set_style_text_color(ph, watch_ui::lv_col(t.text_sub), 0);
        lv_label_set_text(ph, is_vid ? WI_VIDEO : WI_ALBUM);
        lv_obj_center(ph);

        lv_obj_t *img = lv_image_create(tile);
        lv_obj_set_size(img, kThumbSize, kThumbSize);
        lv_obj_center(img);
        lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);

        thumb_slots_[i].tile = tile;
        thumb_slots_[i].ph = ph;
        thumb_slots_[i].img = img;
        thumb_slots_[i].state = ThumbState::Pending;

        /* Video badge overlay (top-right) */
        if (is_vid) {
            lv_obj_t *badge = lv_label_create(tile);
            lv_obj_set_style_text_font(badge, &font_ui_14, 0);
            lv_obj_set_style_text_color(badge, lv_color_white(), 0);
            lv_obj_set_style_bg_color(badge, watch_ui::lv_col(t.accent), 0);
            lv_obj_set_style_bg_opa(badge, 220, 0);
            lv_obj_set_style_radius(badge, 10, 0);
            lv_obj_set_style_pad_hor(badge, 6, 0);
            lv_obj_set_style_pad_ver(badge, 1, 0);
            lv_label_set_text(badge, "录像");
            lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, -6, 6);
            thumb_slots_[i].badge = badge;
        }

        /* Bottom timestamp strip (inset slightly inside rounded tile corners) */
        lv_obj_t *ts = lv_label_create(tile);
        lv_obj_set_style_text_font(ts, &font_ui_14, 0);
        lv_obj_set_style_text_color(ts, lv_color_white(), 0);
        lv_obj_set_style_bg_color(ts, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(ts, 165, 0);
        lv_obj_set_style_radius(ts, 8, 0);
        lv_obj_set_width(ts, 108);
        lv_obj_set_style_pad_hor(ts, 5, 0);
        lv_obj_set_style_pad_ver(ts, 1, 0);
        lv_label_set_long_mode(ts, LV_LABEL_LONG_CLIP);
        lv_label_set_text(ts, format_short_time(item.mtime, "时间未知").c_str());
        lv_obj_align(ts, LV_ALIGN_BOTTOM_MID, 0, -4);
    }

    if (grid_scroll_) {
        lv_obj_scroll_to_y(grid_scroll_, saved_grid_scroll_y_, LV_ANIM_OFF);
    }

    // release_thumbnails() already invalidated the previous page. Scroll callbacks
    // may have started decoding the new page during scroll_to_y above.
    resume_thumbnail_decoding();
}

std::shared_ptr<uint16_t> ScreenAlbum::evict_farthest_thumb_if_needed()
{
    size_t ready_cnt = 0;
    for (const auto &s : thumb_slots_) {
        if (s.state == ThumbState::Ready) ++ready_cnt;
    }
    if (ready_cnt < kMaxThumbCache) return {};

    const int view_cy = (grid_scroll_ ? static_cast<int>(lv_obj_get_scroll_y(grid_scroll_)) : 0) + 180;
    size_t victim = thumb_slots_.size();
    int max_dist = -1;
    for (size_t i = 0; i < thumb_slots_.size(); ++i) {
        if (thumb_slots_[i].state != ThumbState::Ready) continue;
        const int pager = filtered_indices_.size() > kMediaPageItems ? kPagerHeight + kGridGap : 0;
        const int tile_cy = 100 + pager + static_cast<int>(i / 2) * kGridPitch + kTileSize / 2;
        const int d = std::abs(tile_cy - view_cy);
        if (d > max_dist) {
            max_dist = d;
            victim = i;
        }
    }
    if (victim < thumb_slots_.size()) {
        auto &s = thumb_slots_[victim];
        if (s.img) {
            lv_image_set_src(s.img, nullptr);
            lv_obj_add_flag(s.img, LV_OBJ_FLAG_HIDDEN);
        }
        if (s.ph) lv_obj_remove_flag(s.ph, LV_OBJ_FLAG_HIDDEN);
        lv_image_cache_drop(&s.dsc);
        s.dsc = {};
        s.state = ThumbState::Pending;
        return std::move(s.pixels);
    }
    return {};
}

void ScreenAlbum::resume_thumbnail_decoding()
{
    if (thumb_handoff_failed_ && thumb_handoff_failed_->exchange(false)) {
        // A full display queue dropped the result. Requeue on the LVGL thread only.
        for (auto &slot : thumb_slots_) {
            if (slot.state == ThumbState::Decoding) slot.state = ThumbState::Pending;
        }
        thumb_worker_busy_ = false;
    }
    if (thumb_worker_busy_ || view_mode_ != ViewMode::Grid || !is_active_.load(std::memory_order_acquire)) {
        return;
    }
    const int view_cy = (grid_scroll_ ? static_cast<int>(lv_obj_get_scroll_y(grid_scroll_)) : 0) + 180;
    size_t best = thumb_slots_.size();
    // The viewport and its two neighbors keep the preview ready without cycling distant entries.
    int best_dist = kThumbRadius;
    for (size_t i = 0; i < thumb_slots_.size() && grid_offset_ + i < filtered_indices_.size(); ++i) {
        if (thumb_slots_[i].state != ThumbState::Pending) continue;
        const int pager = filtered_indices_.size() > kMediaPageItems ? kPagerHeight + kGridGap : 0;
        const int tile_cy = 100 + pager + static_cast<int>(i / 2) * kGridPitch + kTileSize / 2;
        const int d = std::abs(tile_cy - view_cy);
        if (d < best_dist) {
            best_dist = d;
            best = i;
        }
    }
    if (best < thumb_slots_.size()) {
        decode_thumb_slot(thumb_request_->load(), best);
    } else if (thumb_retry_timer_) {
        lv_timer_pause(thumb_retry_timer_);
    }
}

void ScreenAlbum::decode_thumb_slot(uint32_t req_id, size_t slot_idx)
{
    if (slot_idx >= thumb_slots_.size() || grid_offset_ >= filtered_indices_.size() ||
            slot_idx >= filtered_indices_.size() - grid_offset_) return;
    if (thumb_request_->load() != req_id || view_mode_ != ViewMode::Grid) return;

    auto reusable_pixels = evict_farthest_thumb_if_needed();
    thumb_worker_busy_ = true;
    thumb_slots_[slot_idx].state = ThumbState::Decoding;

    const auto &item = all_items_[filtered_indices_[grid_offset_ + slot_idx]];
    const std::string path = item.path;
    const bool is_vid = (item.type == MediaType::Video);
    const uint32_t corner_bg = watch_ui::theme().surface;
    auto treq_ptr = thumb_request_;
    if (!thumb_handoff_failed_) thumb_handoff_failed_ = std::make_shared<std::atomic<bool>>(false);
    if (!thumb_retry_timer_) {
        thumb_retry_timer_ = lv_timer_create([](lv_timer_t *timer) {
            auto *self = static_cast<ScreenAlbum *>(lv_timer_get_user_data(timer));
            self->resume_thumbnail_decoding();
        }, 250, this);
    }
    if (thumb_retry_timer_) lv_timer_resume(thumb_retry_timer_);

    if (!Display::get_instance().send_camera_task([
            this, path, is_vid, corner_bg, treq_ptr, req_id, slot_idx, failure = thumb_handoff_failed_,
            pixels = std::move(reusable_pixels)]() mutable {
        if (treq_ptr->load() != req_id) return;
        if (!pixels) {
            auto *buf = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                16, static_cast<size_t>(kThumbSize) * kThumbSize * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
            pixels.reset(buf, heap_caps_free);
        }
        int dur_sec = 0;
        const bool ok = pixels && media_decoder::decode_square_thumbnail_rgb565(
            path.c_str(), is_vid, pixels.get(), kThumbSize, &dur_sec, corner_bg);

        if (!Display::get_instance().send_display_task([this, treq_ptr, req_id, slot_idx, pixels, ok, dur_sec, is_vid]() {
            if (treq_ptr->load() != req_id) return;
            thumb_worker_busy_ = false;
            if (!is_active_.load(std::memory_order_acquire)) return;

            if (slot_idx < thumb_slots_.size()) {
                auto &slot = thumb_slots_[slot_idx];
                if (ok && slot.img) {
                    slot.pixels = pixels;
                    slot.dsc = {};
                    slot.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
                    slot.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
                    slot.dsc.header.w = kThumbSize;
                    slot.dsc.header.h = kThumbSize;
                    slot.dsc.header.stride = kThumbSize * 2;
                    slot.dsc.data_size = kThumbSize * kThumbSize * 2;
                    slot.dsc.data = reinterpret_cast<const uint8_t *>(pixels.get());
                    lv_image_set_src(slot.img, &slot.dsc);
                    lv_obj_remove_flag(slot.img, LV_OBJ_FLAG_HIDDEN);
                    if (slot.ph) lv_obj_add_flag(slot.ph, LV_OBJ_FLAG_HIDDEN);
                    if (is_vid && dur_sec > 0 && slot.badge) {
                        char bbuf[16];
                        std::snprintf(bbuf, sizeof(bbuf), "%ds", dur_sec);
                        lv_label_set_text(slot.badge, bbuf);
                    }
                    slot.state = ThumbState::Ready;
                } else {
                    slot.state = ThumbState::Failed;
                }
            }
            resume_thumbnail_decoding();
        })) failure->store(true);
    })) {
        thumb_worker_busy_ = false;
        thumb_slots_[slot_idx].state = ThumbState::Pending;
    }
}

void ScreenAlbum::show_grid_view(bool animate)
{
    ++*decode_request_;
    stop_video_playback();
    close_delete_modal();
    set_zoom(false);
    release_photo();

    view_mode_ = ViewMode::Grid;
    cancel_tap_timers();
    if (viewer_view_) lv_obj_add_flag(viewer_view_, LV_OBJ_FLAG_HIDDEN);
    if (grid_view_) lv_obj_remove_flag(grid_view_, LV_OBJ_FLAG_HIDDEN);
    if (grid_scroll_) lv_obj_scroll_to_y(grid_scroll_, saved_grid_scroll_y_, LV_ANIM_OFF);
    if (animate && grid_view_) {
        watch_ui::slide_in_x(grid_view_, -20, 120);
    }
    /* Resume decoding any tiles that were still pending when user opened a photo! */
    resume_thumbnail_decoding();
}

void ScreenAlbum::open_media_index(int filtered_idx)
{
    if (filtered_indices_.empty() || filtered_idx < 0 ||
        filtered_idx >= static_cast<int>(filtered_indices_.size())) {
        show_grid_view();
        return;
    }
    if (grid_scroll_ && view_mode_ == ViewMode::Grid) {
        saved_grid_scroll_y_ = lv_obj_get_scroll_y(grid_scroll_);
    }
    current_filtered_idx_ = filtered_idx;
    cancel_tap_timers();
    close_delete_modal();
    stop_video_playback();
    release_photo();
    set_zoom(false);
    hud_visible_ = true;

    const auto &item = all_items_[filtered_indices_[filtered_idx]];
    if (grid_view_) lv_obj_add_flag(grid_view_, LV_OBJ_FLAG_HIDDEN);
    if (viewer_view_) lv_obj_remove_flag(viewer_view_, LV_OBJ_FLAG_HIDDEN);
    for (auto *control : {counter_pill_, back_btn_, del_btn_}) {
        watch_ui::slide_in_y(control, -6, 120);
    }

    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "%d/%u · %s",
                  filtered_idx + 1,
                  static_cast<unsigned>(filtered_indices_.size()),
                  format_short_time(item.mtime, item.name).c_str());
    if (counter_pill_) lv_label_set_text(counter_pill_, hdr);

    if (item.type == MediaType::Video) {
        view_mode_ = ViewMode::Video;
        show_video_item(item);
    } else {
        view_mode_ = ViewMode::Photo;
        show_photo_item(item);
    }
    set_hud_visible(true);
}

bool ScreenAlbum::owns_zoom_gesture() const
{
    return zoom_dragging_ || second_tap_armed_ ||
           esp_timer_get_time() < zoom_gesture_guard_until_us_;
}

void ScreenAlbum::navigate_media(int delta)
{
    if (!is_subview_open() || delete_modal_open_ || zoomed_ || filtered_indices_.size() <= 1) return;
    const int n = static_cast<int>(filtered_indices_.size());
    const int next_idx = (current_filtered_idx_ + delta + n) % n;
    open_media_index(next_idx);
}

void ScreenAlbum::cancel_tap_timers()
{
    if (single_tap_timer_) {
        lv_timer_delete(single_tap_timer_);
        single_tap_timer_ = nullptr;
    }
    hide_zoom_pill();
    tap_pending_us_ = 0;
    second_tap_armed_ = false;
    zoom_dragging_ = false;
    zoom_gesture_guard_until_us_ = 0;
}

void ScreenAlbum::hide_zoom_pill()
{
    if (zoom_hide_timer_) {
        lv_timer_delete(zoom_hide_timer_);
        zoom_hide_timer_ = nullptr;
    }
    if (zoom_pill_) {
        lv_obj_add_flag(zoom_pill_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenAlbum::show_zoom_pill(float scale, uint32_t auto_hide_ms)
{
    if (!zoom_pill_) return;
    if (zoom_hide_timer_) {
        lv_timer_delete(zoom_hide_timer_);
        zoom_hide_timer_ = nullptr;
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.1fx", static_cast<double>(scale));
    if (std::strcmp(lv_label_get_text(zoom_pill_), buf) != 0) {
        lv_label_set_text(zoom_pill_, buf);
    }
    lv_obj_align(zoom_pill_, LV_ALIGN_TOP_MID, 0, 294);
    lv_obj_remove_flag(zoom_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(zoom_pill_);
    if (auto_hide_ms > 0) {
        zoom_hide_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *s = static_cast<ScreenAlbum *>(lv_timer_get_user_data(t));
            if (!s) return;
            s->zoom_hide_timer_ = nullptr;
            if (s->zoom_pill_) lv_obj_add_flag(s->zoom_pill_, LV_OBJ_FLAG_HIDDEN);
        }, auto_hide_ms, this);
        if (zoom_hide_timer_) lv_timer_set_repeat_count(zoom_hide_timer_, 1);
    }
}

void ScreenAlbum::set_zoom(bool zoomed)
{
    if (zoomed && !photo_pixels_) return;
    const float target = zoomed ? media_resample::fill_zoom(photo_dsc_.header.w, photo_dsc_.header.h) : 1.0f;
    set_zoom_scale(target, true);
}

void ScreenAlbum::set_zoom_scale(float scale, bool allow_scroll)
{
    if (scale > 1.0f && !photo_pixels_) return;
    // Invalidate an older detail decode on any new zoom gesture. Never cancel
    // the initial file read or a video worker from here.
    if (photo_pixels_ && view_mode_ == ViewMode::Photo) {
        ++*decode_request_;
        if (detail_pixels_) {
            if (media_img_ && lv_image_get_src(media_img_) == &detail_dsc_) {
                lv_image_set_src(media_img_, &photo_dsc_);
            }
            lv_image_cache_drop(&detail_dsc_);
            detail_dsc_ = {};
            detail_pixels_.reset();
        }
    }
    const bool was_zoomed = zoomed_;
    zoom_scale_ = std::clamp(scale, 1.0f, 2.5f);
    zoomed_ = (zoom_scale_ > 1.05f) && (view_mode_ == ViewMode::Photo);
    if (!media_img_ || !zoom_scroll_) return;
    lv_obj_stop_scroll_anim(zoom_scroll_);
    const int32_t src_w = photo_dsc_.header.w > 0 ? static_cast<int32_t>(photo_dsc_.header.w) : kPhotoW;
    const int32_t src_h = photo_dsc_.header.h > 0 ? static_cast<int32_t>(photo_dsc_.header.h) : kPhotoH;
    if (zoomed_) {
        const uint32_t lv_scale = static_cast<uint32_t>(std::lround(zoom_scale_ * 256.0f));
        const int32_t scaled_w = static_cast<int32_t>((static_cast<uint32_t>(src_w) * lv_scale) / 256U);
        const int32_t scaled_h = static_cast<int32_t>((static_cast<uint32_t>(src_h) * lv_scale) / 256U);
        /* Reset alignment from LV_ALIGN_CENTER -> LV_ALIGN_TOP_LEFT so scroll coordinates stay strictly >= 0. */
        lv_obj_set_align(media_img_, LV_ALIGN_TOP_LEFT);
        lv_image_set_pivot(media_img_, 0, 0);
        lv_image_set_inner_align(media_img_, LV_IMAGE_ALIGN_TOP_LEFT);
        lv_image_set_scale(media_img_, lv_scale);
        lv_obj_set_size(media_img_, scaled_w, scaled_h);
        lv_obj_set_pos(media_img_,
                       std::max<int32_t>(0, (kScreenSize - scaled_w) / 2),
                       std::max<int32_t>(0, (kScreenSize - scaled_h) / 2));
        if (allow_scroll) {
            lv_obj_add_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_scroll_dir(zoom_scroll_, LV_DIR_ALL);
        } else {
            lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
        }
        lv_obj_update_layout(zoom_scroll_);
        const auto offset = [this](int32_t size, float center) {
            const int32_t limit = std::max<int32_t>(0, size - kScreenSize);
            if (!zoom_dragging_) return limit / 2;
            return std::clamp<int32_t>(std::lround(center * size) - kScreenSize / 2, 0, limit);
        };
        lv_obj_scroll_to(zoom_scroll_, offset(scaled_w, drag_center_x_), offset(scaled_h, drag_center_y_), LV_ANIM_OFF);
        if (allow_scroll && std::max(src_w, src_h) == kPhotoW) {
            load_zoom_detail(scaled_w, scaled_h);
        }
    } else {
        zoom_scale_ = 1.0f;
        lv_image_set_scale(media_img_, 256);
        lv_image_set_inner_align(media_img_, LV_IMAGE_ALIGN_CENTER);
        lv_obj_set_size(media_img_, src_w, src_h);
        lv_obj_align(media_img_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_scroll_to(zoom_scroll_, 0, 0, LV_ANIM_OFF);
        lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
    }
    // Get controls out of the way when zooming in. A tap can always bring them back.
    set_hud_visible(was_zoomed == zoomed_ ? hud_visible_ : !zoomed_);
}

void ScreenAlbum::set_hud_visible(bool visible)
{
    hud_visible_ = visible;
    auto apply = [](lv_obj_t *o, bool show) {
        if (!o) return;
        if (show) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    apply(counter_pill_, visible);
    apply(back_btn_, visible);
    apply(del_btn_, visible);
    apply(action_btn_, visible && view_mode_ == ViewMode::Video);
    apply(vid_hud_, visible && view_mode_ == ViewMode::Video);
    apply(vid_time_lbl_, visible && view_mode_ == ViewMode::Video);
}

void ScreenAlbum::release_photo()
{
    if (media_img_) lv_image_set_src(media_img_, nullptr);
    lv_image_cache_drop(&detail_dsc_);
    lv_image_cache_drop(&photo_dsc_);
    detail_dsc_ = {};
    photo_dsc_ = {};
    detail_pixels_.reset();
    photo_pixels_.reset();
}

static void set_photo_descriptor(lv_image_dsc_t &desc, const uint16_t *pixels, int w, int h)
{
    desc = {};
    desc.header.magic = LV_IMAGE_HEADER_MAGIC;
    desc.header.cf = LV_COLOR_FORMAT_RGB565;
    desc.header.w = w;
    desc.header.h = h;
    desc.header.stride = w * 2;
    desc.data_size = static_cast<uint32_t>(w) * h * 2;
    desc.data = reinterpret_cast<const uint8_t *>(pixels);
}

void ScreenAlbum::load_zoom_detail(int width, int height)
{
    if (current_filtered_idx_ < 0 || current_filtered_idx_ >= static_cast<int>(filtered_indices_.size())) return;
    const int idx = filtered_indices_[current_filtered_idx_];
    if (idx < 0 || idx >= static_cast<int>(all_items_.size())) return;
    const int edge = std::max(width, height);
    if (edge <= kPhotoW || edge > 900) return;
    const auto gen = decode_request_;
    const auto request = gen->load();
    // Keep gestures responsive using the fitted photo until the original
    // finishes decoding. Decode only once on release, preserving pan offsets.
    Display::get_instance().send_camera_task(
        [this, gen, request, width, height, edge, path = all_items_[idx].path]() {
            if (gen->load() != request) return;
            // Allow for the sub-pixel rounding of the fitted short edge, without reserving
            // a square 900x900 image for a wide shot.
            const int max_w = std::min(width + 3, edge), max_h = std::min(height + 3, edge);
            const size_t bytes = static_cast<size_t>(max_w) * max_h * sizeof(uint16_t);
            std::shared_ptr<uint16_t> detail(
                static_cast<uint16_t *>(heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM)), heap_caps_free);
            int w = 0, h = 0;
            if (!detail ||
                !hw_jpeg::decode_file_to_rgb565(path.c_str(), 2 * 1024 * 1024, detail.get(), max_w, max_h, &w, &h,
                                                true) ||
                w <= 0 || h <= 0 || std::max(w, h) <= kPhotoW || gen->load() != request)
                return;
            Display::get_instance().send_display_task([this, gen, request, width, height, detail, w, h]() {
                if (gen->load() != request || !zoomed_ || view_mode_ != ViewMode::Photo || !photo_pixels_) return;
                detail_pixels_ = detail;
                set_photo_descriptor(detail_dsc_, detail.get(), w, h);
                lv_image_set_src(media_img_, &detail_dsc_);
                // LVGL truncates transformed extents, so round up to cover the fitted image.
                lv_image_set_scale_x(media_img_, (width * 256 + w - 1) / w);
                lv_image_set_scale_y(media_img_, (height * 256 + h - 1) / h);
                ESP_LOGI("Album", "Photo detail ready %dx%d for %dx%d", w, h, width, height);
            });
        });
}

void ScreenAlbum::show_photo_item(const MediaItem &item)
{
    if (vid_hud_) lv_obj_add_flag(vid_hud_, LV_OBJ_FLAG_HIDDEN);
    if (vid_time_lbl_) lv_obj_add_flag(vid_time_lbl_, LV_OBJ_FLAG_HIDDEN);
    if (action_btn_) lv_obj_add_flag(action_btn_, LV_OBJ_FLAG_HIDDEN);
    if (media_img_) lv_obj_add_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
    if (viewer_status_lbl_) {
        lv_label_set_text(viewer_status_lbl_, "正在读取照片...");
        lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
    }

    const auto gen = decode_request_;
    const uint32_t req = ++*gen;
    if (!Display::get_instance().send_camera_task([this, path = item.path, gen, req]() {
        if (gen->load() != req) return;
        auto *pixels = static_cast<uint16_t *>(heap_caps_aligned_alloc(
            16, static_cast<size_t>(kPhotoW) * kPhotoH * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
        std::shared_ptr<uint16_t> decoded(pixels, heap_caps_free);
        int w = 0, h = 0;
        const bool ready = pixels && hw_jpeg::decode_file_to_rgb565(
            path.c_str(), 2 * 1024 * 1024, pixels, kPhotoW, kPhotoH, &w, &h, true);
        Display::get_instance().send_display_task([this, gen, req, decoded, ready, w, h, on_sd = path.starts_with("/sdcard/")]() {
            if (gen->load() != req || view_mode_ != ViewMode::Photo) return;
            if (!ready) {
                if (viewer_status_lbl_) {
                    lv_label_set_text(viewer_status_lbl_, on_sd && !storage::sd_ready() ?
                                      storage::sd_unavailable_message() : "无法读取照片");
                    lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
                }
                return;
            }
            lv_image_set_src(media_img_, nullptr);
            lv_image_cache_drop(&photo_dsc_);
            photo_pixels_ = decoded;
            set_photo_descriptor(photo_dsc_, decoded.get(), w, h);
            lv_obj_set_size(media_img_, w, h);
            lv_obj_center(media_img_);
            lv_image_set_src(media_img_, &photo_dsc_);
            lv_obj_remove_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
            if (viewer_status_lbl_) lv_obj_add_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
        });
    }) && viewer_status_lbl_) {
        lv_label_set_text(viewer_status_lbl_, "相册忙，请重试");
    }
}

void ScreenAlbum::cancel_hud_autohide()
{
    if (hud_hide_timer_) {
        lv_timer_delete(hud_hide_timer_);
        hud_hide_timer_ = nullptr;
    }
}

void ScreenAlbum::schedule_hud_autohide()
{
    cancel_hud_autohide();
    if (view_mode_ != ViewMode::Video || video_paused_) return;
    hud_hide_timer_ = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<ScreenAlbum *>(lv_timer_get_user_data(t));
        if (!self) return;
        self->hud_hide_timer_ = nullptr;
        if (self->view_mode_ == ViewMode::Video && !self->video_paused_ && !self->delete_modal_open_) {
            self->set_hud_visible(false);
        }
    }, 3500, this);
    if (hud_hide_timer_) lv_timer_set_repeat_count(hud_hide_timer_, 1);
}

bool ScreenAlbum::owns_video_seek_at(const lv_point_t &point) const
{
    return view_mode_ == ViewMode::Video && hud_visible_ && vid_bar_ &&
           (video_seeking_ || lv_obj_hit_test(vid_bar_, &point));
}

void ScreenAlbum::apply_video_fit()
{
    if (!media_img_ || !video_pixels_) return;
    // Never use LV_IMAGE_ALIGN_COVER software stretching in LVGL — VideoPlayer renders directly
    // into exact FillCircle (360x360) or Centered (360x202 / 256x256) RGB565 dimensions.
    lv_image_set_inner_align(media_img_, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_size(media_img_, video_dsc_.header.w, video_dsc_.header.h);
    lv_obj_center(media_img_);
}

void ScreenAlbum::toggle_video_fit_mode()
{
    video_fullscreen_ = !video_fullscreen_;
    const auto next_fit = video_fullscreen_ ? media_decoder::FitMode::FillCircle
                                            : media_decoder::FitMode::Centered;
    if (video_player_) {
        video_player_->set_fit_mode(next_fit);
    } else if (video_ended_ && !filtered_indices_.empty() &&
               current_filtered_idx_ >= 0 &&
               current_filtered_idx_ < static_cast<int>(filtered_indices_.size())) {
        const auto &item = all_items_[filtered_indices_[current_filtered_idx_]];
        // Playback has already ended (slider sits at EOF); reopen paused at frame 0 in the new
        // aspect mode so toggling circle <-> square never seeks past the last video frame.
        show_video_item(item, 0, true, true);
    }
    if (hud_visible_ && !video_paused_) {
        schedule_hud_autohide();
    }
}

void ScreenAlbum::update_video_time(uint32_t position)
{
    if (!vid_time_lbl_) return;
    const unsigned current = position / 1000U;
    const unsigned total = video_duration_ms_ / 1000U;
    char text[36];
    if (video_duration_ms_) {
        std::snprintf(text, sizeof(text), "%02u:%02u / %02u:%02u",
                      current / 60U, current % 60U, total / 60U, total % 60U);
    } else {
        std::snprintf(text, sizeof(text), "%02u:%02u", current / 60U, current % 60U);
    }
    if (std::strcmp(lv_label_get_text(vid_time_lbl_), text) != 0) lv_label_set_text(vid_time_lbl_, text);
}

void ScreenAlbum::stop_video_playback()
{
    cancel_hud_autohide();
    if (video_player_) {
        video_player_->stop();
        video_player_.reset();
    }
    if (media_img_) {
        lv_image_set_src(media_img_, nullptr);
        lv_image_set_inner_align(media_img_, LV_IMAGE_ALIGN_CENTER);
    }
    lv_image_cache_drop(&video_dsc_);
    video_pixels_.reset();
    video_paused_ = video_ended_ = video_seeking_ = false;
    video_duration_ms_ = 0;

}

void ScreenAlbum::show_video_item(const MediaItem &item, uint32_t position, bool paused, bool keep_fit)
{
    // The worker can still own the player after the album or its viewer has closed.
    const auto gen = decode_request_;
    const auto req = ++*gen;
    stop_video_playback();
    video_paused_ = paused;
    if (!keep_fit) video_fullscreen_ = false;
    if (action_lbl_) {
        lv_obj_set_style_text_font(action_lbl_, &font_icons, 0);
        lv_label_set_text(action_lbl_, paused ? WI_PLAY : WI_PAUSE);
    }
    if (action_btn_) {
        lv_obj_set_style_bg_color(action_btn_, watch_ui::lv_col(watch_ui::theme().accent), 0);
        lv_obj_set_style_bg_opa(action_btn_, LV_OPA_COVER, 0);
    }
    if (vid_bar_) {
        lv_slider_set_range(vid_bar_, 0, 1);
        lv_slider_set_value(vid_bar_, 0, LV_ANIM_OFF);
    }
    if (vid_time_lbl_) lv_label_set_text(vid_time_lbl_, "正在加载视频...");
    if (media_img_) lv_obj_add_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
    if (viewer_status_lbl_) {
        lv_label_set_text(viewer_status_lbl_, "正在加载视频...");
        lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
    }

    auto player = std::make_shared<media_decoder::VideoPlayer>(item.path);
    video_player_ = player;
    const std::weak_ptr<media_decoder::VideoPlayer> weak = player;
    auto on_frame = [this, weak, gen, req](const media_decoder::VideoFrameInfo &info) {
        if (watch_intercom::foreground_call()) return;
        Display::get_instance().send_display_task([this, weak, gen, req, info]() {
            if (gen->load() != req) return;
            auto owner = weak.lock();
            if (!owner || video_player_ != owner || view_mode_ != ViewMode::Video) return;
            const bool first = !video_pixels_;
            const bool geometry_changed = first || video_dsc_.header.w != info.width || video_dsc_.header.h != info.height;
            if (first) {
                video_fullscreen_ = (info.effective_fit == media_decoder::FitMode::FillCircle);
                if (!video_paused_) schedule_hud_autohide();
            }
            lv_image_cache_drop(&video_dsc_);
            auto previous = std::exchange(video_pixels_, info.pixels);
            if (geometry_changed) {
                video_dsc_ = {};
                video_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
                video_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
                video_dsc_.header.w = info.width;
                video_dsc_.header.h = info.height;
                video_dsc_.header.stride = info.width * 2;
                video_dsc_.data_size = static_cast<uint32_t>(info.width) * info.height * 2;
                video_dsc_.data = reinterpret_cast<const uint8_t *>(video_pixels_.get());
                lv_image_set_src(media_img_, &video_dsc_);
                apply_video_fit();
                lv_obj_remove_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
                if (viewer_status_lbl_) lv_obj_add_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
            } else {
                // Steady-state frame: only swap data pointer and invalidate media_img_ (zero background flicker!)
                video_dsc_.data = reinterpret_cast<const uint8_t *>(video_pixels_.get());
                lv_obj_invalidate(media_img_);
            }
            if (!video_seeking_) {
                if (video_duration_ms_ != info.duration_ms) {
                    video_duration_ms_ = info.duration_ms;
                    if (vid_bar_) lv_slider_set_range(vid_bar_, 0, std::max<uint32_t>(1, video_duration_ms_));
                }
                if (vid_bar_) lv_slider_set_value(vid_bar_, info.pts_ms, LV_ANIM_OFF);
                update_video_time(info.pts_ms);
            }
        });
    };

    auto on_error = [this, weak, gen, req, on_sd = item.path.starts_with("/sdcard/")](const std::string &err) {
        Display::get_instance().send_display_task([this, weak, gen, req, err, on_sd]() {
            if (gen->load() != req) return;
            auto owner = weak.lock();
            if (!owner || video_player_ != owner || view_mode_ != ViewMode::Video) return;
            video_player_.reset();
            video_ended_ = video_paused_ = true;
            cancel_hud_autohide();
            set_hud_visible(true);
            if (action_lbl_) lv_label_set_text(action_lbl_, WI_PLAY);
            if (viewer_status_lbl_) {
                lv_label_set_text(viewer_status_lbl_, on_sd && !storage::sd_ready() ?
                                  storage::sd_unavailable_message() : (err.empty() ? "无法播放视频" : err.c_str()));
                lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
            }
        });
    };

    auto on_end = [this, weak, gen, req]() {
        Display::get_instance().send_display_task([this, weak, gen, req]() {
            if (gen->load() != req) return;
            auto owner = weak.lock();
            if (!owner || video_player_ != owner || view_mode_ != ViewMode::Video) return;
            video_player_.reset();
            video_ended_ = video_paused_ = true;
            cancel_hud_autohide();
            set_hud_visible(true);
            if (action_lbl_) lv_label_set_text(action_lbl_, WI_PLAY);
            if (!video_seeking_ && video_duration_ms_) {
                if (vid_bar_) lv_slider_set_value(vid_bar_, video_duration_ms_, LV_ANIM_OFF);
                update_video_time(video_duration_ms_);
            }
        });
    };

    const auto initial_fit = keep_fit
                                 ? (video_fullscreen_ ? media_decoder::FitMode::FillCircle : media_decoder::FitMode::Centered)
                                 : media_decoder::FitMode::Auto;
    if (!player->start(initial_fit, std::move(on_frame), std::move(on_error),
                       std::move(on_end), position, paused)) {
        video_player_.reset();
        video_ended_ = video_paused_ = true;
        if (action_lbl_) lv_label_set_text(action_lbl_, WI_PLAY);
        if (viewer_status_lbl_) {
            lv_label_set_text(viewer_status_lbl_, "视频解码启动失败");
            lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenAlbum::on_storage_changed()
{
    if (!is_active_.load()) return;
    close_delete_modal();
    show_grid_view(false);
    scan_media();
}

void ScreenAlbum::on_media_saved()
{
    if (!is_active_.load(std::memory_order_acquire)) return;
    if (is_subview_open()) rescan_on_grid_ = true;
    else scan_media();
}

bool ScreenAlbum::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%'", get_name(), from_state, action);

    is_active_.store(true, std::memory_order_release);
    apply_theme_styles();
    grid_offset_ = 0;
    saved_grid_scroll_y_ = 0;
    show_grid_view();
    lv_screen_load(root_);

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl), false,
        "Failed to activate LVGL display source for Album"
    );

    scan_media();
    return true;
}

bool ScreenAlbum::on_exit(const std::string &to_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Exiting '%1%' to '%2%' with action '%3%'", get_name(), to_state, action);

    is_active_.store(false, std::memory_order_release);
    ++*decode_request_;
    ++*scan_request_;
    cancel_tap_timers();
    stop_video_playback();
    close_delete_modal();
    release_thumbnails();
    release_photo();
    all_items_.clear();
    filtered_indices_.clear();

    if (to_state != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera)) {
        ai_agents_camera_resume_audio();
    }
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}
