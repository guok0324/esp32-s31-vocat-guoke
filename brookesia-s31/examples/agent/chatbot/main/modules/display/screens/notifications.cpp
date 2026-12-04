/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "notifications.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <string_view>

#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/apps_extra.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/media/music_session.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/cloud/cloud_client.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

uint32_t fnv_mix(uint32_t h, uint32_t v)
{
    return (h ^ v) * 16777619u;
}

void fmt_mmss(char *out, size_t n, uint32_t ms)
{
    const uint32_t s = ms / 1000U;
    std::snprintf(out, n, "%02lu:%02lu",
                  static_cast<unsigned long>(s / 60U),
                  static_cast<unsigned long>(s % 60U));
}

void fmt_rel_age(char *out, size_t n, int64_t created_us)
{
    const int64_t now_us = esp_timer_get_time();
    const int64_t diff_s = (created_us > 0 && now_us > created_us) ? ((now_us - created_us) / 1000000LL) : 0LL;
    if (diff_s < 60) {
        std::snprintf(out, n, "刚刚");
    } else if (diff_s < 3600) {
        std::snprintf(out, n, "%lld分钟前", static_cast<long long>(diff_s / 60));
    } else {
        std::snprintf(out, n, "%lld小时前", static_cast<long long>(diff_s / 3600));
    }
}

} // namespace

void ScreenNotifications::on_incoming_cloud_alert()
{
    last_dynamic_hash_ = 0;
    if (is_active_.load(std::memory_order_acquire)) {
        refresh_content();
        if (list_ && !notice_swiping_ && !notice_dismissing_) {
            lv_obj_scroll_to_y(list_, 0, LV_ANIM_OFF);
        }
    }
}

ScreenNotifications::ScreenNotifications()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
        last_dynamic_hash_ = 0;
        if (is_active_.load(std::memory_order_acquire)) {
            refresh_content();
        }
    });
}

ScreenNotifications::~ScreenNotifications()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    destroy_ui();
}

bool ScreenNotifications::owns_slider(int x, int y) const
{
    if (seek_dragging_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!music_seek_ || !music_card_ || !lv_obj_has_flag(music_seek_, LV_OBJ_FLAG_CLICKABLE) ||
        lv_obj_has_flag(music_card_, LV_OBJ_FLAG_HIDDEN) ||
        lv_obj_has_flag(music_seek_, LV_OBJ_FLAG_HIDDEN)) {
        return false;
    }
    lv_area_t a{};
    lv_obj_get_coords(music_seek_, &a);
    return x >= a.x1 - 16 && x <= a.x2 + 16 && y >= a.y1 - 18 && y <= a.y2 + 18;
}

lv_obj_t *ScreenNotifications::swipe_target_at(int x, int y) const
{
    if (!list_ || announcement_detail_ || notice_dismissing_ || owns_slider(x, y)) return nullptr;
    const lv_point_t point{x, y};
    lv_area_t area{};
    lv_obj_get_coords(list_, &area);
    if (lv_obj_has_flag(list_, LV_OBJ_FLAG_HIDDEN) || x < area.x1 || x > area.x2 || y < area.y1 || y > area.y2) {
        return nullptr;
    }
    if (music_header_ && !lv_obj_has_flag(music_card_, LV_OBJ_FLAG_HIDDEN) &&
        lv_obj_hit_test(music_header_, &point)) return music_card_;
    for (uint32_t i = 0; dynamic_box_ && i < lv_obj_get_child_count(dynamic_box_); ++i) {
        auto *row = lv_obj_get_child(dynamic_box_, i);
        if (lv_obj_has_flag(row, LV_OBJ_FLAG_SCROLLABLE) && lv_obj_get_user_data(row) &&
            lv_obj_get_scroll_x(row) == 0 && lv_obj_hit_test(row, &point)) return row;
    }
    return nullptr;
}

bool ScreenNotifications::owns_notice_swipe(int x, int y) const
{
    return swipe_target_at(x, y) != nullptr;
}

bool ScreenNotifications::dismiss_notice_at(int x, int y)
{
    auto *row = swipe_target_at(x, y);
    if (!row) return false;
    dismiss_swipe_notice(row);
    return true;
}

void ScreenNotifications::show_frozen_emote(bool show)
{
    if (!bg_emote_img_) return;
    if (!show) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(bg_emote_img_, 0, 0);
        return;
    }
    const uint8_t *data = nullptr;
    uint32_t w = 0, h = 0;
    if (!brookesia_emote_get_frozen_frame(&data, &w, &h) || !data || !w || !h) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    bg_emote_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    bg_emote_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    bg_emote_dsc_.header.w = w;
    bg_emote_dsc_.header.h = h;
    bg_emote_dsc_.header.stride = w * 2;
    bg_emote_dsc_.data_size = w * h * 2;
    bg_emote_dsc_.data = data;
    lv_image_set_src(bg_emote_img_, &bg_emote_dsc_);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(bg_emote_img_);
}

void ScreenNotifications::set_drag_offset(int offset)
{
    if (!panel_) return;
    const int clamped = std::clamp(offset, -round_ui::kScreenSize, 0);
    if (clamped != 0 && bg_emote_img_ && lv_obj_has_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN)) {
        show_frozen_emote(true);
    }
    watch_ui::apply_round_dial_drag(panel_, bg_emote_img_, watch_ui::DragAxis::Vertical, clamped);
}

void ScreenNotifications::settle_drag(bool commit, bool dismissing)
{
    auto &display = Display::get_instance();
    if (!panel_ || !is_active_.load(std::memory_order_acquire)) {
        display.follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int from = lv_obj_get_style_y(panel_, LV_PART_MAIN);
    const bool go_emote = dismissing ? commit : !commit;
    const int to = go_emote ? -round_ui::kScreenSize : 0;
    const int distance = std::abs(to - from);
    const uint32_t duration = std::clamp(85 + distance / 4, 85, 175);
    if (go_emote) {
        show_frozen_emote(true);
    }

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, panel_);
    lv_anim_set_user_data(&anim, this);
    lv_anim_set_values(&anim, from, to);
    lv_anim_set_time(&anim, duration);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&anim, [](void *var, int32_t value) {
        auto *p = static_cast<lv_obj_t *>(var);
        auto *r = lv_obj_get_parent(p);
        lv_obj_t *bg = (r && lv_obj_get_child_count(r) > 0) ? lv_obj_get_child(r, 0) : nullptr;
        watch_ui::apply_round_dial_drag(p, bg, watch_ui::DragAxis::Vertical, value);
    });
    const auto complete = [](lv_anim_t *a) {
        auto *self = static_cast<ScreenNotifications *>(lv_anim_get_user_data(a));
        auto &display = Display::get_instance();
        const bool exiting = lv_obj_get_style_y(self->panel_, LV_PART_MAIN) <= -round_ui::kScreenSize;
        watch_ui::reset_round_dial_drag(self->panel_, self->bg_emote_img_);
        if (exiting) {
            if (display.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
            lv_obj_set_y(self->panel_, 0);
        }
        self->show_frozen_emote(false);
        display.follow_settling_ = false;
        self->refresh_content();
    };
    lv_anim_set_completed_cb(&anim, complete);
    if (lv_anim_start(&anim) == nullptr) {
        lv_obj_set_y(panel_, to);
        complete(&anim);
    }
}

bool ScreenNotifications::is_at_bottom() const
{
    if (!list_ || lv_obj_has_flag(list_, LV_OBJ_FLAG_HIDDEN)) return true;
    return lv_obj_get_scroll_bottom(list_) <= 8;
}

void ScreenNotifications::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, 360, 360);
    lv_obj_set_style_bg_color(root_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    bg_emote_img_ = lv_image_create(root_);
    lv_obj_set_pos(bg_emote_img_, 0, 0);
    lv_obj_set_size(bg_emote_img_, 360, 360);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, 360, 360);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);


    top_pill_ = watch_ui::create_top_pill(panel_, "通知中心", 28, 146, &top_pill_lbl_, false);
    if (top_pill_) {
        lv_obj_set_height(top_pill_, 26);
    }

    /* ---------------- Empty State (Clean Solid Circular Disc, ZERO hollow outline!) ---------------- */
    empty_wrap_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(empty_wrap_);
    lv_obj_set_size(empty_wrap_, 210, 128);
    lv_obj_center(empty_wrap_);
    lv_obj_remove_flag(empty_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    empty_box_ = lv_obj_create(empty_wrap_);
    lv_obj_remove_style_all(empty_box_);
    lv_obj_set_size(empty_box_, 56, 56);
    lv_obj_set_style_radius(empty_box_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(empty_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(empty_box_, 0, 0);
    lv_obj_align(empty_box_, LV_ALIGN_TOP_MID, 0, 8);

    empty_dot_ = lv_label_create(empty_box_);
    lv_obj_set_style_text_font(empty_dot_, &font_icons, 0);
    lv_label_set_text(empty_dot_, WI_CHAT);
    lv_obj_center(empty_dot_);

    empty_txt_ = lv_label_create(empty_wrap_);
    lv_obj_set_style_text_font(empty_txt_, &font_ui_20, 0);
    lv_label_set_text(empty_txt_, "暂无新通知");
    lv_obj_align(empty_txt_, LV_ALIGN_TOP_MID, 0, 74);

    lv_obj_t *empty_sub = lv_label_create(empty_wrap_);
    lv_obj_set_style_text_font(empty_sub, &font_ui_14, 0);
    lv_obj_set_style_text_color(empty_sub, watch_ui::lv_col(watch_ui::theme().text_sub), 0);
    lv_label_set_text(empty_sub, "提醒与媒体播控显示在此");
    lv_obj_align(empty_sub, LV_ALIGN_TOP_MID, 0, 102);

    /* ---------------- Scrollable Feed (W=228 inside the circular display!) ---------------- */
    list_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_);
    lv_obj_set_size(list_, 228, 242);
    lv_obj_align(list_, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_flex_flow(list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_, 10, 0);
    lv_obj_set_style_pad_top(list_, 4, 0);
    lv_obj_set_style_pad_bottom(list_, 34, 0);
    lv_obj_add_flag(list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* Dynamic container FIRST so pushed cloud alerts appear immediately front-and-center on auto-popup */
    dynamic_box_ = lv_obj_create(list_);
    lv_obj_remove_style_all(dynamic_box_);
    lv_obj_set_size(dynamic_box_, 224, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(dynamic_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(dynamic_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(dynamic_box_, 10, 0);
    lv_obj_remove_flag(dynamic_box_, LV_OBJ_FLAG_SCROLLABLE);

    /* ================= Solid Elevated Now-Playing Media Card (W=224, H=152) ================= */
    music_card_ = lv_obj_create(list_);
    lv_obj_remove_style_all(music_card_);
    lv_obj_set_size(music_card_, 224, 152);
    lv_obj_remove_flag(music_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(music_card_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Top clickable header opens full Music app */
    lv_obj_t *m_hdr = music_header_ = lv_obj_create(music_card_);
    lv_obj_remove_style_all(m_hdr);
    lv_obj_set_size(m_hdr, 224, 56);
    lv_obj_set_pos(m_hdr, 0, 0);
    lv_obj_add_flag(m_hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(m_hdr, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(m_hdr, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMusic));
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    /* Solid circular disc hosting live 3-bar KineticEq */
    music_disc_ = lv_obj_create(m_hdr);
    lv_obj_remove_style_all(music_disc_);
    lv_obj_set_size(music_disc_, 38, 38);
    lv_obj_set_style_radius(music_disc_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(music_disc_, LV_OPA_COVER, 0);
    lv_obj_set_pos(music_disc_, 12, 10);
    lv_obj_remove_flag(music_disc_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(music_disc_, LV_OBJ_FLAG_SCROLLABLE);
    music_eq_.create(music_disc_, 3, 4, 3, 18);
    if (music_eq_.wrap) lv_obj_center(music_eq_.wrap);

    music_title_ = lv_label_create(m_hdr);
    lv_obj_set_style_text_font(music_title_, &font_ui_14, 0);
    lv_obj_set_width(music_title_, 154);
    lv_label_set_long_mode(music_title_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(music_title_, "音乐");
    lv_obj_set_pos(music_title_, 58, 11);

    music_sub_ = lv_label_create(m_hdr);
    lv_obj_set_style_text_font(music_sub_, &font_ui_14, 0);
    lv_obj_set_width(music_sub_, 154);
    lv_label_set_long_mode(music_sub_, LV_LABEL_LONG_DOT);
    lv_label_set_text(music_sub_, "");
    lv_obj_set_pos(music_sub_, 58, 31);

    /* Interactive Seekable Progress Bar */
    music_seek_ = lv_slider_create(music_card_);
    lv_obj_set_size(music_seek_, 196, 7);
    lv_obj_set_pos(music_seek_, 14, 64);
    lv_slider_set_range(music_seek_, 0, 1000);
    lv_slider_set_value(music_seek_, 0, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(music_seek_, 14);
    lv_obj_remove_flag(music_seek_, LV_OBJ_FLAG_SCROLL_CHAIN);

    auto seek_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
        if (!self || !self->music_seek_) return;
        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            const auto track = media::MusicSession::get_instance().snapshot(false);
            if (track.source == media::MusicSource::Bluetooth || track.source == media::MusicSource::None) return;
            self->drag_url_ = track.play_url.empty() ? track.url : track.play_url;
            self->seek_dragging_.store(!self->drag_url_.empty(), std::memory_order_release);
            return;
        }
        if (!self->seek_dragging_.load()) return;
        const int32_t permille = lv_slider_get_value(self->music_seek_);
        const uint32_t dur = self->music_duration_ms_;
        const uint32_t target_ms = dur > 0 ? static_cast<uint32_t>((static_cast<uint64_t>(dur) * permille) / 1000ULL) : 0U;
        if (self->music_cur_lbl_ && dur > 0) {
            char tbuf[16];
            fmt_mmss(tbuf, sizeof(tbuf), target_ms);
            lv_label_set_text(self->music_cur_lbl_, tbuf);
        }
        if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            self->seek_dragging_.store(false, std::memory_order_release);
            const auto track = media::MusicSession::get_instance().snapshot(false);
            const auto &url = track.play_url.empty() ? track.url : track.play_url;
            if (code == LV_EVENT_RELEASED && dur > 0 && track.source != media::MusicSource::Bluetooth &&
                track.source != media::MusicSource::None && url == self->drag_url_ && !watch_intercom::busy()) {
                GeneralServices::get_instance().seek_playback(target_ms, dur, [self](bool) {
                    if (self && self->is_active_.load(std::memory_order_acquire)) {
                        self->refresh_content();
                    }
                });
            }
        }
    };
    lv_obj_add_event_cb(music_seek_, seek_cb, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(music_seek_, seek_cb, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(music_seek_, seek_cb, LV_EVENT_RELEASED, this);
    lv_obj_add_event_cb(music_seek_, seek_cb, LV_EVENT_PRESS_LOST, this);

    music_cur_lbl_ = lv_label_create(music_card_);
    lv_obj_set_style_text_font(music_cur_lbl_, &font_ui_14, 0);
    lv_label_set_text(music_cur_lbl_, "00:00");
    lv_obj_set_pos(music_cur_lbl_, 14, 76);

    music_dur_lbl_ = lv_label_create(music_card_);
    lv_obj_set_style_text_font(music_dur_lbl_, &font_ui_14, 0);
    lv_label_set_text(music_dur_lbl_, "--:--");
    lv_obj_align(music_dur_lbl_, LV_ALIGN_TOP_RIGHT, -14, 76);

    /* Solid circular transport controls (42 / 48 / 42) */
    auto make_media_btn = [&](int x, int d, const char *sym, const char *cmd, lv_obj_t **lbl_out = nullptr) {
        lv_obj_t *b = lv_obj_create(music_card_);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, d, d);
        lv_obj_set_pos(b, x, 96 + (48 - d) / 2);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(b, const_cast<char *>(cmd));
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const char *c = static_cast<const char *>(lv_obj_get_user_data(btn));
            if (!c) return;
            if (self->music_command_pending_) return;
            self->music_command_pending_ = true;
            ++self->music_status_request_;
            self->music_status_deadline_us_ = 0;
            if (!Display::get_instance().post_backend_task([self, act = std::string(c)] {
                    media::MusicSession::get_instance().control(act);
                    if (!Display::get_instance().send_display_task([self] {
                            self->music_command_pending_.store(false);
                            if (self->is_active_.load(std::memory_order_acquire)) self->refresh_content();
                        })) {
                        self->music_command_pending_.store(false);
                    }
                })) {
                self->music_command_pending_ = false;
            }
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_icons, 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
        if (lbl_out) *lbl_out = l;
        return b;
    };

    music_prev_btn_ = make_media_btn(26, 42, WI_PREV, "previous");
    music_play_btn_ = make_media_btn(88, 48, WI_PAUSE, "toggle", &music_play_lbl_);
    music_next_btn_ = make_media_btn(156, 42, WI_NEXT, "next");
    lv_obj_add_flag(music_card_, LV_OBJ_FLAG_HIDDEN);

    bottom_grab_ = watch_ui::create_grab_bar(panel_, 330);
    apply_theme_styles();
}

void ScreenNotifications::apply_theme_styles()
{
    if (!panel_) return;
    for (const auto &item : age_labels_) {
        char age[32];
        fmt_rel_age(age, sizeof(age), item.created_us);
        const auto text = item.prefix + age;
        if (text != lv_label_get_text(item.label)) lv_label_set_text(item.label, text.c_str());
    }
    const auto &t = watch_ui::theme();

    watch_ui::apply_screen_bg(panel_);
    music_eq_.restyle();
    watch_ui::restyle_top_pill(top_pill_, top_pill_lbl_, false);
    watch_ui::restyle_grab_bar(bottom_grab_);

    if (empty_box_) {
        lv_obj_set_style_bg_color(empty_box_, watch_ui::lv_col(t.surface_hi), 0);
    }
    if (empty_dot_) {
        lv_obj_set_style_text_color(empty_dot_, watch_ui::lv_col(t.accent), 0);
    }
    if (empty_txt_) {
        lv_obj_set_style_text_color(empty_txt_, watch_ui::lv_col(t.text), 0);
    }

    if (music_card_) {
        watch_ui::apply_theme_card(music_card_, true, 20);
    }
    if (music_disc_) {
        lv_obj_set_style_bg_color(music_disc_, watch_ui::lv_col(t.surface), 0);
    }
    if (music_title_) lv_obj_set_style_text_color(music_title_, watch_ui::lv_col(t.text), 0);
    if (music_sub_) lv_obj_set_style_text_color(music_sub_, watch_ui::lv_col(t.accent), 0);
    if (music_cur_lbl_) lv_obj_set_style_text_color(music_cur_lbl_, watch_ui::lv_col(t.text_sub), 0);
    if (music_dur_lbl_) lv_obj_set_style_text_color(music_dur_lbl_, watch_ui::lv_col(t.text_sub), 0);

    watch_ui::style_seek_slider(music_seek_, t.accent);
    watch_ui::apply_circle_button(music_prev_btn_, t.surface, t.surface_press);
    watch_ui::apply_circle_button(music_next_btn_, t.surface, t.surface_press);
    watch_ui::apply_circle_button(music_play_btn_, t.accent, t.surface_press);
    if (music_prev_btn_) lv_obj_set_style_text_color(lv_obj_get_child(music_prev_btn_, 0), watch_ui::lv_col(t.text), 0);
    if (music_next_btn_) lv_obj_set_style_text_color(lv_obj_get_child(music_next_btn_, 0), watch_ui::lv_col(t.text), 0);
    if (music_play_lbl_) lv_obj_set_style_text_color(music_play_lbl_, watch_ui::lv_col(t.accent_fg), 0);
}

void ScreenNotifications::destroy_ui()
{
    age_labels_.clear();
    announcement_titles_.clear();
    announcement_detail_ = nullptr;
    music_eq_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    bg_emote_img_ = panel_ = top_pill_ = top_pill_lbl_ = bottom_grab_ = nullptr;
    empty_wrap_ = empty_box_ = empty_dot_ = empty_txt_ = list_ = nullptr;
    music_card_ = music_header_ = music_disc_ = music_disc_ico_ = music_title_ = music_sub_ = nullptr;
    music_seek_ = music_cur_lbl_ = music_dur_lbl_ = nullptr;
    music_prev_btn_ = music_play_btn_ = music_next_btn_ = music_play_lbl_ = dynamic_box_ = countdown_label_ = nullptr;
}

void ScreenNotifications::close_announcement()
{
    if (announcement_detail_) {
        lv_obj_delete(announcement_detail_);
        announcement_detail_ = nullptr;
    }
}

void ScreenNotifications::show_announcement(uint32_t id)
{
    if (announcement_detail_) return;
    const auto notices = watch_alarm::AlarmManager::get_instance().list_notifications();
    const auto it = std::find_if(notices.begin(), notices.end(), [id](const auto &n) { return n.id == id; });
    if (it == notices.end()) return;

    const auto &t = watch_ui::theme();
    announcement_detail_ = lv_obj_create(root_);
    auto *detail = announcement_detail_;
    lv_obj_remove_style_all(detail);
    lv_obj_set_size(detail, 360, 360);
    watch_ui::apply_screen_bg(detail);
    lv_obj_add_flag(detail, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(detail, LV_OBJ_FLAG_SCROLLABLE);

    auto *back = watch_ui::create_solid_pill(detail, "返回公告", t.surface_hi, t.text, 120, 38);
    lv_obj_align(back, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_add_event_cb(back, [](lv_event_t *e) {
        static_cast<ScreenNotifications *>(lv_event_get_user_data(e))->close_announcement();
    }, LV_EVENT_SHORT_CLICKED, this);

    auto *scroll = lv_obj_create(detail);
    lv_obj_remove_style_all(scroll);
    lv_obj_set_size(scroll, 226, 212);
    lv_obj_align(scroll, LV_ALIGN_TOP_MID, 0, 90);
    lv_obj_set_flex_flow(scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(scroll, 12, 0);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_flag(scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(scroll, [](lv_event_t *e) {
        auto *indev = lv_indev_active();
        if (indev && lv_indev_get_gesture_dir(indev) == LV_DIR_RIGHT) {
            static_cast<ScreenNotifications *>(lv_event_get_user_data(e))->close_announcement();
        }
    }, LV_EVENT_GESTURE, this);

    auto *title = lv_label_create(scroll);
    lv_obj_set_width(title, 218);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, watch_ui::lv_col(t.accent), 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_label_set_text(title, watch_ui::sanitize_text(it->title.substr(std::string_view("公告：").size()), &font_ui_20).c_str());

    auto *body = lv_label_create(scroll);
    lv_obj_set_width(body, 218);
    lv_obj_set_style_text_font(body, &font_ui_20, 0);
    lv_obj_set_style_text_color(body, watch_ui::lv_col(t.text), 0);
    lv_obj_set_style_text_line_space(body, 5, 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_label_set_text(body, watch_ui::sanitize_text(it->body, &font_ui_20).c_str());
    refresh_announcement_titles();
}

void ScreenNotifications::refresh_announcement_titles()
{
    if (!list_ || announcement_titles_.empty()) return;
    const bool stationary = !announcement_detail_ && !notice_swiping_ && !lv_obj_is_scrolling(list_);
    lv_area_t view;
    lv_obj_get_content_coords(list_, &view);
    for (auto *title : announcement_titles_) {
        lv_area_t area;
        lv_obj_get_coords(title, &area);
        const bool visible = stationary && area.y1 >= view.y1 && area.y2 <= view.y2;
        const auto mode = visible ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_CLIP;
        if (lv_label_get_long_mode(title) != mode) lv_label_set_long_mode(title, mode);
    }
}

void ScreenNotifications::update_music_progress_ui(uint32_t elapsed_ms, uint32_t duration_ms)
{
    if (seek_dragging_.load(std::memory_order_acquire)) return;
    if (duration_ms > 0) {
        music_duration_ms_ = duration_ms;
    }
    const uint32_t dur = music_duration_ms_;
    char buf[16];
    fmt_mmss(buf, sizeof(buf), elapsed_ms);
    if (music_cur_lbl_ && std::strcmp(lv_label_get_text(music_cur_lbl_), buf) != 0) {
        lv_label_set_text(music_cur_lbl_, buf);
    }
    if (music_dur_lbl_) {
        if (dur > 0) {
            fmt_mmss(buf, sizeof(buf), dur);
        } else {
            std::snprintf(buf, sizeof(buf), "--:--");
        }
        if (std::strcmp(lv_label_get_text(music_dur_lbl_), buf) != 0) {
            lv_label_set_text(music_dur_lbl_, buf);
        }
    }
    if (music_seek_) {
        int32_t permille = 0;
        if (dur > 0) {
            permille = static_cast<int32_t>(std::min<uint64_t>(1000ULL, (static_cast<uint64_t>(elapsed_ms) * 1000ULL) / dur));
        }
        if (lv_slider_get_value(music_seek_) != permille) {
            lv_slider_set_value(music_seek_, permille, LV_ANIM_OFF);
        }
    }
}

lv_obj_t *ScreenNotifications::create_swipe_notice(uint32_t id)
{
    constexpr int kCardWidth = 224;
    constexpr int kActionWidth = 64;
    auto *row = lv_obj_create(dynamic_box_);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, kCardWidth, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_scroll_dir(row, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
    lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN_VER);
    lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<uintptr_t>(id)));
    lv_obj_add_event_cb(row, [](lv_event_t *e) {
        if (lv_event_get_target(e) != lv_event_get_current_target(e)) return;
        auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
        auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        self->notice_swiping_ = target;
    }, LV_EVENT_SCROLL_BEGIN, this);
    lv_obj_add_event_cb(row, [](lv_event_t *e) {
        if (lv_event_get_target(e) != lv_event_get_current_target(e)) return;
        auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
        auto *target = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        if (self->notice_swiping_ != target) return;
        self->notice_swiping_ = nullptr;
        const auto x = lv_obj_get_scroll_x(target);
        const int snap = x >= kActionWidth / 2 ? kActionWidth : 0;
        if (x != snap) lv_obj_scroll_to_x(target, snap, LV_ANIM_ON);
    }, LV_EVENT_SCROLL_END, this);

    auto *card = lv_obj_create(row);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
    const auto &t = watch_ui::theme();
    auto *remove = watch_ui::create_solid_pill(row, "删除", t.danger, 0xFFFFFF, kActionWidth, 42);
    lv_obj_add_flag(remove, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(remove, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(remove, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
        auto *button = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        self->dismiss_swipe_notice(lv_obj_get_parent(button));
    }, LV_EVENT_SHORT_CLICKED, this);
    return card;
}

void ScreenNotifications::dismiss_swipe_notice(lv_obj_t *row)
{
    if (!row || notice_dismissing_) return;
    if (row == music_card_) {
        const auto music = media::MusicSession::get_instance().snapshot(false);
        dismissed_music_key_ = music.track_id + "\n" + music.url + "\n" + music.title;
    } else {
        const auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row)));
        watch_alarm::AlarmManager::get_instance().dismiss_notification(id);
    }
    notice_dismissing_ = row;
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, row);
    lv_anim_set_user_data(&anim, this);
    lv_anim_set_values(&anim, 0, 100);
    lv_anim_set_duration(&anim, 180);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_custom_exec_cb(&anim, [](lv_anim_t *a, int32_t progress) {
        auto *obj = static_cast<lv_obj_t *>(a->var);
        lv_obj_set_style_translate_x(obj, progress * 2, 0);
        lv_obj_set_style_opa(obj, (100 - progress) * LV_OPA_COVER / 100, 0);
    });
    // The music card is reused when a different track starts.
    const auto finish = [](lv_anim_t *done) {
        auto *self = static_cast<ScreenNotifications *>(lv_anim_get_user_data(done));
        if (done->var == self->music_card_) {
            lv_obj_add_flag(self->music_card_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_translate_x(self->music_card_, 0, 0);
            lv_obj_set_style_opa(self->music_card_, LV_OPA_COVER, 0);
        }
        self->notice_dismissing_ = nullptr;
        self->notice_swiping_ = nullptr;
        self->last_dynamic_hash_ = 0;
        self->refresh_content();
    };
    lv_anim_set_completed_cb(&anim, finish);
    if (!lv_anim_start(&anim)) finish(&anim);
}

void ScreenNotifications::refresh_content()
{
    if (!panel_) return;
    if (announcement_detail_) return;
    const auto &t = watch_ui::theme();

    /* 1. Music Live Control Card (persists 10 minutes after pause!) */
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    const auto music_key = msnap.track_id + "\n" + msnap.url + "\n" + msnap.title;
    if (!msnap.visible_in_notifications || dismissed_music_key_ != music_key) dismissed_music_key_.clear();
    const bool show_music = (notice_dismissing_ && notice_dismissing_ == music_card_) || (dismissed_music_key_.empty() &&
        (msnap.visible_in_notifications ||
        (music_command_pending_ && music_card_ && !lv_obj_has_flag(music_card_, LV_OBJ_FLAG_HIDDEN))));
    if (music_card_) {
        if (show_music) {
            lv_obj_remove_flag(music_card_, LV_OBJ_FLAG_HIDDEN);
            const std::string title = watch_ui::sanitize_text(msnap.title.empty() ? "正在播放" : msnap.title, &font_ui_20);
            if (music_title_ && std::strcmp(lv_label_get_text(music_title_), title.c_str()) != 0) {
                lv_label_set_text(music_title_, title.c_str());
            }
            const bool is_playing = (msnap.state == media::PlayStatus::Playing || msnap.state == media::PlayStatus::Buffering);
            std::string sub = watch_ui::sanitize_text(msnap.artist, &font_ui_14);
            if (sub.empty()) {
                sub = (msnap.source == media::MusicSource::Bluetooth) ? "蓝牙音频"
                    : ((msnap.source == media::MusicSource::Online) ? "在线音乐" : "本地音乐");
            }
            if (!is_playing && msnap.state == media::PlayStatus::Paused) {
                const int remain_min = std::max(1, static_cast<int>((600000LL - msnap.paused_age_ms + 59999LL) / 60000LL));
                char pbuf[64];
                std::snprintf(pbuf, sizeof(pbuf), " · 暂停(%d分)", remain_min);
                sub += pbuf;
            }
            if (music_sub_ && std::strcmp(lv_label_get_text(music_sub_), sub.c_str()) != 0) {
                lv_label_set_text(music_sub_, sub.c_str());
            }
            const char *play_icon = is_playing ? WI_PAUSE : WI_PLAY;
            if (music_play_lbl_ && std::strcmp(lv_label_get_text(music_play_lbl_), play_icon) != 0) {
                lv_label_set_text(music_play_lbl_, play_icon);
            }
            if (is_active_.load(std::memory_order_acquire)) {
                music_eq_.set_playing(is_playing);
            }

            /* Keep track duration & live elapsed progress synchronized for the seek bar */
            const std::string active_url = !msnap.play_url.empty() ? msnap.play_url : msnap.url;
            const bool can_seek = msnap.source != media::MusicSource::Bluetooth && !active_url.empty();
            lv_obj_set_flag(music_seek_, LV_OBJ_FLAG_CLICKABLE, can_seek);
            if (!can_seek || active_url != drag_url_) seek_dragging_.store(false);
            if (active_url != duration_url_) {
                duration_url_ = active_url;
                music_duration_ms_ = msnap.duration_ms;
                duration_req_pending_ = false;
            }
            if (msnap.duration_ms > 0) {
                music_duration_ms_ = msnap.duration_ms;
            } else if (!music_duration_ms_ && !duration_req_pending_ && active_url.starts_with("file://")) {
                duration_req_pending_ = true;
                if (!GeneralServices::get_instance().read_track_duration(active_url, [this, url = active_url](uint32_t dur) {
                    if (url != duration_url_) return;
                    duration_req_pending_ = false;
                    if (url == duration_url_ && dur > 0) {
                        music_duration_ms_ = dur;
                    }
                })) duration_req_pending_ = false;
            }

            if (msnap.source != media::MusicSource::Bluetooth) {
                const auto now = esp_timer_get_time();
                if (!music_command_pending_ && now >= music_status_deadline_us_) {
                    const uint32_t request = ++music_status_request_;
                    music_status_deadline_us_ = now + 2000000LL;
                    const bool queued = GeneralServices::get_instance().get_playback_status(
                        [this, request, active_url](const GeneralServices::PlaybackStatus &st) {
                        if (request != music_status_request_ || !is_active_.load(std::memory_order_acquire)) return;
                        music_status_deadline_us_ = 0;
                        if (duration_url_ != active_url || st.url != active_url) return;
                        uint32_t est_dur = music_duration_ms_;
                        if (est_dur == 0 && st.stream_bytes > 0) {
                            /* Fallback 128 kbps estimate for HTTP streams */
                            est_dur = static_cast<uint32_t>((st.stream_bytes * 8ULL) / 128ULL);
                        }
                        update_music_progress_ui(st.elapsed_ms, est_dur);
                    });
                    if (!queued) music_status_deadline_us_ = 0;
                }
            } else {
                update_music_progress_ui(msnap.elapsed_ms, msnap.duration_ms);
            }
        } else {
            music_eq_.stop();
            lv_obj_add_flag(music_card_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 2. Upcoming Alarms (<= 30 min), Active Countdown Timer, and System/Web Alerts */
    auto &am = watch_alarm::AlarmManager::get_instance();
    const auto upcoming = am.upcoming_alarms(watch_alarm::kUpcomingWindowMin);
    const auto alerts = am.list_notifications();
    const auto timer_st = Display::get_instance().timer_snapshot();
    const bool show_timer = timer_st.is_countdown && timer_st.running && timer_st.remaining_ms > 0;

    uint32_t h = 2166136261u;
    h = fnv_mix(h, static_cast<uint32_t>(watch_ui::current_theme_id()));
    h = fnv_mix(h, static_cast<uint32_t>(upcoming.size()));
    for (const auto &u : upcoming) {
        h = fnv_mix(h, u.item.id);
        h = fnv_mix(h, static_cast<uint32_t>(u.minutes_until));
        h = fnv_mix(h, u.is_snooze ? 1u : 0u);
    }
    h = fnv_mix(h, show_timer ? 1u : 0u);
    h = fnv_mix(h, static_cast<uint32_t>(alerts.size()));
    for (const auto &a : alerts) {
        h = fnv_mix(h, a.id);
    }

    const auto cloud = watch_cloud::CloudClient::get_instance().snapshot();
    const bool xiaozhi_pending = cloud.xiaozhi_state.starts_with("pending");
    const bool viewing = watch_cloud::CloudClient::get_instance().viewing();
    h = fnv_mix(h, xiaozhi_pending ? 1u : 0u);
    h = fnv_mix(h, cloud.ota_notice ? 1u : 0u);
    for (unsigned char c : cloud.ota_requested_version) h = fnv_mix(h, c);
    for (unsigned char c : cloud.xiaozhi_code) h = fnv_mix(h, c);
    if (cloud.ota_notice) for (unsigned char c : cloud.latest_version) h = fnv_mix(h, c);
    h = fnv_mix(h, viewing ? (watch_intercom::monitor_talking() ? 3u : watch_intercom::monitor_mic_on() ? 2u : 1u) : 0u);
    const bool has_any = viewing || xiaozhi_pending || cloud.ota_notice || !cloud.ota_requested_version.empty() || show_music ||
        !upcoming.empty() || show_timer || !alerts.empty() || notice_dismissing_;
    if (top_pill_lbl_) {
        char hbuf[32];
        if (!alerts.empty()) {
            std::snprintf(hbuf, sizeof(hbuf), "云端提醒 · %u", static_cast<unsigned>(alerts.size()));
        } else {
            std::snprintf(hbuf, sizeof(hbuf), "通知中心");
        }
        if (std::strcmp(lv_label_get_text(top_pill_lbl_), hbuf) != 0) {
            lv_label_set_text(top_pill_lbl_, hbuf);
        }
    }
    if (empty_wrap_ && list_) {
        if (has_any) {
            lv_obj_add_flag(empty_wrap_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(list_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(empty_wrap_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(list_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (dynamic_box_ && !notice_swiping_ && !notice_dismissing_ && h != last_dynamic_hash_) {
        last_dynamic_hash_ = h;
        countdown_label_ = nullptr;
        age_labels_.clear();
        announcement_titles_.clear();
        lv_obj_clean(dynamic_box_);
        if (!cloud.ota_requested_version.empty()) {
            const auto message = "确认下载 v" + cloud.ota_requested_version;
            auto *open = watch_ui::create_solid_pill(dynamic_box_, message.c_str(), t.accent, t.accent_fg, 224, 48);
            lv_obj_add_event_cb(open, [](lv_event_t *) {
                watch_cloud::CloudClient::get_instance().show_requested_ota();
            }, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        if (xiaozhi_pending) {
            const auto &theme = watch_ui::theme();
            const auto message = cloud.xiaozhi_code.empty() ? std::string("小智待绑定") :
                "小智绑定码 " + cloud.xiaozhi_code;
            auto *open = watch_ui::create_solid_pill(dynamic_box_, message.c_str(), theme.surface_hi, theme.text, 210, 48);
            lv_obj_add_event_cb(open, [](lv_event_t *) {
                Display::get_instance().open_binding_or_update(true);
            }, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        if (cloud.ota_notice) {
            const auto &theme = watch_ui::theme();
            const auto message = "更新 v" + cloud.latest_version;
            auto *open = watch_ui::create_solid_pill(dynamic_box_, message.c_str(), theme.accent, theme.accent_fg, 210, 48);
            lv_obj_add_event_cb(open, [](lv_event_t *) {
                Display::get_instance().open_binding_or_update(false);
            }, LV_EVENT_SHORT_CLICKED, nullptr);
            auto *ignore = watch_ui::create_solid_pill(dynamic_box_, "忽略此版本", theme.surface_hi, theme.text, 210, 48);
            lv_obj_add_event_cb(ignore, [](lv_event_t *event) {
                watch_cloud::CloudClient::get_instance().ignore_ota_notice();
                static_cast<ScreenNotifications *>(lv_event_get_user_data(event))->refresh_content();
            }, LV_EVENT_SHORT_CLICKED, this);
        }
        if (viewing) {
            const auto &theme = watch_ui::theme();
            auto *open = watch_ui::create_solid_pill(dynamic_box_, watch_intercom::monitor_talking() ?
                "远程查看中 · 对讲" : watch_intercom::monitor_mic_on() ? "远程查看中 · 收音" : "远程查看中",
                theme.accent, theme.accent_fg, 210, 46);
            lv_obj_add_event_cb(open, [](lv_event_t *) { watch_intercom::show_monitor_page(); }, LV_EVENT_SHORT_CLICKED, nullptr);
            auto *stop = watch_ui::create_solid_pill(dynamic_box_, "结束查看", theme.surface_hi, theme.text, 210, 44);
            lv_obj_add_event_cb(stop, [](lv_event_t *) { watch_intercom::show_monitor_page(true); }, LV_EVENT_SHORT_CLICKED, nullptr);
        }

        /* 1. Pushed Cloud Alerts FIRST — newest alert renders as a flagship spotlight card! */
        for (size_t idx = 0; idx < alerts.size(); ++idx) {
            const auto &n = alerts[idx];
            if (n.source == "云端公告" && n.title.starts_with("公告：")) {
                auto *card = create_swipe_notice(n.id);
                lv_obj_remove_style_all(card);
                watch_ui::apply_theme_card(card, idx == 0, 20);
                lv_obj_set_size(card, 224, LV_SIZE_CONTENT);
                lv_obj_set_style_pad_hor(card, 14, 0);
                lv_obj_set_style_pad_ver(card, 12, 0);
                lv_obj_set_style_pad_row(card, 5, 0);
                lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
                lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
                lv_obj_add_event_cb(card, [](lv_event_t *e) {
                    if (!Display::get_instance().is_click_allowed()) return;
                    auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                    auto *row = lv_obj_get_parent(card);
                    if (lv_obj_get_scroll_x(row) > 0) return;
                    const auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row)));
                    static_cast<ScreenNotifications *>(lv_event_get_user_data(e))->show_announcement(id);
                }, LV_EVENT_SHORT_CLICKED, this);

                auto *title = lv_label_create(card);
                lv_obj_set_width(title, 196);
                lv_obj_set_style_text_font(title, &font_ui_20, 0);
                lv_obj_set_style_text_color(title, watch_ui::lv_col(t.text), 0);
                lv_label_set_long_mode(title, LV_LABEL_LONG_CLIP);
                lv_label_set_text(title, watch_ui::sanitize_text(n.title, &font_ui_20).c_str());
                announcement_titles_.push_back(title);

                auto *summary = lv_label_create(card);
                lv_obj_set_size(summary, 196, font_ui_14.line_height * 2);
                lv_obj_set_style_text_font(summary, &font_ui_14, 0);
                lv_obj_set_style_text_color(summary, watch_ui::lv_col(t.text_sub), 0);
                lv_label_set_long_mode(summary, LV_LABEL_LONG_DOT);
                lv_label_set_text(summary, watch_ui::sanitize_text(n.body, &font_ui_14).c_str());

                auto *more = lv_label_create(card);
                lv_obj_set_style_text_font(more, &font_ui_14, 0);
                lv_obj_set_style_text_color(more, watch_ui::lv_col(t.accent), 0);
                lv_label_set_text(more, "查看详情");
                continue;
            }
            char age_buf[24];
            fmt_rel_age(age_buf, sizeof(age_buf), n.created_us);
            std::string src_txt = watch_ui::sanitize_text(n.source.empty() ? "云端提醒" : n.source, &font_ui_14);
            std::string title_txt = watch_ui::sanitize_text(n.title.empty() ? "新通知" : n.title, &font_ui_20);
            std::string body_txt = watch_ui::sanitize_text(n.body, &font_ui_14);

            if (idx == 0) {
                /* Hero Spotlight Cloud Alert Card (W=224, auto-height, full wrapped copy + action pills) */
                lv_obj_t *card = create_swipe_notice(n.id);
                lv_obj_remove_style_all(card);
                watch_ui::apply_theme_card(card, true, 22);
                lv_obj_set_size(card, 224, LV_SIZE_CONTENT);
                lv_obj_set_style_pad_hor(card, 14, 0);
                lv_obj_set_style_pad_ver(card, 12, 0);
                lv_obj_set_style_pad_row(card, 8, 0);
                lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
                lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
                lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
                lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

                lv_obj_t *hdr = lv_obj_create(card);
                lv_obj_remove_style_all(hdr);
                lv_obj_set_size(hdr, 196, 24);
                lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
                lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
                lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

                lv_obj_t *badge = lv_obj_create(hdr);
                lv_obj_remove_style_all(badge);
                lv_obj_set_size(badge, LV_SIZE_CONTENT, 22);
                lv_obj_set_style_radius(badge, 11, 0);
                lv_obj_set_style_bg_color(badge, watch_ui::lv_col(t.accent), 0);
                lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
                lv_obj_set_style_pad_hor(badge, 9, 0);
                lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_t *blbl = lv_label_create(badge);
                lv_obj_set_style_text_font(blbl, &font_ui_14, 0);
                lv_obj_set_style_text_color(blbl, watch_ui::lv_col(t.accent_fg), 0);
                lv_label_set_text(blbl, src_txt.empty() ? "云端提醒" : src_txt.c_str());
                lv_obj_center(blbl);

                lv_obj_t *age_lbl = lv_label_create(hdr);
                lv_obj_set_style_text_font(age_lbl, &font_ui_14, 0);
                lv_obj_set_style_text_color(age_lbl, watch_ui::lv_col(t.text_sub), 0);
                lv_label_set_text(age_lbl, age_buf);
                age_labels_.push_back({age_lbl, n.created_us, ""});

                lv_obj_t *tl = lv_label_create(card);
                lv_obj_set_style_text_font(tl, &font_ui_20, 0);
                lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.text), 0);
                lv_obj_set_width(tl, 196);
                lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
                lv_label_set_text(tl, title_txt.empty() ? "新通知" : title_txt.c_str());

                if (!body_txt.empty()) {
                    lv_obj_t *bl = lv_label_create(card);
                    lv_obj_set_style_text_font(bl, &font_ui_14, 0);
                    lv_obj_set_style_text_color(bl, watch_ui::lv_col(t.text), 0);
                    lv_obj_set_style_text_opa(bl, LV_OPA_80, 0);
                    lv_obj_set_width(bl, 196);
                    lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
                    lv_label_set_text(bl, body_txt.c_str());
                }

                lv_obj_t *act = lv_obj_create(card);
                lv_obj_remove_style_all(act);
                lv_obj_set_size(act, 196, 36);
                lv_obj_set_style_pad_top(act, 2, 0);
                lv_obj_set_flex_flow(act, LV_FLEX_FLOW_ROW);
                lv_obj_set_flex_align(act, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
                lv_obj_remove_flag(act, LV_OBJ_FLAG_SCROLLABLE);

                lv_obj_t *ok_btn = watch_ui::create_solid_pill(act, "知道了", t.accent, t.accent_fg, 108, 34);
                lv_obj_add_flag(ok_btn, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_ext_click_area(ok_btn, 6);
                lv_obj_set_user_data(ok_btn, reinterpret_cast<void *>(static_cast<uintptr_t>(n.id)));
                lv_obj_add_event_cb(ok_btn, [](lv_event_t *e) {
                    if (!Display::get_instance().is_click_allowed()) return;
                    auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
                    auto *b = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                    if (!self || !b) return;
                    const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(b)));
                    watch_alarm::AlarmManager::get_instance().dismiss_notification(id);
                    self->last_dynamic_hash_ = 0;
                    self->refresh_content();
                }, LV_EVENT_CLICKED, this);

                lv_obj_t *home_btn = watch_ui::create_solid_pill(act, "返回", t.surface, t.text, 80, 34);
                lv_obj_add_flag(home_btn, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_ext_click_area(home_btn, 6);
                lv_obj_add_event_cb(home_btn, [](lv_event_t *) {
                    if (!Display::get_instance().is_click_allowed()) return;
                    Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote));
                }, LV_EVENT_CLICKED, nullptr);
            } else {
                /* Compact Elevated Card for earlier notifications (auto-height, zero truncation) */
                lv_obj_t *card = create_swipe_notice(n.id);
                lv_obj_remove_style_all(card);
                watch_ui::apply_theme_card(card, false, 18);
                lv_obj_set_size(card, 224, LV_SIZE_CONTENT);
                lv_obj_set_style_pad_left(card, 18, 0);
                lv_obj_set_style_pad_right(card, 10, 0);
                lv_obj_set_style_pad_ver(card, 10, 0);
                lv_obj_set_style_pad_row(card, 4, 0);
                lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
                lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
                lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
                lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

                lv_obj_t *bar = watch_ui::create_accent_stripe(card, 38, t.accent, 8);
                lv_obj_add_flag(bar, LV_OBJ_FLAG_IGNORE_LAYOUT);

                lv_obj_t *hdr = lv_obj_create(card);
                lv_obj_remove_style_all(hdr);
                lv_obj_set_size(hdr, 194, 24);
                lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
                lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
                lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

                char meta_buf[48];
                std::snprintf(meta_buf, sizeof(meta_buf), "%s · %s",
                              src_txt.empty() ? "通知" : src_txt.c_str(), age_buf);
                lv_obj_t *src_lbl = lv_label_create(hdr);
                lv_obj_set_style_text_font(src_lbl, &font_ui_14, 0);
                lv_obj_set_style_text_color(src_lbl, watch_ui::lv_col(t.accent), 0);
                lv_label_set_text(src_lbl, meta_buf);
                age_labels_.push_back({src_lbl, n.created_us, (src_txt.empty() ? std::string("通知") : src_txt) + " · "});

                lv_obj_t *xbtn = lv_obj_create(hdr);
                lv_obj_remove_style_all(xbtn);
                watch_ui::apply_circle_button(xbtn, t.surface_hi, t.surface_press);
                lv_obj_set_size(xbtn, 24, 24);
                lv_obj_set_ext_click_area(xbtn, 8);
                lv_obj_add_flag(xbtn, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_set_user_data(xbtn, reinterpret_cast<void *>(static_cast<uintptr_t>(n.id)));
                lv_obj_add_event_cb(xbtn, [](lv_event_t *e) {
                    if (!Display::get_instance().is_click_allowed()) return;
                    auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
                    auto *b = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
                    if (!self || !b) return;
                    const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(b)));
                    watch_alarm::AlarmManager::get_instance().dismiss_notification(id);
                    self->last_dynamic_hash_ = 0;
                    self->refresh_content();
                }, LV_EVENT_CLICKED, this);
                lv_obj_t *xl = lv_label_create(xbtn);
                lv_obj_set_style_text_font(xl, &font_icons, 0);
                lv_obj_set_style_text_color(xl, watch_ui::lv_col(t.text_sub), 0);
                lv_label_set_text(xl, WI_CLOSE);
                lv_obj_center(xl);

                lv_obj_t *tl = lv_label_create(card);
                lv_obj_set_style_text_font(tl, &font_ui_14, 0);
                lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.text), 0);
                lv_obj_set_width(tl, 192);
                lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
                lv_label_set_text(tl, title_txt.c_str());

                if (!body_txt.empty()) {
                    lv_obj_t *bl = lv_label_create(card);
                    lv_obj_set_style_text_font(bl, &font_ui_14, 0);
                    lv_obj_set_style_text_color(bl, watch_ui::lv_col(t.text_sub), 0);
                    lv_obj_set_width(bl, 192);
                    lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
                    lv_label_set_text(bl, body_txt.c_str());
                }
            }
        }

        for (const auto &u : upcoming) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false, 18);
            watch_ui::apply_theme_press(card);
            lv_obj_set_size(card, 224, 66);
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(card, [](lv_event_t *) {
                if (Display::get_instance().is_click_allowed()) {
                    Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlarm));
                }
            }, LV_EVENT_CLICKED, nullptr);

            watch_ui::create_accent_stripe(card, 38, t.warn, 10);

            char tbuf[48];
            std::snprintf(tbuf, sizeof(tbuf), "%s %02u:%02u",
                          u.is_snooze ? "稍后响铃" : "即将响铃", u.item.hour, u.item.minute);
            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.text), 0);
            lv_label_set_text(tl, tbuf);
            lv_obj_set_pos(tl, 22, 12);

            char sbuf[48];
            std::snprintf(sbuf, sizeof(sbuf), "还有 %d 分钟 · %s",
                          std::max(1, u.minutes_until), u.item.label.c_str());
            lv_obj_t *sl = lv_label_create(card);
            lv_obj_set_style_text_font(sl, &font_ui_14, 0);
            lv_obj_set_style_text_color(sl, watch_ui::lv_col(t.text_sub), 0);
            lv_label_set_text(sl, sbuf);
            lv_obj_set_pos(sl, 22, 36);
        }

        if (show_timer) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false, 18);
            watch_ui::apply_theme_press(card);
            lv_obj_set_size(card, 224, 58);
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(card, [](lv_event_t *) {
                if (Display::get_instance().is_click_allowed()) {
                    Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer));
                }
            }, LV_EVENT_CLICKED, nullptr);

            watch_ui::create_accent_stripe(card, 32, t.success, 10);

            countdown_label_ = lv_label_create(card);
            lv_obj_set_style_text_font(countdown_label_, &font_ui_20, 0);
            lv_obj_set_style_text_color(countdown_label_, watch_ui::lv_col(t.text), 0);
            lv_obj_align(countdown_label_, LV_ALIGN_LEFT_MID, 24, 0);
        }

        if (alerts.size() >= 2) {
            lv_obj_t *clr = watch_ui::create_solid_pill(dynamic_box_, "全部已读清空", t.surface_hi, t.text, 140, 36);
            lv_obj_add_flag(clr, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(clr, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
                watch_alarm::AlarmManager::get_instance().clear_notifications();
                if (self) {
                    self->last_dynamic_hash_ = 0;
                    self->refresh_content();
                }
            }, LV_EVENT_CLICKED, this);
        }
    }

    if (countdown_label_) {
        const uint64_t secs = (timer_st.remaining_ms + 999ULL) / 1000ULL;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "倒计时 %02llu:%02llu",
                      static_cast<unsigned long long>(secs / 60ULL),
                      static_cast<unsigned long long>(secs % 60ULL));
        if (std::strcmp(lv_label_get_text(countdown_label_), buf) != 0) {
            lv_label_set_text(countdown_label_, buf);
        }
    }
}

bool ScreenNotifications::on_enter(const std::string &from_state, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (!root_) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    apply_theme_styles();

    auto &display = Display::get_instance();
    const bool follow = display.is_follow_drag();
    const bool from_emote = from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    const int offset = follow ? display.follow_offset() : (from_emote ? -30 : 0);
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        show_frozen_emote(follow || from_emote);
        watch_ui::apply_round_dial_drag(panel_, bg_emote_img_, watch_ui::DragAxis::Vertical, offset);
    }
    lv_screen_load(root_);
    last_dynamic_hash_ = 0;
    watch_cloud::CloudClient::get_instance().refresh_xiaozhi_binding();
    refresh_content();

    if (!display.set_active_source_role(Display::DrawSource::Lvgl, [this, follow, from_emote]() {
            if (!is_active_.load(std::memory_order_acquire)) return;
            auto &display = Display::get_instance();
            if (follow) {
                if (display.pending_touch_frame_us_ != 0) lv_obj_invalidate(root_);
            } else if (from_emote && !display.is_follow_drag() && !display.follow_settling_) {
                settle_drag(true);
            }
        })) {
        display.follow_active_.store(false, std::memory_order_release);
        display.follow_settling_ = false;
        display.pending_touch_frame_us_ = 0;
        return false;
    }

    if (!refresh_timer_) {
        refresh_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenNotifications *>(lv_timer_get_user_data(t));
            if (self && self->is_active_.load(std::memory_order_acquire)) {
                self->refresh_content();
                self->refresh_announcement_titles();
            }
        }, 1000, this);
    }
    return true;
}

bool ScreenNotifications::on_exit(const std::string &to_state, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    close_announcement();
    music_eq_.stop();
    if (notice_dismissing_) {
        lv_anim_delete(notice_dismissing_, nullptr);
        if (notice_dismissing_ == music_card_) {
            lv_obj_set_style_translate_x(music_card_, 0, 0);
            lv_obj_set_style_opa(music_card_, LV_OPA_COVER, 0);
            lv_obj_add_flag(music_card_, LV_OBJ_FLAG_HIDDEN);
        }
        last_dynamic_hash_ = 0;
    }
    notice_dismissing_ = nullptr;
    notice_swiping_ = nullptr;
    ++music_status_request_;
    music_status_deadline_us_ = 0;
    seek_dragging_.store(false, std::memory_order_release);
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    auto &display = Display::get_instance();
    display.follow_settling_ = false;
    const bool to_emote = to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        watch_ui::reset_round_dial_drag(panel_, bg_emote_img_);
        if (!to_emote) lv_obj_set_y(panel_, 0);
    }
    if (!to_emote) {
        show_frozen_emote(false);
        if (init_screen_) lv_screen_load(init_screen_);
    }
    return true;
}
