/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "notifications.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/apps_extra.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/media/music_session.hpp"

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

} // namespace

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
    if (!music_seek_ || !music_card_ ||
        lv_obj_has_flag(music_card_, LV_OBJ_FLAG_HIDDEN) ||
        lv_obj_has_flag(music_seek_, LV_OBJ_FLAG_HIDDEN)) {
        return false;
    }
    lv_area_t a{};
    lv_obj_get_coords(music_seek_, &a);
    return x >= a.x1 - 16 && x <= a.x2 + 16 && y >= a.y1 - 18 && y <= a.y2 + 18;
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

    top_pill_ = watch_ui::create_top_pill(panel_, "通知中心", 18, 132, &top_pill_lbl_, true);

    /* ---------------- Empty State ---------------- */
    empty_wrap_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(empty_wrap_);
    lv_obj_set_size(empty_wrap_, 200, 124);
    lv_obj_center(empty_wrap_);
    lv_obj_remove_flag(empty_wrap_, LV_OBJ_FLAG_SCROLLABLE);

    empty_box_ = lv_obj_create(empty_wrap_);
    lv_obj_remove_style_all(empty_box_);
    lv_obj_set_size(empty_box_, 54, 54);
    lv_obj_set_style_radius(empty_box_, 16, 0);
    lv_obj_set_style_bg_opa(empty_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(empty_box_, 4, 0);
    lv_obj_align(empty_box_, LV_ALIGN_TOP_MID, 0, 10);

    empty_dot_ = lv_obj_create(empty_box_);
    lv_obj_remove_style_all(empty_dot_);
    lv_obj_set_size(empty_dot_, 13, 13);
    lv_obj_set_style_radius(empty_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(empty_dot_, LV_OPA_COVER, 0);
    lv_obj_align(empty_dot_, LV_ALIGN_BOTTOM_RIGHT, -6, -6);

    empty_txt_ = lv_label_create(empty_wrap_);
    lv_obj_set_style_text_font(empty_txt_, &font_ui_20, 0);
    lv_label_set_text(empty_txt_, "无通知");
    lv_obj_align(empty_txt_, LV_ALIGN_TOP_MID, 0, 76);

    /* ---------------- Scrollable Feed (W=262 strictly inside R_safe=172) ---------------- */
    list_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_);
    lv_obj_set_size(list_, 266, 266);
    lv_obj_align(list_, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_flex_flow(list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_, 12, 0);
    lv_obj_set_style_pad_top(list_, 4, 0);
    lv_obj_set_style_pad_bottom(list_, 28, 0);
    lv_obj_add_flag(list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* ================= Flagship Now-Playing Music Card (W=262, H=168) ================= */
    music_card_ = lv_obj_create(list_);
    lv_obj_remove_style_all(music_card_);
    lv_obj_set_size(music_card_, 262, 168);
    lv_obj_remove_flag(music_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(music_card_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Top clickable header opens full Music app */
    lv_obj_t *m_hdr = lv_obj_create(music_card_);
    lv_obj_remove_style_all(m_hdr);
    lv_obj_set_size(m_hdr, 262, 62);
    lv_obj_set_pos(m_hdr, 0, 0);
    lv_obj_add_flag(m_hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(m_hdr, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(m_hdr, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenMusic));
        }
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    /* SOLID filled circular disc + crisp music icon (per user feedback: NO hollow ring!) */
    music_disc_ = watch_ui::create_solid_icon_disc(
        m_hdr, 42, watch_ui::theme().accent_alt, watch_ui::theme().accent_alt_fg,
        WI_MUSIC, &font_icons, &music_disc_ico_);
    lv_obj_set_pos(music_disc_, 14, 12);

    music_title_ = lv_label_create(m_hdr);
    lv_obj_set_style_text_font(music_title_, &font_ui_20, 0);
    lv_obj_set_width(music_title_, 186);
    lv_label_set_long_mode(music_title_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(music_title_, "音乐");
    lv_obj_set_pos(music_title_, 66, 11);

    music_sub_ = lv_label_create(m_hdr);
    lv_obj_set_style_text_font(music_sub_, &font_ui_14, 0);
    lv_obj_set_width(music_sub_, 186);
    lv_label_set_long_mode(music_sub_, LV_LABEL_LONG_DOT);
    lv_label_set_text(music_sub_, "");
    lv_obj_set_pos(music_sub_, 66, 37);

    /* Interactive Seekable Progress Bar */
    music_seek_ = lv_slider_create(music_card_);
    lv_obj_set_size(music_seek_, 230, 8);
    lv_obj_set_pos(music_seek_, 16, 74);
    lv_slider_set_range(music_seek_, 0, 1000);
    lv_slider_set_value(music_seek_, 0, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(music_seek_, 14);
    lv_obj_remove_flag(music_seek_, LV_OBJ_FLAG_SCROLL_CHAIN);

    auto seek_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
        if (!self || !self->music_seek_) return;
        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            self->seek_dragging_.store(true, std::memory_order_release);
            return;
        }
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
            if (dur > 0) {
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
    lv_obj_set_pos(music_cur_lbl_, 16, 88);

    music_dur_lbl_ = lv_label_create(music_card_);
    lv_obj_set_style_text_font(music_dur_lbl_, &font_ui_14, 0);
    lv_label_set_text(music_dur_lbl_, "--:--");
    lv_obj_align(music_dur_lbl_, LV_ALIGN_TOP_RIGHT, -16, 88);

    /* Large thumb-friendly transport controls (48 / 52 / 48) */
    auto make_media_btn = [&](int x, int d, const char *sym, const char *cmd, lv_obj_t **lbl_out = nullptr) {
        lv_obj_t *b = lv_obj_create(music_card_);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, d, d);
        lv_obj_set_pos(b, x, 108 + (52 - d) / 2);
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
            std::string act = c;
            if (act == "toggle") {
                const auto snap = media::MusicSession::get_instance().snapshot(false);
                act = (snap.state == media::PlayStatus::Playing || snap.state == media::PlayStatus::Buffering)
                          ? "pause" : "resume";
            }
            Display::get_instance().post_backend_task([self, act]() {
                media::MusicSession::get_instance().control(act);
                Display::get_instance().send_display_task([self]() {
                    if (self && self->is_active_.load(std::memory_order_acquire)) {
                        self->refresh_content();
                    }
                });
            });
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_icons, 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
        if (lbl_out) *lbl_out = l;
        return b;
    };

    music_prev_btn_ = make_media_btn(36, 46, WI_PREV, "previous");
    music_play_btn_ = make_media_btn(105, 52, WI_PAUSE, "toggle", &music_play_lbl_);
    music_next_btn_ = make_media_btn(180, 46, WI_NEXT, "next");
    lv_obj_add_flag(music_card_, LV_OBJ_FLAG_HIDDEN);

    /* Dynamic container for upcoming alarms (<=30m), countdown timer, and pushed alerts */
    dynamic_box_ = lv_obj_create(list_);
    lv_obj_remove_style_all(dynamic_box_);
    lv_obj_set_size(dynamic_box_, 262, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(dynamic_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(dynamic_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(dynamic_box_, 10, 0);
    lv_obj_remove_flag(dynamic_box_, LV_OBJ_FLAG_SCROLLABLE);

    bottom_grab_ = watch_ui::create_grab_bar(panel_, 338);
    apply_theme_styles();
}

void ScreenNotifications::apply_theme_styles()
{
    if (!panel_) return;
    const auto &t = watch_ui::theme();

    watch_ui::apply_screen_bg(panel_);
    watch_ui::restyle_top_pill(top_pill_, top_pill_lbl_, true);
    watch_ui::restyle_grab_bar(bottom_grab_);

    if (empty_box_) {
        lv_obj_set_style_bg_color(empty_box_, watch_ui::lv_col(t.surface), 0);
        lv_obj_set_style_border_color(empty_box_, watch_ui::lv_col(t.text_sub), 0);
    }
    if (empty_dot_) {
        lv_obj_set_style_bg_color(empty_dot_, watch_ui::lv_col(t.accent), 0);
    }
    if (empty_txt_) {
        lv_obj_set_style_text_color(empty_txt_, watch_ui::lv_col(t.text), 0);
    }

    if (music_card_) {
        watch_ui::apply_theme_card(music_card_, false);
    }
    if (music_disc_) {
        lv_obj_set_style_bg_color(music_disc_, watch_ui::lv_col(t.accent_alt), 0);
    }
    if (music_disc_ico_) {
        lv_obj_set_style_text_color(music_disc_ico_, watch_ui::lv_col(t.accent_alt_fg), 0);
    }
    if (music_title_) lv_obj_set_style_text_color(music_title_, watch_ui::lv_col(t.text), 0);
    if (music_sub_) lv_obj_set_style_text_color(music_sub_, watch_ui::lv_col(t.text_sub), 0);
    if (music_cur_lbl_) lv_obj_set_style_text_color(music_cur_lbl_, watch_ui::lv_col(t.text_sub), 0);
    if (music_dur_lbl_) lv_obj_set_style_text_color(music_dur_lbl_, watch_ui::lv_col(t.text_sub), 0);

    watch_ui::style_seek_slider(music_seek_, t.accent_alt);
    watch_ui::apply_circle_button(music_prev_btn_, t.surface_hi, t.surface_press);
    watch_ui::apply_circle_button(music_next_btn_, t.surface_hi, t.surface_press);
    watch_ui::apply_circle_button(music_play_btn_, t.accent_alt, t.surface_press);
    if (music_prev_btn_) lv_obj_set_style_text_color(lv_obj_get_child(music_prev_btn_, 0), watch_ui::lv_col(t.text), 0);
    if (music_next_btn_) lv_obj_set_style_text_color(lv_obj_get_child(music_next_btn_, 0), watch_ui::lv_col(t.text), 0);
    if (music_play_lbl_) lv_obj_set_style_text_color(music_play_lbl_, watch_ui::lv_col(t.accent_alt_fg), 0);
}

void ScreenNotifications::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    bg_emote_img_ = panel_ = top_pill_ = top_pill_lbl_ = bottom_grab_ = nullptr;
    empty_wrap_ = empty_box_ = empty_dot_ = empty_txt_ = list_ = nullptr;
    music_card_ = music_disc_ = music_disc_ico_ = music_title_ = music_sub_ = nullptr;
    music_seek_ = music_cur_lbl_ = music_dur_lbl_ = nullptr;
    music_prev_btn_ = music_play_btn_ = music_next_btn_ = music_play_lbl_ = dynamic_box_ = nullptr;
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

void ScreenNotifications::refresh_content()
{
    if (!panel_) return;
    const auto &t = watch_ui::theme();

    /* 1. Music Live Control Card (persists 10 minutes after pause!) */
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    const bool show_music = msnap.visible_in_notifications;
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
            if (music_play_lbl_) {
                lv_label_set_text(music_play_lbl_, is_playing ? WI_PAUSE : WI_PLAY);
            }

            /* Keep track duration & live elapsed progress synchronized for the seek bar */
            const std::string active_url = !msnap.play_url.empty() ? msnap.play_url : msnap.url;
            if (active_url != duration_url_) {
                duration_url_ = active_url;
                music_duration_ms_ = msnap.duration_ms;
                duration_req_pending_ = false;
            }
            if (msnap.duration_ms > 0) {
                music_duration_ms_ = msnap.duration_ms;
            } else if (!duration_req_pending_ && active_url.starts_with("file://")) {
                duration_req_pending_ = true;
                GeneralServices::get_instance().read_track_duration(active_url, [this, url = active_url](uint32_t dur) {
                    duration_req_pending_ = false;
                    if (url == duration_url_ && dur > 0) {
                        music_duration_ms_ = dur;
                    }
                });
            }

            if (msnap.source != media::MusicSource::Bluetooth) {
                GeneralServices::get_instance().get_playback_status([this](GeneralServices::PlaybackStatus st) {
                    if (!is_active_.load(std::memory_order_acquire)) return;
                    uint32_t est_dur = music_duration_ms_;
                    if (est_dur == 0 && st.stream_bytes > 0) {
                        /* Fallback 128 kbps estimate for HTTP streams */
                        est_dur = static_cast<uint32_t>((st.stream_bytes * 8ULL) / 128ULL);
                    }
                    update_music_progress_ui(st.elapsed_ms, est_dur);
                });
            } else {
                update_music_progress_ui(msnap.elapsed_ms, msnap.duration_ms);
            }
        } else {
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
    h = fnv_mix(h, show_timer ? static_cast<uint32_t>(timer_st.remaining_ms / 1000ULL + 1ULL) : 0u);
    h = fnv_mix(h, static_cast<uint32_t>(alerts.size()));
    for (const auto &a : alerts) {
        h = fnv_mix(h, a.id);
    }

    const bool has_any = show_music || !upcoming.empty() || show_timer || !alerts.empty();
    if (empty_wrap_ && list_) {
        if (has_any) {
            lv_obj_add_flag(empty_wrap_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(list_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(empty_wrap_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(list_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (dynamic_box_ && h != last_dynamic_hash_) {
        last_dynamic_hash_ = h;
        lv_obj_clean(dynamic_box_);

        for (const auto &u : upcoming) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false);
            watch_ui::apply_theme_press(card);
            lv_obj_set_size(card, 262, 68);
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(card, [](lv_event_t *) {
                if (Display::get_instance().is_click_allowed()) {
                    Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenAlarm));
                }
            }, LV_EVENT_SHORT_CLICKED, nullptr);

            lv_obj_t *disc = watch_ui::create_solid_icon_disc(card, 40, t.warn, 0x100800, WI_CLOCK, &font_icons);
            lv_obj_align(disc, LV_ALIGN_LEFT_MID, 14, 0);

            char tbuf[48];
            std::snprintf(tbuf, sizeof(tbuf), "%s %02u:%02u",
                          u.is_snooze ? "稍后响铃" : "即将响铃", u.item.hour, u.item.minute);
            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_20, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.text), 0);
            lv_label_set_text(tl, tbuf);
            lv_obj_set_pos(tl, 64, 11);

            char sbuf[48];
            std::snprintf(sbuf, sizeof(sbuf), "还有 %d 分钟 · %s",
                          std::max(1, u.minutes_until), u.item.label.c_str());
            lv_obj_t *sl = lv_label_create(card);
            lv_obj_set_style_text_font(sl, &font_ui_14, 0);
            lv_obj_set_style_text_color(sl, watch_ui::lv_col(t.text_sub), 0);
            lv_label_set_text(sl, sbuf);
            lv_obj_set_pos(sl, 64, 39);
        }

        if (show_timer) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false);
            watch_ui::apply_theme_press(card);
            lv_obj_set_size(card, 262, 62);
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(card, [](lv_event_t *) {
                if (Display::get_instance().is_click_allowed()) {
                    Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::OpenTimer));
                }
            }, LV_EVENT_SHORT_CLICKED, nullptr);

            lv_obj_t *disc = watch_ui::create_solid_icon_disc(card, 38, t.success, 0x001008, WI_TIMER, &font_icons);
            lv_obj_align(disc, LV_ALIGN_LEFT_MID, 14, 0);

            const uint64_t secs = (timer_st.remaining_ms + 999ULL) / 1000ULL;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "倒计时 %02llu:%02llu",
                          static_cast<unsigned long long>(secs / 60ULL),
                          static_cast<unsigned long long>(secs % 60ULL));
            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_20, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.text), 0);
            lv_label_set_text(tl, buf);
            lv_obj_align(tl, LV_ALIGN_LEFT_MID, 62, 0);
        }

        for (const auto &n : alerts) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false);
            lv_obj_set_size(card, 262, 72);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            std::string head = "[" + n.source + "] " + watch_ui::sanitize_text(n.title, &font_ui_14);
            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.text), 0);
            lv_obj_set_width(tl, 196);
            lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
            lv_label_set_text(tl, head.c_str());
            lv_obj_set_pos(tl, 14, 12);

            std::string body = watch_ui::sanitize_text(n.body, &font_ui_14);
            lv_obj_t *bl = lv_label_create(card);
            lv_obj_set_style_text_font(bl, &font_ui_14, 0);
            lv_obj_set_style_text_color(bl, watch_ui::lv_col(t.text_sub), 0);
            lv_obj_set_width(bl, 208);
            lv_label_set_long_mode(bl, LV_LABEL_LONG_DOT);
            lv_label_set_text(bl, body.c_str());
            lv_obj_set_pos(bl, 14, 38);

            lv_obj_t *xbtn = lv_obj_create(card);
            lv_obj_remove_style_all(xbtn);
            watch_ui::apply_circle_button(xbtn, t.surface_hi, t.surface_press);
            lv_obj_set_size(xbtn, 32, 32);
            lv_obj_set_ext_click_area(xbtn, 8);
            lv_obj_align(xbtn, LV_ALIGN_TOP_RIGHT, -10, 8);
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
            }, LV_EVENT_SHORT_CLICKED, this);
            lv_obj_t *xl = lv_label_create(xbtn);
            lv_obj_set_style_text_font(xl, &font_icons, 0);
            lv_obj_set_style_text_color(xl, watch_ui::lv_col(t.text_sub), 0);
            lv_label_set_text(xl, WI_CLOSE);
            lv_obj_center(xl);
        }

        if (!alerts.empty()) {
            lv_obj_t *clr = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(clr);
            watch_ui::apply_theme_card(clr, true, LV_RADIUS_CIRCLE);
            watch_ui::apply_theme_press(clr);
            lv_obj_set_size(clr, 136, 40);
            lv_obj_add_flag(clr, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(clr, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(clr, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
                watch_alarm::AlarmManager::get_instance().clear_notifications();
                if (self) {
                    self->last_dynamic_hash_ = 0;
                    self->refresh_content();
                }
            }, LV_EVENT_SHORT_CLICKED, this);
            lv_obj_t *cl = lv_label_create(clr);
            lv_obj_set_style_text_font(cl, &font_ui_14, 0);
            lv_obj_set_style_text_color(cl, watch_ui::lv_col(t.text), 0);
            lv_label_set_text(cl, "清除全部通知");
            lv_obj_center(cl);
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
            }
        }, 1000, this);
    }
    return true;
}

bool ScreenNotifications::on_exit(const std::string &to_state, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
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
