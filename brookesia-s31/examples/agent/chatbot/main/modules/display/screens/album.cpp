/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "album.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "modules/camera_capture.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/storage/storage_manager.hpp"
#include "private/utils.hpp"
#include "src/misc/cache/instance/lv_image_cache.h"

using namespace esp_brookesia;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;

namespace {

constexpr int kScreenSize = 360;
constexpr int kPhotoW = 360;
constexpr int kPhotoH = 360;
constexpr int kThumbSize = 112;    // 112x112 RGB565 = 25,088 B per thumbnail
constexpr size_t kMaxThumbCache = 64; // ~1.56 MB PSRAM peak, viewport-prioritized LRU for >64
constexpr size_t kMaxMediaItems = 128;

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
    return has_ext_ci(name, ".mjpg") || has_ext_ci(name, ".mjpeg");
}

std::string format_short_time(time_t t, const std::string &fallback_name)
{
    if (t > 1700000000) {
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
    ++*thumb_request_;
    stop_video_playback();
    close_delete_modal();
    release_thumbnails();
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
    lv_obj_set_style_pad_column(grid_box_, 12, 0);
    lv_obj_set_style_pad_row(grid_box_, 12, 0);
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

    /* Pannable zoom container for 1.8x photo inspection */
    zoom_scroll_ = lv_obj_create(viewer_view_);
    lv_obj_remove_style_all(zoom_scroll_);
    lv_obj_set_size(zoom_scroll_, kScreenSize, kScreenSize);
    lv_obj_set_pos(zoom_scroll_, 0, 0);
    lv_obj_set_scrollbar_mode(zoom_scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);

    media_img_ = lv_image_create(zoom_scroll_);
    lv_obj_set_pos(media_img_, 0, 0);
    lv_obj_set_size(media_img_, kPhotoW, kPhotoH);
    lv_image_set_scale(media_img_, 256);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(media_img_, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(media_img_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(media_img_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self) self->set_hud_visible(!self->hud_visible_);
    }, LV_EVENT_SHORT_CLICKED, this);

    viewer_status_lbl_ = lv_label_create(viewer_view_);
    lv_obj_set_style_text_font(viewer_status_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(viewer_status_lbl_, lv_color_hex(0xA5B4C4), 0);
    lv_label_set_text(viewer_status_lbl_, "");
    lv_obj_center(viewer_status_lbl_);
    lv_obj_add_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);

    /* Top counter + timestamp capsule */
    counter_pill_ = lv_label_create(viewer_view_);
    lv_label_set_text(counter_pill_, "");
    lv_obj_set_style_text_font(counter_pill_, &font_ui_14, 0);
    lv_obj_set_style_text_color(counter_pill_, lv_color_white(), 0);
    lv_obj_set_style_bg_color(counter_pill_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(counter_pill_, 175, 0);
    lv_obj_set_style_radius(counter_pill_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(counter_pill_, 12, 0);
    lv_obj_set_style_pad_ver(counter_pill_, 4, 0);
    lv_obj_align(counter_pill_, LV_ALIGN_TOP_MID, 0, 20);

    auto make_hud_btn = [this](int size, int x, int y, const char *sym, const lv_font_t *font,
                               lv_obj_t **lbl_out = nullptr) -> lv_obj_t * {
        lv_obj_t *btn = lv_obj_create(viewer_view_);
        lv_obj_remove_style_all(btn);
        lv_obj_set_pos(btn, x, y);
        lv_obj_set_size(btn, size, size);
        lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(btn, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(btn, 175, 0);
        lv_obj_set_style_bg_opa(btn, 235, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, lv_color_white(), 0);
        lv_obj_set_style_border_opa(btn, 85, 0);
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

    /* Prev / Next arrows at equator safe positions */
    prev_btn_ = make_hud_btn(46, 12, 157, WI_BACK, &font_icons);
    lv_obj_add_event_cb(prev_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self || self->filtered_indices_.empty()) return;
        const int n = static_cast<int>(self->filtered_indices_.size());
        self->open_media_index((self->current_filtered_idx_ - 1 + n) % n);
    }, LV_EVENT_SHORT_CLICKED, this);

    next_btn_ = make_hud_btn(46, 302, 157, WI_CHEV_R, &font_icons);
    lv_obj_add_event_cb(next_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self || self->filtered_indices_.empty()) return;
        const int n = static_cast<int>(self->filtered_indices_.size());
        self->open_media_index((self->current_filtered_idx_ + 1) % n);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Video progress HUD (y = 224..256, strictly inside R_safe=172!) */
    vid_hud_ = lv_obj_create(viewer_view_);
    lv_obj_remove_style_all(vid_hud_);
    lv_obj_set_size(vid_hud_, 224, 34);
    lv_obj_align(vid_hud_, LV_ALIGN_TOP_MID, 0, 224);
    lv_obj_set_style_bg_color(vid_hud_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(vid_hud_, 170, 0);
    lv_obj_set_style_radius(vid_hud_, 14, 0);
    lv_obj_remove_flag(vid_hud_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(vid_hud_, LV_OBJ_FLAG_HIDDEN);

    vid_bar_ = lv_bar_create(vid_hud_);
    lv_obj_set_size(vid_bar_, 196, 6);
    lv_obj_align(vid_bar_, LV_ALIGN_TOP_MID, 0, 7);
    lv_bar_set_range(vid_bar_, 0, 100);
    lv_bar_set_value(vid_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(vid_bar_, lv_color_hex(0x2A3240), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(vid_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(vid_bar_, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(vid_bar_, 3, LV_PART_INDICATOR);

    vid_time_lbl_ = lv_label_create(vid_hud_);
    lv_obj_set_style_text_font(vid_time_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(vid_time_lbl_, lv_color_white(), 0);
    lv_label_set_text(vid_time_lbl_, "播放中");
    lv_obj_align(vid_time_lbl_, LV_ALIGN_BOTTOM_MID, 0, -2);

    /* Safe-zone bottom 48x48 action triad (y = 268..316, total span 180px <= W_safe(316)=210px!) */
    back_btn_ = make_hud_btn(48, 90, 268, WI_BACK, &font_icons);
    lv_obj_add_event_cb(back_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (self) self->show_grid_view(true);
    }, LV_EVENT_SHORT_CLICKED, this);

    action_btn_ = make_hud_btn(48, 156, 268, WI_SEARCH, &font_icons, &action_lbl_);
    lv_obj_add_event_cb(action_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->view_mode_ == ViewMode::Photo) {
            self->set_zoom(!self->zoomed_);
        } else if (self->view_mode_ == ViewMode::Video) {
            self->video_paused_ = !self->video_paused_;
            if (self->action_lbl_) {
                lv_label_set_text(self->action_lbl_, self->video_paused_ ? WI_PLAY : WI_PAUSE);
            }
            if (self->vid_time_lbl_) {
                lv_label_set_text(self->vid_time_lbl_, self->video_paused_ ? "已暂停" : "播放中");
            }
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    del_btn_ = make_hud_btn(48, 222, 268, "删除", &font_ui_14, &del_lbl_);
    lv_obj_add_event_cb(del_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlbum *>(lv_event_get_user_data(e));
        if (!self || self->filtered_indices_.empty()) return;
        self->open_delete_modal();
    }, LV_EVENT_SHORT_CLICKED, this);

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
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    grid_view_ = grid_scroll_ = grid_pill_ = grid_pill_lbl_ = grid_box_ = grid_empty_lbl_ = nullptr;
    for (int i = 0; i < 3; ++i) filter_btns_[i] = nullptr;
    viewer_view_ = zoom_scroll_ = media_img_ = viewer_status_lbl_ = counter_pill_ = nullptr;
    prev_btn_ = next_btn_ = back_btn_ = action_btn_ = action_lbl_ = del_btn_ = del_lbl_ = nullptr;
    del_modal_ = del_modal_card_ = del_modal_title_ = del_modal_sub_ = del_cancel_btn_ = del_confirm_btn_ = nullptr;
    vid_hud_ = vid_bar_ = vid_time_lbl_ = nullptr;
}

void ScreenAlbum::release_thumbnails()
{
    ++*thumb_request_;
    thumb_worker_busy_ = false;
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
    if (media_img_) lv_image_set_src(media_img_, nullptr);
    lv_image_cache_drop(&photo_dsc_);
    photo_pixels_.reset();

    const bool on_sd = victim.starts_with("/sdcard/");
    storage::SdAccess sd(on_sd);
    if ((on_sd && !sd) || std::remove(victim.c_str()) != 0) {
        BROOKESIA_LOGW("Album: failed to remove %1%", victim);
        return;
    }
    BROOKESIA_LOGI("Album: deleted %1%", victim);

    /* Remove item from data model without rebuilding the grid or re-decoding other tiles */
    all_items_.erase(all_items_.begin() + all_idx);
    filtered_indices_.erase(filtered_indices_.begin() + fidx);
    for (int &idx : filtered_indices_) {
        if (idx > all_idx) --idx;
    }

    /* Surgically remove ONLY the deleted tile from grid_box_ */
    if (fidx < static_cast<int>(thumb_slots_.size())) {
        auto &slot = thumb_slots_[fidx];
        if (slot.img) lv_image_set_src(slot.img, nullptr);
        lv_image_cache_drop(&slot.dsc);
        slot.pixels.reset();
        if (slot.tile) lv_obj_delete(slot.tile);
        thumb_slots_.erase(thumb_slots_.begin() + fidx);
        for (size_t i = static_cast<size_t>(fidx); i < thumb_slots_.size(); ++i) {
            if (thumb_slots_[i].tile) {
                lv_obj_set_user_data(thumb_slots_[i].tile, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            }
        }
    }

    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "相册 · %u项", static_cast<unsigned>(filtered_indices_.size()));
    if (grid_pill_lbl_) lv_label_set_text(grid_pill_lbl_, hdr);

    if (filtered_indices_.empty()) {
        if (grid_empty_lbl_) {
            lv_label_set_text(grid_empty_lbl_,
                              filter_ == FilterMode::Video ? "暂无录像"
                              : (filter_ == FilterMode::Photo ? "暂无照片" : "暂无照片或录像"));
            lv_obj_remove_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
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
    all_items_.clear();
    filtered_indices_.clear();
    release_thumbnails();
    if (grid_box_) lv_obj_clean(grid_box_);
    if (grid_empty_lbl_) {
        lv_label_set_text(grid_empty_lbl_, "正在读取相册...");
        lv_obj_remove_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);
    }

    const auto gen = decode_request_;
    const uint32_t req = ++*gen;
    const std::string pdir = storage::photo_dir();
    const std::string vdir = storage::sd_ready() ? storage::record_dir() : std::string{};

    if (!Display::get_instance().send_storage_task([this, pdir, vdir, gen, req]() {
        if (gen->load() != req) return;
        storage::SdAccess sd;
        std::vector<MediaItem> found;

        auto scan_folder = [&](const std::string &dir_path, MediaType want_type) {
            if (dir_path.empty() || (dir_path.starts_with("/sdcard/") && !sd)) return;
            DIR *dir = opendir(dir_path.c_str());
            if (!dir) return;
            while (const auto *ent = readdir(dir)) {
                if (gen->load() != req) break;
                if (ent->d_name[0] == '.') continue;
                const bool match = (want_type == MediaType::Photo) ? is_photo_file(ent->d_name)
                                                                   : is_video_file(ent->d_name);
                if (!match) continue;
                MediaItem it;
                it.name = ent->d_name;
                it.path = dir_path + "/" + it.name;
                it.type = want_type;
                struct stat st{};
                if (stat(it.path.c_str(), &st) == 0) {
                    it.mtime = st.st_mtime;
                }
                found.push_back(std::move(it));
                if (found.size() >= kMaxMediaItems) break;
            }
            closedir(dir);
        };

        scan_folder(pdir, MediaType::Photo);
        scan_folder(vdir, MediaType::Video);

        /* Sort chronologically newest-first (fallback to filename descending if mtime equal) */
        std::sort(found.begin(), found.end(), [](const MediaItem &a, const MediaItem &b) {
            if (a.mtime != b.mtime) return a.mtime > b.mtime;
            return a.name > b.name;
        });

        Display::get_instance().send_display_task([this, gen, req, items = std::move(found)]() mutable {
            if (gen->load() != req || !is_active_.load(std::memory_order_acquire)) return;
            all_items_ = std::move(items);
            rebuild_filtered();
            render_grid();
        });
    })) {
        if (grid_empty_lbl_) {
            lv_label_set_text(grid_empty_lbl_, "暂无照片或录像");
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
    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "相册 · %u项", static_cast<unsigned>(filtered_indices_.size()));
    if (grid_pill_lbl_) lv_label_set_text(grid_pill_lbl_, hdr);

    if (filtered_indices_.empty()) {
        if (grid_empty_lbl_) {
            lv_label_set_text(grid_empty_lbl_,
                              filter_ == FilterMode::Video ? "暂无录像"
                              : (filter_ == FilterMode::Photo ? "暂无照片" : "暂无照片或录像"));
            lv_obj_remove_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (grid_empty_lbl_) lv_obj_add_flag(grid_empty_lbl_, LV_OBJ_FLAG_HIDDEN);

    const size_t show_count = std::min<size_t>(filtered_indices_.size(), kMaxMediaItems);
    thumb_slots_.resize(show_count);

    for (size_t i = 0; i < show_count; ++i) {
        const auto &item = all_items_[filtered_indices_[i]];
        const bool is_vid = (item.type == MediaType::Video);

        lv_obj_t *tile = lv_obj_create(grid_box_);
        lv_obj_remove_style_all(tile);
        watch_ui::apply_theme_card(tile, false, 16);
        watch_ui::apply_theme_press(tile);
        lv_obj_set_size(tile, 118, 118);
        /* Zero clip_corner! Rounded corners are baked directly into decoded RGB565 thumbnails
         * for 60 FPS scroll without LVGL offscreen ARGB8888 layers. */
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_SCROLL_CHAIN);
        /* LVGL GitHub best practice: clear PRESS_LOCK so dragging off/scrolling never fires click */
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(tile, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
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
        lv_label_set_text(ph, is_vid ? WI_VIDEO : WI_PICTURES);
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
        lv_label_set_text(ts, format_short_time(item.mtime, item.name).c_str());
        lv_obj_align(ts, LV_ALIGN_BOTTOM_MID, 0, -4);
    }

    if (grid_scroll_) {
        lv_obj_scroll_to_y(grid_scroll_, saved_grid_scroll_y_, LV_ANIM_OFF);
    }

    /* Decode thumbnails viewport-first on background worker so ALL older photos load too! */
    ++*thumb_request_;
    thumb_worker_busy_ = false;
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
        const int tile_cy = 94 + static_cast<int>(i / 2) * 130 + 59;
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
        s.state = ThumbState::Pending;
        return std::move(s.pixels);
    }
    return {};
}

void ScreenAlbum::resume_thumbnail_decoding()
{
    if (thumb_worker_busy_ || view_mode_ != ViewMode::Grid || !is_active_.load(std::memory_order_acquire)) {
        return;
    }
    const int view_cy = (grid_scroll_ ? static_cast<int>(lv_obj_get_scroll_y(grid_scroll_)) : 0) + 180;
    size_t best = thumb_slots_.size();
    // The viewport and its two neighbors keep the preview ready without cycling distant entries.
    int best_dist = round_ui::kScreenSize + round_ui::kScreenSize / 2;
    for (size_t i = 0; i < thumb_slots_.size() && i < filtered_indices_.size(); ++i) {
        if (thumb_slots_[i].state != ThumbState::Pending) continue;
        const int tile_cy = 94 + static_cast<int>(i / 2) * 130 + 59;
        const int d = std::abs(tile_cy - view_cy);
        if (d < best_dist) {
            best_dist = d;
            best = i;
        }
    }
    if (best < thumb_slots_.size()) {
        decode_thumb_slot(thumb_request_->load(), best);
    }
}

void ScreenAlbum::decode_thumb_slot(uint32_t req_id, size_t slot_idx)
{
    if (slot_idx >= thumb_slots_.size() || slot_idx >= filtered_indices_.size()) return;
    if (thumb_request_->load() != req_id || view_mode_ != ViewMode::Grid) return;

    auto reusable_pixels = evict_farthest_thumb_if_needed();
    thumb_worker_busy_ = true;
    thumb_slots_[slot_idx].state = ThumbState::Decoding;

    const auto &item = all_items_[filtered_indices_[slot_idx]];
    const std::string path = item.path;
    const bool is_vid = (item.type == MediaType::Video);
    const uint32_t corner_bg = watch_ui::theme().surface;
    auto treq_ptr = thumb_request_;

    if (!Display::get_instance().send_camera_task([
            this, path, is_vid, corner_bg, treq_ptr, req_id, slot_idx, pixels = std::move(reusable_pixels)]() mutable {
        if (treq_ptr->load() != req_id) return;
        if (!pixels) {
            auto *buf = static_cast<uint16_t *>(heap_caps_aligned_alloc(
                16, static_cast<size_t>(kThumbSize) * kThumbSize * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
            pixels.reset(buf, heap_caps_free);
        }
        int dur_sec = 0;
        const bool ok = pixels && media_decoder::decode_square_thumbnail_rgb565(
            path.c_str(), is_vid, pixels.get(), kThumbSize, &dur_sec, corner_bg);

        Display::get_instance().send_display_task([this, treq_ptr, req_id, slot_idx, path, pixels, ok, dur_sec, is_vid]() {
            if (treq_ptr->load() != req_id) return;
            thumb_worker_busy_ = false;
            if (!is_active_.load(std::memory_order_acquire)) return;

            /* Re-locate slot by path in case an item was deleted while this thumbnail decoded */
            size_t target_idx = thumb_slots_.size();
            if (slot_idx < filtered_indices_.size() && all_items_[filtered_indices_[slot_idx]].path == path) {
                target_idx = slot_idx;
            } else {
                for (size_t k = 0; k < thumb_slots_.size() && k < filtered_indices_.size(); ++k) {
                    if (all_items_[filtered_indices_[k]].path == path) {
                        target_idx = k;
                        break;
                    }
                }
            }

            if (target_idx < thumb_slots_.size()) {
                auto &slot = thumb_slots_[target_idx];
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
        });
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
    if (media_img_) lv_image_set_src(media_img_, nullptr);
    lv_image_cache_drop(&photo_dsc_);
    photo_pixels_.reset();

    view_mode_ = ViewMode::Grid;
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
    close_delete_modal();
    stop_video_playback();
    set_zoom(false);
    hud_visible_ = true;

    const auto &item = all_items_[filtered_indices_[filtered_idx]];
    if (grid_view_) lv_obj_add_flag(grid_view_, LV_OBJ_FLAG_HIDDEN);
    if (viewer_view_) lv_obj_remove_flag(viewer_view_, LV_OBJ_FLAG_HIDDEN);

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

void ScreenAlbum::set_zoom(bool zoomed)
{
    zoomed_ = zoomed;
    if (!media_img_ || !zoom_scroll_) return;
    if (zoomed_ && view_mode_ == ViewMode::Photo) {
        /* 1.8x zoom: expand image to 648x648 inside pannable 360x360 viewport */
        lv_image_set_pivot(media_img_, 0, 0);
        lv_image_set_inner_align(media_img_, LV_IMAGE_ALIGN_TOP_LEFT);
        lv_image_set_scale(media_img_, 460);
        lv_obj_set_size(media_img_, 648, 648);
        lv_obj_set_pos(media_img_, 0, 0);
        lv_obj_add_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_scroll_dir(zoom_scroll_, LV_DIR_ALL);
        lv_obj_scroll_to(zoom_scroll_, 144, 144, LV_ANIM_OFF);
        if (action_btn_) {
            lv_obj_set_style_bg_color(action_btn_, watch_ui::lv_col(watch_ui::theme().accent), 0);
            lv_obj_set_style_bg_opa(action_btn_, LV_OPA_COVER, 0);
        }
        if (action_lbl_) {
            lv_obj_set_style_text_font(action_lbl_, &font_ui_14, 0);
            lv_label_set_text(action_lbl_, "1×");
        }
    } else {
        lv_image_set_scale(media_img_, 256);
        lv_image_set_inner_align(media_img_, LV_IMAGE_ALIGN_CENTER);
        lv_obj_set_size(media_img_, kPhotoW, kPhotoH);
        lv_obj_set_pos(media_img_, 0, 0);
        lv_obj_scroll_to(zoom_scroll_, 0, 0, LV_ANIM_OFF);
        lv_obj_remove_flag(zoom_scroll_, LV_OBJ_FLAG_SCROLLABLE);
        if (action_btn_) {
            lv_obj_set_style_bg_color(action_btn_, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(action_btn_, 175, 0);
        }
        if (action_lbl_ && view_mode_ == ViewMode::Photo) {
            lv_obj_set_style_text_font(action_lbl_, &font_icons, 0);
            lv_label_set_text(action_lbl_, WI_SEARCH);
        }
    }
    set_hud_visible(hud_visible_);
}

void ScreenAlbum::set_hud_visible(bool visible)
{
    hud_visible_ = visible;
    const bool multi = filtered_indices_.size() > 1;
    auto apply = [](lv_obj_t *o, bool show) {
        if (!o) return;
        if (show) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    apply(counter_pill_, visible);
    apply(back_btn_, visible);
    apply(action_btn_, visible);
    apply(del_btn_, visible);
    apply(prev_btn_, visible && multi && !zoomed_);
    apply(next_btn_, visible && multi && !zoomed_);
    apply(vid_hud_, visible && view_mode_ == ViewMode::Video);
}

void ScreenAlbum::show_photo_item(const MediaItem &item)
{
    if (vid_hud_) lv_obj_add_flag(vid_hud_, LV_OBJ_FLAG_HIDDEN);
    if (action_lbl_) {
        lv_obj_set_style_text_font(action_lbl_, &font_icons, 0);
        lv_label_set_text(action_lbl_, WI_SEARCH);
    }
    if (media_img_) lv_obj_add_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
    if (viewer_status_lbl_) {
        lv_label_set_text(viewer_status_lbl_, "正在读取照片...");
        lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
    }

    const auto gen = decode_request_;
    const uint32_t req = ++*gen;
    Display::get_instance().send_camera_task([this, path = item.path, gen, req]() {
        if (gen->load() != req) return;
        auto *pixels = static_cast<uint16_t *>(heap_caps_aligned_alloc(
            16, static_cast<size_t>(kPhotoW) * kPhotoH * sizeof(uint16_t), MALLOC_CAP_SPIRAM));
        std::shared_ptr<uint16_t> decoded(pixels, heap_caps_free);
        int w = 0, h = 0;
        const bool ready = pixels && hw_jpeg::decode_file_to_rgb565(
            path.c_str(), 2 * 1024 * 1024, pixels, kPhotoW, kPhotoH, &w, &h);
        Display::get_instance().send_display_task([this, gen, req, decoded, ready, w, h]() {
            if (gen->load() != req || view_mode_ != ViewMode::Photo) return;
            if (!ready) {
                if (viewer_status_lbl_) {
                    lv_label_set_text(viewer_status_lbl_, "无法读取照片");
                    lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
                }
                return;
            }
            lv_image_set_src(media_img_, nullptr);
            lv_image_cache_drop(&photo_dsc_);
            photo_pixels_ = decoded;
            photo_dsc_ = {};
            photo_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
            photo_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
            photo_dsc_.header.w = w;
            photo_dsc_.header.h = h;
            photo_dsc_.header.stride = w * 2;
            photo_dsc_.data_size = static_cast<uint32_t>(w) * h * 2;
            photo_dsc_.data = reinterpret_cast<const uint8_t *>(decoded.get());
            lv_obj_set_size(media_img_, w, h);
            lv_obj_center(media_img_);
            lv_image_set_src(media_img_, &photo_dsc_);
            lv_obj_remove_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
            if (viewer_status_lbl_) lv_obj_add_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
        });
    });
}

void ScreenAlbum::stop_video_playback()
{
    if (video_timer_) {
        lv_timer_delete(video_timer_);
        video_timer_ = nullptr;
    }
    if (mjpg_stream_) {
        mjpg_stream_->canceled.store(true, std::memory_order_release);
        mjpg_stream_.reset();
    }
    lv_image_cache_drop(&video_dsc_);
    video_paused_ = false;
}

void ScreenAlbum::show_video_item(const MediaItem &item)
{
    video_paused_ = false;
    if (action_lbl_) {
        lv_obj_set_style_text_font(action_lbl_, &font_icons, 0);
        lv_label_set_text(action_lbl_, WI_PAUSE);
    }
    if (action_btn_) {
        lv_obj_set_style_bg_color(action_btn_, watch_ui::lv_col(watch_ui::theme().accent), 0);
        lv_obj_set_style_bg_opa(action_btn_, LV_OPA_COVER, 0);
    }
    if (vid_bar_) lv_bar_set_value(vid_bar_, 0, LV_ANIM_OFF);
    if (vid_time_lbl_) lv_label_set_text(vid_time_lbl_, "正在加载录像...");
    if (media_img_) lv_obj_add_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
    if (viewer_status_lbl_) {
        lv_label_set_text(viewer_status_lbl_, "正在加载录像...");
        lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
    }

    mjpg_stream_ = std::make_shared<media_decoder::MjpgStream>(item.path);
    video_timer_ = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<ScreenAlbum *>(lv_timer_get_user_data(t));
        if (self) self->step_video_frame();
    }, 95, this);
    step_video_frame();
}

void ScreenAlbum::step_video_frame()
{
    if (watch_intercom::foreground_call()) return;
    if (!mjpg_stream_ || video_paused_ || view_mode_ != ViewMode::Video) return;
    if (mjpg_stream_->pending.exchange(true, std::memory_order_acq_rel)) return;

    auto stream = mjpg_stream_;
    Display::get_instance().send_camera_task([this, stream]() {
        if (stream->canceled.load(std::memory_order_acquire)) {
            stream->pending.store(false, std::memory_order_release);
            return;
        }
        if (!stream->file && !stream->open()) {
            stream->pending.store(false, std::memory_order_release);
            Display::get_instance().send_display_task([this, stream]() {
                if (mjpg_stream_ != stream) return;
                if (viewer_status_lbl_) {
                    lv_label_set_text(viewer_status_lbl_, "无法播放录像");
                    lv_obj_remove_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
                }
            });
            return;
        }
        const size_t jlen = stream->read_frame(true);
        const unsigned slot = 1U - stream->display_index;
        int w = 0, h = 0;
        const bool ok = (jlen > 0) && hw_jpeg::decode_to_rgb565(
            stream->jpeg, jlen, stream->frames[slot], kPhotoW, kPhotoH, &w, &h);
        const int pct = (stream->file_size > 0)
                            ? static_cast<int>(std::min<size_t>(100, (stream->current_offset * 100ULL) / stream->file_size))
                            : 0;
        const uint32_t fidx = stream->frame_index;

        Display::get_instance().send_display_task([this, stream, slot, ok, w, h, pct, fidx]() {
            stream->pending.store(false, std::memory_order_release);
            if (stream->canceled.load(std::memory_order_acquire) || mjpg_stream_ != stream) return;
            if (!ok) return;
            stream->display_index = slot;
            lv_image_cache_drop(&video_dsc_);
            video_dsc_ = {};
            video_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
            video_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
            video_dsc_.header.w = w;
            video_dsc_.header.h = h;
            video_dsc_.header.stride = w * 2;
            video_dsc_.data_size = static_cast<uint32_t>(w) * h * 2;
            video_dsc_.data = reinterpret_cast<const uint8_t *>(stream->frames[slot]);
            lv_obj_set_size(media_img_, w, h);
            lv_obj_center(media_img_);
            lv_image_set_src(media_img_, &video_dsc_);
            lv_obj_remove_flag(media_img_, LV_OBJ_FLAG_HIDDEN);
            if (viewer_status_lbl_) lv_obj_add_flag(viewer_status_lbl_, LV_OBJ_FLAG_HIDDEN);
            if (vid_bar_) lv_bar_set_value(vid_bar_, pct, LV_ANIM_OFF);
            if (vid_time_lbl_) {
                char buf[24];
                const uint32_t sec = fidx / 10U;
                std::snprintf(buf, sizeof(buf), "第 %lu 帧 · %02lu:%02lu",
                              static_cast<unsigned long>(fidx),
                              static_cast<unsigned long>(sec / 60U),
                              static_cast<unsigned long>(sec % 60U));
                lv_label_set_text(vid_time_lbl_, buf);
            }
        });
    });
}

void ScreenAlbum::on_storage_changed()
{
    if (!is_active_.load()) return;
    close_delete_modal();
    show_grid_view(false);
    scan_media();
}

bool ScreenAlbum::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%'", get_name(), from_state, action);

    is_active_.store(true, std::memory_order_release);
    apply_theme_styles();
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
    stop_video_playback();
    close_delete_modal();
    release_thumbnails();
    if (media_img_) lv_image_set_src(media_img_, nullptr);
    lv_image_cache_drop(&photo_dsc_);
    photo_pixels_.reset();
    all_items_.clear();
    filtered_indices_.clear();

    if (to_state != BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Camera) &&
            !Display::get_instance().send_camera_task(camera_capture::stop)) {
        camera_capture::stop();
    }
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}
