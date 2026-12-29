/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "notifications.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <string_view>

#include "esp_heap_caps.h"

#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/diag/netease_trace.hpp"
#include "modules/memo/memo_manager.hpp"
#include "modules/doodle/doodle_store.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/apps_extra.hpp"
#include "modules/display/screens/netease.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/display/ui/lyric_line.hpp"
#include "modules/general_services.hpp"
#include "modules/media/music_session.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/cloud/monitor_history.hpp"
#include "modules/web/web_console.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

namespace monitor = watch_cloud::monitor_history;
constexpr uint32_t kMonitorNotice = 0x80000000u;
constexpr int kPermissionTop = 66;
constexpr int kPermissionHeight = 34;
constexpr int kCardGap = 8;
constexpr int kListTop = 28 + 26 + kCardGap;
constexpr int kListTopWithPermission = kPermissionTop + kPermissionHeight + kCardGap;
constexpr int kListBottom = 310;
constexpr int kCloseHandleY = 330;
constexpr int kCloseHandleHalfWidth = 54;

const char *monitor_title(monitor::State state)
{
    switch (state) {
    case monitor::State::Active: return "正在远程监控";
    case monitor::State::Finished: return "远程监控已结束";
    case monitor::State::Paused: return "远程监控已暂停";
    case monitor::State::Offline: return "断线结束监控";
    case monitor::State::Unavailable: return "摄像头未能启动";
    case monitor::State::PermissionClosed: return "权限关闭，监控结束";
    case monitor::State::Interrupted: return "重启中断监控";
    }
    return "远程监控记录";
}

std::string monitor_time(int64_t stamp)
{
    const std::time_t at = stamp;
    std::tm local{};
    char value[24];
    if (!stamp || !localtime_r(&at, &local) || !std::strftime(value, sizeof(value), "%m-%d %H:%M:%S", &local)) {
        return "时间未知";
    }
    return value;
}

void monitor_duration(lv_obj_t *label, const monitor::Record &record)
{
    char value[48];
    if (record.state == monitor::State::Interrupted && !record.ended_at) {
        std::snprintf(value, sizeof(value), "时长未知");
    } else {
        const auto s = record.duration_s;
        if (s >= 3600) {
            std::snprintf(value, sizeof(value), "时长 %lu:%02lu:%02lu",
                static_cast<unsigned long>(s / 3600), static_cast<unsigned long>(s / 60 % 60),
                static_cast<unsigned long>(s % 60));
        } else {
            std::snprintf(value, sizeof(value), "时长 %02lu:%02lu",
                static_cast<unsigned long>(s / 60), static_cast<unsigned long>(s % 60));
        }
    }
    if (std::strcmp(lv_label_get_text(label), value) != 0) lv_label_set_text(label, value);
}

uint32_t fnv_mix(uint32_t h, uint32_t v)
{
    return (h ^ v) * 16777619u;
}

constexpr uint32_t kNotifNeCardBg = 0x302229;
constexpr uint32_t kNotifNeBorder = 0x58343F;
constexpr uint32_t kNotifNeRed    = 0xBC0020;
constexpr uint32_t kNotifNeRedHi  = 0xE60026;
constexpr uint32_t kNotifNeSub    = 0xD7BDC6;
constexpr uint32_t kNotifNeBtnBg  = 0x302229;
constexpr uint32_t kNotifNeBtnHi  = 0x542933;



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
    compositor_.mark_dirty();
    if (is_active_.load(std::memory_order_acquire)) {
        refresh_content();
        if (list_ && !list_interaction_active() && !notice_swiping_ && !notice_dismissing_) {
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
        compositor_.mark_dirty();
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

void ScreenNotifications::mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling)
{
    if (!is_active_.load(std::memory_order_acquire) || announcement_detail_ != nullptr ||
        notice_swiping_ != nullptr || notice_dismissing_ != nullptr || short_drag_target_ != nullptr) {
        return;
    }
    compositor_.mirror_live_flush(display, area, is_scrolling);
}

bool ScreenNotifications::poll_background_snapshot()
{
    if (is_active_.load(std::memory_order_acquire) || !root_ || !panel_) return false;
    if (!bg_services_primed_) {
        bg_services_primed_ = true;
        watch_cloud::CloudClient::get_instance().refresh_xiaozhi_binding();
    }
    const uint32_t theme_id = static_cast<uint32_t>(watch_ui::current_theme_id());
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    auto &am = watch_alarm::AlarmManager::get_instance();
    const auto notices = am.list_notifications();
    const auto activities = am.list_activities();
    const auto &client = watch_cloud::CloudClient::get_instance();
    const auto cloud = client.snapshot();
    const auto ts = Display::get_instance().timer_snapshot();

    uint64_t sig = 1469598103934665603ULL;
    auto mix = [&sig](uint64_t v) { sig ^= v; sig *= 1099511628211ULL; };
    mix(theme_id);
    mix((msnap.visible_in_notifications ? 1u : 0u) |
        (static_cast<uint64_t>(static_cast<uint8_t>(msnap.state)) << 4) |
        (static_cast<uint64_t>(msnap.session_epoch) << 12));
    for (unsigned char c : msnap.title) mix(c);
    for (unsigned char c : msnap.artist) mix(c);
    mix(notices.size());
    for (const auto &n : notices) {
        mix(n.id);
    }
    mix(activities.size());
    for (const auto &a : activities) {
        for (unsigned char c : a.key) mix(c);
        mix(static_cast<uint64_t>((a.percent / 5) & 0xFF));
    }
    for (unsigned char c : cloud.xiaozhi_state) mix(c);
    for (unsigned char c : cloud.xiaozhi_code) mix(c);
    mix((static_cast<uint64_t>(static_cast<uint8_t>(cloud.ota_stage)) << 4) |
        (static_cast<uint64_t>((cloud.ota_progress / 5) & 0xFF) << 12) |
        (cloud.ota_has_update ? 1u : 0u) |
        (cloud.ota_notice ? 2u : 0u) |
        (cloud.ota_ready_to_install ? 4u : 0u) |
        (client.viewing() ? 8u : 0u) |
        (client.monitoring_allowed() ? 16u : 0u));
    mix((ts.running ? 1u : 0u) | (ts.is_pomodoro ? 2u : 0u) | (ts.is_countdown ? 4u : 0u) |
        (static_cast<uint64_t>((ts.remaining_ms / 60000ULL) & 0xFFF) << 8));

    const bool dirty = compositor_.consume_dirty();
    if (compositor_.has_snapshot() && !dirty && sig == last_snapshot_sig_) {
        return false;
    }
    if (applied_theme_ != theme_id) {
        apply_theme_styles();
        last_dynamic_hash_ = 0;
    }
    if (list_) lv_obj_scroll_to_y(list_, 0, LV_ANIM_OFF);
    for (const auto &item : age_labels_) {
        char age[32];
        fmt_rel_age(age, sizeof(age), item.created_us);
        const auto text = item.prefix + age;
        if (text != lv_label_get_text(item.label)) lv_label_set_text(item.label, text.c_str());
    }
    refresh_content();
    if (compositor_.capture_from_panel()) {
        last_snapshot_sig_ = sig;
        return true;
    }
    return false;
}

void ScreenNotifications::set_drag_offset(int offset)
{
    if (!panel_) return;
    if (refresh_timer_) lv_timer_pause(refresh_timer_);
    lv_anim_delete(panel_, nullptr);
    const int clamped = std::clamp(offset, -round_ui::kScreenSize, 0);
    compositor_.set_offset(clamped);
}

void ScreenNotifications::settle_drag(bool commit, bool dismissing)
{
    auto &display = Display::get_instance();
    if (!panel_ || !is_active_.load(std::memory_order_acquire)) {
        display.follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int from = compositor_.offset();
    const bool go_emote = dismissing ? commit : !commit;
    const int to = go_emote ? -round_ui::kScreenSize : 0;
    const int distance = std::abs(to - from);
    const uint32_t duration = std::clamp(85 + distance / 4, 85, 175);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, panel_);
    lv_anim_set_user_data(&anim, this);
    lv_anim_set_values(&anim, from, to);
    lv_anim_set_time(&anim, duration);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_custom_exec_cb(&anim, [](lv_anim_t *a, int32_t value) {
        auto *self = static_cast<ScreenNotifications *>(lv_anim_get_user_data(a));
        self->compositor_.set_offset(value);
    });
    const auto complete = [](lv_anim_t *a) {
        auto *self = static_cast<ScreenNotifications *>(lv_anim_get_user_data(a));
        auto &display = Display::get_instance();
        if (!self || !self->panel_ || !self->is_active_.load(std::memory_order_acquire)) {
            display.follow_settling_ = false;
            return;
        }
        const bool exiting = self->compositor_.offset() <= -round_ui::kScreenSize / 2;
        if (exiting) {
            self->compositor_.finish_drag(false);
            if (display.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
        }
        self->compositor_.finish_drag(true);
        display.follow_settling_ = false;
        const bool need_refresh = self->deferred_enter_refresh_ || self->compositor_.consume_dirty();
        if (self->deferred_enter_refresh_) {
            self->deferred_enter_refresh_ = false;
            for (const auto &item : self->age_labels_) {
                char age[32];
                fmt_rel_age(age, sizeof(age), item.created_us);
                const auto text = item.prefix + age;
                if (text != lv_label_get_text(item.label)) lv_label_set_text(item.label, text.c_str());
            }
        }
        if (need_refresh) {
            self->refresh_content();
        }
        if (self->refresh_timer_) lv_timer_resume(self->refresh_timer_);
    };
    lv_anim_set_completed_cb(&anim, complete);
    if (distance <= 2 || lv_anim_start(&anim) == nullptr) {
        compositor_.set_offset(to);
        complete(&anim);
    }
}

bool ScreenNotifications::can_drag_to_close(int x, int y) const
{
    return !announcement_detail_ && y >= kListBottom && y < round_ui::kScreenSize &&
           std::abs(x - round_ui::kCenter) <= kCloseHandleHalfWidth;
}

bool ScreenNotifications::can_drag_short_content(int x, int y) const
{
    const int top = monitor_permission_ && !lv_obj_has_flag(monitor_permission_, LV_OBJ_FLAG_HIDDEN)
                  ? kListTopWithPermission : kListTop;
    if (announcement_detail_ || !list_ || notice_swiping_ || notice_dismissing_ ||
        y < top || y >= kListBottom || std::abs(x - round_ui::kCenter) > 128 || owns_slider(x, y)) return false;
    return lv_obj_has_flag(list_, LV_OBJ_FLAG_HIDDEN) ||
           (lv_obj_get_scroll_top(list_) <= 0 && lv_obj_get_scroll_bottom(list_) <= 0);
}

void ScreenNotifications::set_short_drag_offset(int offset)
{
    if (!short_drag_target_) {
        short_drag_target_ = lv_obj_has_flag(list_, LV_OBJ_FLAG_HIDDEN) ? empty_wrap_ : list_;
    }
    lv_obj_set_style_translate_y(short_drag_target_, offset, 0);
}

void ScreenNotifications::settle_short_drag()
{
    auto *target = short_drag_target_;
    const int from = target ? lv_obj_get_style_translate_y(target, LV_PART_MAIN) : 0;
    if (std::abs(from) > 2 && watch_ui::animate_progress(target, this, from,
            0, 125, [](lv_anim_t *anim, int32_t offset) {
                auto &self = *static_cast<ScreenNotifications *>(lv_anim_get_user_data(anim));
                self.set_short_drag_offset(offset);
            }, [](lv_anim_t *anim) {
                auto &self = *static_cast<ScreenNotifications *>(lv_anim_get_user_data(anim));
                self.short_drag_target_ = nullptr;
                Display::get_instance().follow_settling_ = false;
            })) return;
    if (target) lv_obj_set_style_translate_y(target, 0, 0);
    short_drag_target_ = nullptr;
    Display::get_instance().follow_settling_ = false;
}

bool ScreenNotifications::can_tap_to_close(int x, int y) const
{
    if (announcement_detail_ || !list_ || notice_swiping_ || notice_dismissing_ ||
        y < round_ui::kCenter || y >= round_ui::kScreenSize || std::abs(x - round_ui::kCenter) > 112) return false;

    lv_area_t bounds{};
    if (lv_obj_has_flag(list_, LV_OBJ_FLAG_HIDDEN)) {
        if (!empty_wrap_) return false;
        lv_obj_get_coords(empty_wrap_, &bounds);
        return y > bounds.y2;
    }
    if (lv_obj_is_scrolling(list_) || lv_obj_get_scroll_top(list_) > 0 ||
        lv_obj_get_scroll_bottom(list_) > 0) return false;

    for (uint32_t index = 0; index < lv_obj_get_child_count(list_); ++index) {
        auto *card = lv_obj_get_child(list_, index);
        if (lv_obj_has_flag(card, LV_OBJ_FLAG_HIDDEN)) continue;
        lv_obj_get_coords(card, &bounds);
        if (y <= bounds.y2 + 4) return false;
    }
    return true;
}

bool ScreenNotifications::list_interaction_active() const
{
    auto &display = Display::get_instance();
    const bool departing = display.reveal_overlay_ && !(display.island_sheet_ && display.island_opening_);
    return display.pointer_pressed_ || departing || short_drag_target_ || (list_ && lv_obj_is_scrolling(list_));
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
    const auto &theme = watch_ui::theme();
    monitor_permission_ = watch_ui::create_solid_pill(panel_, "远程访问摄像头已开启",
        theme.surface_hi, theme.text, 224, kPermissionHeight, &monitor_permission_label_);
    lv_obj_align(monitor_permission_, LV_ALIGN_TOP_MID, 0, kPermissionTop);
    lv_obj_add_flag(monitor_permission_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(monitor_permission_, [](lv_event_t *event) {
        auto &display = Display::get_instance();
        netease_trace::mark(netease_trace::Step::MonitorUi, 1);
        display.reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [&display] {
            netease_trace::mark(netease_trace::Step::MonitorUi, 2);
            display.open_monitor_settings();
        });
    }, LV_EVENT_SHORT_CLICKED, nullptr);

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

    list_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_);
    lv_obj_set_size(list_, 256, kListBottom - kListTop);
    lv_obj_align(list_, LV_ALIGN_TOP_MID, 0, kListTop);
    lv_obj_set_flex_flow(list_, LV_FLEX_FLOW_COLUMN);
    // Keep the single flex track anchored to the top even with only one card.
    lv_obj_set_flex_align(list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_, kCardGap, 0);
    lv_obj_set_style_pad_top(list_, 0, 0);
    lv_obj_set_style_pad_bottom(list_, 18, 0);
    lv_obj_add_flag(list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* Live ongoing activity progress cards (USB/LAN/Cloud transfers, downloads, recording) */
    activity_box_ = lv_obj_create(list_);
    lv_obj_remove_style_all(activity_box_);
    lv_obj_set_size(activity_box_, 224, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(activity_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(activity_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(activity_box_, 8, 0);
    lv_obj_remove_flag(activity_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(activity_box_, LV_OBJ_FLAG_HIDDEN);

    /* Dynamic container FIRST so pushed cloud alerts appear immediately front-and-center on auto-popup */
    dynamic_box_ = lv_obj_create(list_);
    lv_obj_remove_style_all(dynamic_box_);
    lv_obj_set_size(dynamic_box_, 224, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(dynamic_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(dynamic_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(dynamic_box_, 10, 0);
    lv_obj_remove_flag(dynamic_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(dynamic_box_, LV_OBJ_FLAG_HIDDEN);

    music_card_ = lv_obj_create(list_);
    lv_obj_remove_style_all(music_card_);
    lv_obj_set_size(music_card_, 248, 154);
    lv_obj_remove_flag(music_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(music_card_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Top clickable header opens full Music app */
    lv_obj_t *m_hdr = music_header_ = lv_obj_create(music_card_);
    lv_obj_remove_style_all(m_hdr);
    lv_obj_set_size(m_hdr, 248, 81);
    lv_obj_set_pos(m_hdr, 0, 0);
    lv_obj_add_flag(m_hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(m_hdr, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(m_hdr, [](lv_event_t *event) {
        const auto snap = media::MusicSession::get_instance().snapshot(false);
        const bool open_ne = snap.source == media::MusicSource::Netease ||
            (snap.source == media::MusicSource::None &&
             watch_config::get().default_music_app == watch_config::MusicApp::Netease);
        Display::get_instance().reveal_action(event, open_ne ? DisplayAction::OpenNetease : DisplayAction::OpenMusic);
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    /* Shared music icon for each playback source. */
    music_disc_ = lv_obj_create(m_hdr);
    lv_obj_remove_style_all(music_disc_);
    lv_obj_set_size(music_disc_, 31, 31);
    lv_obj_set_style_radius(music_disc_, 9, 0);
    lv_obj_set_style_bg_opa(music_disc_, LV_OPA_COVER, 0);
    lv_obj_set_pos(music_disc_, 15, 16);
    lv_obj_remove_flag(music_disc_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(music_disc_, LV_OBJ_FLAG_SCROLLABLE);
    music_disc_ico_ = lv_label_create(music_disc_);
    lv_obj_set_style_text_font(music_disc_ico_, &font_icons, 0);
    lv_obj_set_style_text_color(music_disc_ico_, lv_color_white(), 0);
    lv_label_set_text(music_disc_ico_, WI_MUSIC);
    lv_obj_center(music_disc_ico_);

    music_title_ = lv_label_create(m_hdr);
    lv_obj_set_style_text_font(music_title_, &font_ui_20, 0);
    lv_obj_set_width(music_title_, 162);
    lv_label_set_long_mode(music_title_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(music_title_, "音乐");
    lv_obj_set_pos(music_title_, 55, 30);

    music_sub_ = lv_label_create(m_hdr);
    lv_obj_set_style_text_font(music_sub_, &font_ui_14, 0);
    lv_obj_set_width(music_sub_, 162);
    lv_label_set_long_mode(music_sub_, LV_LABEL_LONG_DOT);
    lv_label_set_text(music_sub_, "音乐");
    lv_obj_set_pos(music_sub_, 55, 11);

    music_lyric_ = watch_ui::create_lyric_line(m_hdr, 218, &font_ui_14);
    lv_obj_set_pos(music_lyric_, 15, 60);
    lv_obj_set_ext_click_area(music_lyric_, 5);
    lv_obj_add_event_cb(music_lyric_, [](lv_event_t *event) {
        auto &display = Display::get_instance();
        display.reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [&display] {
            display.run_netease([](ScreenNetease &screen) { screen.show_current_lyrics(); });
        });
    }, LV_EVENT_SHORT_CLICKED, nullptr);

    /* Interactive Seekable Progress Bar */
    music_seek_ = lv_slider_create(music_card_);
    lv_obj_set_size(music_seek_, 218, 5);
    lv_obj_set_pos(music_seek_, 15, 137);
    lv_slider_set_range(music_seek_, 0, 1000);
    lv_slider_set_value(music_seek_, 0, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(music_seek_, 14);
    lv_obj_remove_flag(music_seek_, LV_OBJ_FLAG_SCROLL_CHAIN);

    auto seek_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
        if (!self || !self->music_seek_) return;
        const lv_event_code_t code = lv_event_get_code(e);
        if (code == LV_EVENT_INDEV_RESET || code == LV_EVENT_PRESS_LOST) {
            self->seek_dragging_.store(false, std::memory_order_release);
            return;
        }
        if (code == LV_EVENT_PRESSED) {
            const auto track = media::MusicSession::get_instance().snapshot(false);
            const auto &url = track.play_url.empty() ? track.url : track.play_url;
            // The card can still describe the previous song until its next refresh.
            const bool current = track.source != media::MusicSource::Bluetooth && track.source != media::MusicSource::None &&
                !track.buffering && url.starts_with("file://") && url == self->duration_url_ &&
                track.session_epoch == self->duration_epoch_ && self->music_duration_ms_ > 0;
            self->seek_dragging_.store(current, std::memory_order_release);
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
        if (code == LV_EVENT_RELEASED) {
            self->seek_dragging_.store(false, std::memory_order_release);
            const auto track = media::MusicSession::get_instance().snapshot(false);
            const auto &url = track.play_url.empty() ? track.url : track.play_url;
            if (dur > 0 && !track.buffering && track.source != media::MusicSource::Bluetooth &&
                track.source != media::MusicSource::None && url == self->duration_url_ &&
                track.session_epoch == self->duration_epoch_ && !watch_intercom::busy()) {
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
    lv_obj_add_event_cb(music_seek_, seek_cb, LV_EVENT_INDEV_RESET, this);

    music_cur_lbl_ = lv_label_create(music_card_);
    lv_obj_set_style_text_font(music_cur_lbl_, &font_ui_14, 0);
    lv_label_set_text(music_cur_lbl_, "00:00");
    lv_obj_set_pos(music_cur_lbl_, 15, 101);

    music_dur_lbl_ = lv_label_create(music_card_);
    lv_obj_set_style_text_font(music_dur_lbl_, &font_ui_14, 0);
    lv_label_set_text(music_dur_lbl_, "--:--");
    lv_obj_align(music_dur_lbl_, LV_ALIGN_TOP_RIGHT, -15, 101);

    /* Solid circular transport controls (42 / 48 / 42) */
    auto make_media_btn = [&](int x, int d, const char *sym, const char *cmd, lv_obj_t **lbl_out = nullptr) {
        lv_obj_t *b = lv_obj_create(music_card_);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, d, d);
        lv_obj_set_pos(b, x, 82 + (50 - d) / 2);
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
            self->dispatch_music_command(c);
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_icons, 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
        if (lbl_out) *lbl_out = l;
        return b;
    };

    music_prev_btn_ = make_media_btn(44, 40, WI_PREV, "previous");
    music_play_btn_ = make_media_btn(99, 50, WI_PAUSE, "toggle", &music_play_lbl_);
    music_next_btn_ = make_media_btn(164, 40, WI_NEXT, "next");
    lv_obj_add_flag(music_cur_lbl_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(music_dur_lbl_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_flag(music_card_, LV_OBJ_FLAG_HIDDEN);

    bottom_grab_ = watch_ui::create_grab_bar(panel_, kCloseHandleY);
    apply_theme_styles();
    compositor_.attach(root_, panel_, bg_emote_img_, watch_ui::DragAxis::Vertical);
}

void ScreenNotifications::apply_theme_styles()
{
    if (!panel_) return;
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    for (const auto &item : age_labels_) {
        char age[32];
        fmt_rel_age(age, sizeof(age), item.created_us);
        const auto text = item.prefix + age;
        if (text != lv_label_get_text(item.label)) lv_label_set_text(item.label, text.c_str());
    }
    const auto &t = watch_ui::theme();

    watch_ui::apply_screen_bg(panel_);
    watch_ui::restyle_top_pill(top_pill_, top_pill_lbl_, false);
    if (monitor_permission_) {
        lv_obj_set_style_bg_color(monitor_permission_, watch_ui::lv_col(t.surface_hi), 0);
        lv_obj_set_style_text_color(monitor_permission_label_, watch_ui::lv_col(t.text), 0);
    }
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
        lv_obj_set_style_bg_color(music_card_, watch_ui::lv_col(kNotifNeCardBg), 0);
        lv_obj_set_style_bg_opa(music_card_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(music_card_, 1, 0);
        lv_obj_set_style_border_color(music_card_, watch_ui::lv_col(kNotifNeBorder), 0);
        lv_obj_set_style_radius(music_card_, 22, 0);
    }
    lv_obj_set_style_bg_color(music_disc_, watch_ui::lv_col(kNotifNeBtnHi), 0);
    lv_obj_set_style_text_color(music_disc_ico_, watch_ui::lv_col(0xFF7187), 0);
    lv_obj_set_style_text_color(music_title_, lv_color_white(), 0);
    lv_obj_set_style_text_color(music_sub_, watch_ui::lv_col(kNotifNeSub), 0);
    lv_obj_set_style_text_color(music_lyric_, watch_ui::lv_col(kNotifNeSub), 0);
    lv_obj_set_style_text_color(music_cur_lbl_, watch_ui::lv_col(kNotifNeSub), 0);
    lv_obj_set_style_text_color(music_dur_lbl_, watch_ui::lv_col(kNotifNeSub), 0);
    watch_ui::style_seek_slider(music_seek_, kNotifNeRed);
    watch_ui::apply_circle_button(music_prev_btn_, kNotifNeBtnBg, kNotifNeBtnHi);
    watch_ui::apply_circle_button(music_next_btn_, kNotifNeBtnBg, kNotifNeBtnHi);
    watch_ui::apply_circle_button(music_play_btn_, kNotifNeRedHi, kNotifNeRed);
    lv_obj_set_style_text_color(lv_obj_get_child(music_prev_btn_, 0), lv_color_white(), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(music_next_btn_, 0), lv_color_white(), 0);
    lv_obj_set_style_text_color(music_play_lbl_, lv_color_white(), 0);
}

void ScreenNotifications::destroy_ui()
{
    applied_theme_ = 0xFFFFFFFFu;
    deferred_enter_refresh_ = false;
    compositor_.detach();
    age_labels_.clear();
    announcement_titles_.clear();
    activity_rows_.clear();
    close_announcement(false);
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    bg_emote_img_ = panel_ = top_pill_ = top_pill_lbl_ = bottom_grab_ = nullptr;
    monitor_permission_ = monitor_permission_label_ = active_monitor_duration_ = nullptr;
    empty_wrap_ = empty_box_ = empty_dot_ = empty_txt_ = list_ = nullptr;
    music_card_ = music_header_ = music_disc_ = music_disc_ico_ = music_title_ = music_sub_ = nullptr;
    music_lyric_ = nullptr;
    music_seek_ = music_cur_lbl_ = music_dur_lbl_ = nullptr;
    music_prev_btn_ = music_play_btn_ = music_next_btn_ = music_play_lbl_ = activity_box_ = dynamic_box_ = countdown_label_ = nullptr;
}

void ScreenNotifications::position_announcement(int progress)
{
    announcement_progress_ = progress;
    watch_ui::position_card_reveal(announcement_clip_, announcement_origin_, 20, progress, announcement_detail_);
    lv_obj_set_style_bg_color(announcement_clip_, lv_color_mix(watch_ui::lv_col(watch_ui::theme().bg),
                               announcement_color_, progress * 255 / 256), 0);
}

bool ScreenNotifications::close_notice_detail()
{
    if (!announcement_clip_) return false;
    close_announcement(true);
    return true;
}

void ScreenNotifications::close_announcement(bool animate)
{
    if (!announcement_clip_) return;
    if (animate) {
        if (announcement_closing_) return;
        announcement_closing_ = true;
        auto &display = Display::get_instance();
        display.lock_input_for_ms(170);
        if (watch_ui::animate_progress(announcement_clip_, this, announcement_progress_, 0, 160,
                [](lv_anim_t *a, int32_t p) {
                    static_cast<ScreenNotifications *>(lv_anim_get_user_data(a))->position_announcement(p);
                }, [](lv_anim_t *a) {
                    static_cast<ScreenNotifications *>(lv_anim_get_user_data(a))->close_announcement(false);
                })) return;
    }
    lv_obj_delete(announcement_clip_);
    announcement_clip_ = announcement_detail_ = nullptr;
    announcement_closing_ = false;
    if (is_active_) refresh_announcement_titles();
}

void ScreenNotifications::dispatch_music_command(const std::string &act)
{
    if (music_command_pending_) return;
    music_command_pending_ = true;
    ++music_status_request_;
    music_status_deadline_us_ = 0;
    if (!Display::get_instance().post_backend_task([this, act] {
            media::MusicSession::get_instance().control(act);
            if (!Display::get_instance().send_display_task([this] {
                    music_command_pending_.store(false);
                    if (is_active_.load(std::memory_order_acquire)) refresh_content();
                })) {
                music_command_pending_.store(false);
            }
        })) {
        music_command_pending_ = false;
    }
}


void ScreenNotifications::show_announcement(uint32_t id, lv_obj_t *card)
{
    if (announcement_detail_) return;
    const auto notices = watch_alarm::AlarmManager::get_instance().list_notifications();
    const auto it = std::find_if(notices.begin(), notices.end(), [id](const auto &n) { return n.id == id; });
    if (it == notices.end()) return;

    const auto &t = watch_ui::theme();
    lv_obj_get_coords(card, &announcement_origin_);
    lv_area_t viewport;
    lv_obj_get_content_coords(list_, &viewport);
    auto &origin = announcement_origin_;
    origin.x1 = std::max(origin.x1, viewport.x1);
    origin.y1 = std::max(origin.y1, viewport.y1);
    origin.x2 = std::min(origin.x2, viewport.x2);
    origin.y2 = std::min(origin.y2, viewport.y2);
    if (origin.x2 < origin.x1 || origin.y2 < origin.y1) return;
    announcement_color_ = lv_obj_get_style_bg_color(card, LV_PART_MAIN);
    announcement_clip_ = lv_obj_create(root_);
    lv_obj_remove_style_all(announcement_clip_);
    lv_obj_set_style_bg_opa(announcement_clip_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(announcement_clip_, LV_OBJ_FLAG_SCROLLABLE);
    announcement_detail_ = lv_obj_create(announcement_clip_);
    auto *detail = announcement_detail_;
    lv_obj_remove_style_all(detail);
    lv_obj_set_size(detail, 360, 360);
    lv_obj_add_flag(detail, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(detail, LV_OBJ_FLAG_SCROLLABLE);

    auto *back = watch_ui::create_solid_pill(detail, "返回通知", t.surface_hi, t.text, 120, 38);
    lv_obj_align(back, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_add_event_cb(back, [](lv_event_t *e) {
        if (Display::get_instance().is_click_allowed()) {
            static_cast<ScreenNotifications *>(lv_event_get_user_data(e))->close_announcement(true);
        }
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
    auto *title = lv_label_create(scroll);
    lv_obj_set_width(title, 218);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, watch_ui::lv_col(t.accent), 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    std::string_view title_text = it->title;
    if (title_text.starts_with("公告：")) title_text.remove_prefix(std::string_view("公告：").size());
    lv_label_set_text(title, watch_ui::sanitize_text(std::string(title_text), &font_ui_20).c_str());

    auto *body = lv_label_create(scroll);
    lv_obj_set_width(body, 218);
    lv_obj_set_style_text_font(body, &font_ui_20, 0);
    lv_obj_set_style_text_color(body, watch_ui::lv_col(t.text), 0);
    lv_obj_set_style_text_line_space(body, 5, 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_label_set_text(body, watch_ui::sanitize_text(it->body, &font_ui_20).c_str());
    Display::get_instance().lock_input_for_ms(220);
    position_announcement(0);
    if (!watch_ui::animate_progress(announcement_clip_, this, 0, 256, 210,
            [](lv_anim_t *a, int32_t p) {
                static_cast<ScreenNotifications *>(lv_anim_get_user_data(a))->position_announcement(p);
            }, nullptr)) position_announcement(256);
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
    if ((id & kMonitorNotice) == 0) {
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(card, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            auto *row = lv_obj_get_parent(card);
            if (lv_obj_get_scroll_x(row) != 0) return;
            const auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row)));
            static_cast<ScreenNotifications *>(lv_event_get_user_data(e))->show_announcement(id, card);
        }, LV_EVENT_SHORT_CLICKED, this);
    }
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
        dismissed_music_epoch_ = music.session_epoch;
    } else {
        const auto id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row)));
        if (id & kMonitorNotice) monitor::dismiss(id & ~kMonitorNotice);
        else watch_alarm::AlarmManager::get_instance().dismiss_notification(id);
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
        if (self->notice_dismissing_ != done->var) return;
        if (done->var == self->music_card_) {
            lv_obj_add_flag(self->music_card_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_translate_x(self->music_card_, 0, 0);
            lv_obj_set_style_opa(self->music_card_, LV_OPA_COVER, 0);
        }
        self->notice_dismissing_ = nullptr;
        if (self->notice_swiping_ == done->var) self->notice_swiping_ = nullptr;
        self->schedule_rows_refresh();
    };
    lv_anim_set_completed_cb(&anim, finish);
    if (!lv_anim_start(&anim)) finish(&anim);
}

void ScreenNotifications::schedule_rows_refresh()
{
    // Rebuilding dynamic_box_ deletes the button/row whose callback is on the stack.
    last_dynamic_hash_ = 0;
    if (refresh_timer_) lv_timer_ready(refresh_timer_);
}

void ScreenNotifications::refresh_music_lyric()
{
    if (!is_active_.load(std::memory_order_acquire) || !panel_ || !music_card_ || !music_lyric_ ||
        announcement_detail_ || list_interaction_active() ||
        lv_obj_has_flag(music_card_, LV_OBJ_FLAG_HIDDEN)) return;
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    const std::string &raw_line = msnap.current_lyric.empty() ? msnap.artist : msnap.current_lyric;
    const std::string line = watch_ui::sanitize_text(raw_line, &font_ui_14);
    lv_obj_set_flag(music_lyric_, LV_OBJ_FLAG_CLICKABLE,
                    msnap.source == media::MusicSource::Netease && !msnap.current_lyric.empty());
    watch_ui::set_lyric_line(music_lyric_, line.c_str(), false,
                             msnap.current_lyric.empty() ? 0u : msnap.current_lyric_duration_ms);
}

void ScreenNotifications::refresh_content()
{
    if (!panel_ || announcement_detail_ || list_interaction_active()) return;
    const auto &t = watch_ui::theme();

    /* 1. Music Live Control Card (persists 10 minutes after pause!) */
    const auto msnap = media::MusicSession::get_instance().snapshot(false);
    const auto music_key = msnap.track_id + "\n" + msnap.url + "\n" + msnap.title;
    if (!msnap.visible_in_notifications || dismissed_music_key_ != music_key ||
            dismissed_music_epoch_ != msnap.session_epoch) {
        dismissed_music_key_.clear();
    }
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
            const char *sub = msnap.state == media::PlayStatus::Buffering ? "音乐 · 缓冲中" : "音乐";
            if (music_sub_ && std::strcmp(lv_label_get_text(music_sub_), sub) != 0) {
                lv_label_set_text(music_sub_, sub);
            }
            const std::string &raw_line = msnap.current_lyric.empty() ? msnap.artist : msnap.current_lyric;
            const std::string line = watch_ui::sanitize_text(raw_line, &font_ui_14);
            lv_obj_set_flag(music_lyric_, LV_OBJ_FLAG_CLICKABLE,
                            msnap.source == media::MusicSource::Netease && !msnap.current_lyric.empty());
            watch_ui::set_lyric_line(music_lyric_, line.c_str(), false,
                                     msnap.current_lyric.empty() ? 0u : msnap.current_lyric_duration_ms);
            const char *play_icon = is_playing ? WI_PAUSE : WI_PLAY;
            if (music_play_lbl_ && std::strcmp(lv_label_get_text(music_play_lbl_), play_icon) != 0) {
                lv_label_set_text(music_play_lbl_, play_icon);
            }
            /* Keep track duration & live elapsed progress synchronized for the seek bar */
            const std::string active_url = !msnap.play_url.empty() ? msnap.play_url : msnap.url;
            const bool can_seek = active_url.starts_with("file://") && !msnap.buffering;
            lv_obj_set_flag(music_seek_, LV_OBJ_FLAG_CLICKABLE, can_seek);
            lv_obj_set_style_bg_opa(music_seek_, can_seek ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_KNOB);
            const bool changed = active_url != duration_url_ || msnap.session_epoch != duration_epoch_;
            if (!can_seek || changed) seek_dragging_.store(false);
            if (changed) {
                duration_url_ = active_url;
                duration_epoch_ = msnap.session_epoch;
                ++music_status_request_;
                music_status_deadline_us_ = 0;
                music_duration_ms_ = msnap.duration_ms;
                duration_req_pending_ = false;
            }
            if (msnap.duration_ms > 0) {
                music_duration_ms_ = msnap.duration_ms;
            } else if (!music_duration_ms_ && !duration_req_pending_ && active_url.starts_with("file://")) {
                duration_req_pending_ = true;
                if (!GeneralServices::get_instance().read_track_duration(active_url, [this, epoch = duration_epoch_, url = active_url](uint32_t dur) {
                    if (epoch != duration_epoch_ || url != duration_url_) return;
                    duration_req_pending_ = false;
                    if (dur > 0) {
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
                        if (!media::MusicSession::get_instance().snapshot(false).buffering) {
                            update_music_progress_ui(st.elapsed_ms, est_dur);
                        }
                    });
                    if (!queued) music_status_deadline_us_ = 0;
                }
            } else {
                update_music_progress_ui(msnap.elapsed_ms, msnap.duration_ms);
            }
        } else {
            lv_obj_add_flag(music_card_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 2. Live Ongoing Activities (USB/LAN/Cloud transfer progress, music/OTA download, recording) */
    auto &am = watch_alarm::AlarmManager::get_instance();
    const auto &client = watch_cloud::CloudClient::get_instance();
    const auto cloud = client.snapshot();
    auto activities = am.list_activities();
    // A TLS handshake or two percent of a large package may exceed the
    // generic activity timeout. OTA has an explicit end state of its own.
    if (cloud.ota_stage == watch_cloud::OtaStage::Downloading ||
        cloud.ota_stage == watch_cloud::OtaStage::Verifying ||
        cloud.ota_stage == watch_cloud::OtaStage::Installing) {
        activities.insert(activities.begin(), watch_alarm::ActivityProgress{
            "ota_dl", "系统固件升级", cloud.ota_status, cloud.ota_progress});
    }
    if (activity_box_) {
        const uint32_t cur_theme = static_cast<uint32_t>(watch_ui::current_theme_id());
        bool keys_changed = (activities.size() != activity_rows_.size()) || (last_activity_theme_ != cur_theme);
        if (!keys_changed) {
            for (size_t i = 0; i < activities.size(); ++i) {
                if (activities[i].key != activity_rows_[i].key) {
                    keys_changed = true;
                    break;
                }
            }
        }
        if (keys_changed) {
            last_activity_theme_ = cur_theme;
            activity_rows_.clear();
            lv_obj_clean(activity_box_);
            for (const auto &act : activities) {
                lv_obj_t *card = lv_obj_create(activity_box_);
                lv_obj_remove_style_all(card);
                watch_ui::apply_theme_card(card, true, 18);
                lv_obj_set_size(card, 224, LV_SIZE_CONTENT);
                lv_obj_set_style_pad_hor(card, 14, 0);
                lv_obj_set_style_pad_ver(card, 10, 0);
                lv_obj_set_style_pad_row(card, 6, 0);
                lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
                lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
                if (act.key == "ota_dl") {
                    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
                    lv_obj_add_event_cb(card, [](lv_event_t *event) {
                        auto &display = Display::get_instance();
                        display.reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [&display] {
                            display.open_binding_or_update(false);
                        });
                    }, LV_EVENT_SHORT_CLICKED, nullptr);
                }

                lv_obj_t *hdr = lv_obj_create(card);
                lv_obj_remove_style_all(hdr);
                lv_obj_set_size(hdr, 196, 22);
                lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
                lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
                lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

                lv_obj_t *tl = lv_label_create(hdr);
                lv_obj_set_style_text_font(tl, &font_ui_14, 0);
                lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.accent), 0);
                lv_label_set_text(tl, "");

                lv_obj_t *pl = lv_label_create(hdr);
                lv_obj_set_style_text_font(pl, &font_ui_14, 0);
                lv_obj_set_style_text_color(pl, watch_ui::lv_col(t.text), 0);
                lv_label_set_text(pl, "");

                lv_obj_t *dl = lv_label_create(card);
                lv_obj_set_width(dl, 196);
                lv_obj_set_style_text_font(dl, &font_ui_14, 0);
                lv_obj_set_style_text_color(dl, watch_ui::lv_col(t.text_sub), 0);
                lv_label_set_long_mode(dl, LV_LABEL_LONG_DOT);
                lv_label_set_text(dl, "");

                lv_obj_t *bar = lv_bar_create(card);
                lv_obj_set_size(bar, 196, 6);
                lv_bar_set_range(bar, 0, 100);
                lv_obj_set_style_bg_color(bar, watch_ui::lv_col(t.surface), LV_PART_MAIN);
                lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
                lv_obj_set_style_radius(bar, 3, LV_PART_MAIN);
                lv_obj_set_style_bg_color(bar, watch_ui::lv_col(t.accent), LV_PART_INDICATOR);
                lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
                lv_obj_set_style_radius(bar, 3, LV_PART_INDICATOR);

                activity_rows_.push_back({act.key, card, tl, dl, pl, bar});
            }
        }
        if (activities.empty()) {
            lv_obj_add_flag(activity_box_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(activity_box_, LV_OBJ_FLAG_HIDDEN);
            for (size_t i = 0; i < activities.size() && i < activity_rows_.size(); ++i) {
                const auto &act = activities[i];
                auto &row = activity_rows_[i];
                const std::string t_txt = watch_ui::sanitize_text(act.title, &font_ui_14);
                if (row.title && std::strcmp(lv_label_get_text(row.title), t_txt.c_str()) != 0) {
                    lv_label_set_text(row.title, t_txt.c_str());
                }
                const std::string d_txt = watch_ui::sanitize_text(act.detail, &font_ui_14);
                if (row.detail && std::strcmp(lv_label_get_text(row.detail), d_txt.c_str()) != 0) {
                    lv_label_set_text(row.detail, d_txt.c_str());
                }
                char pbuf[32];
                if (act.percent >= 0 && act.speed_kbps > 0) {
                    std::snprintf(pbuf, sizeof(pbuf), "%d%% · %dKB/s", act.percent, act.speed_kbps);
                } else if (act.percent >= 0) {
                    std::snprintf(pbuf, sizeof(pbuf), "%d%%", act.percent);
                } else if (act.speed_kbps > 0) {
                    std::snprintf(pbuf, sizeof(pbuf), "%dKB/s", act.speed_kbps);
                } else {
                    std::snprintf(pbuf, sizeof(pbuf), "进行中");
                }
                if (row.pct_lbl && std::strcmp(lv_label_get_text(row.pct_lbl), pbuf) != 0) {
                    lv_label_set_text(row.pct_lbl, pbuf);
                }
                if (row.bar) {
                    if (act.percent >= 0) {
                        lv_obj_remove_flag(row.bar, LV_OBJ_FLAG_HIDDEN);
                        if (lv_bar_get_value(row.bar) != act.percent) {
                            lv_bar_set_value(row.bar, act.percent, LV_ANIM_OFF);
                        }
                    } else {
                        lv_obj_add_flag(row.bar, LV_OBJ_FLAG_HIDDEN);
                    }
                }
            }
        }
    }

    /* 3. Upcoming Alarms (<= 30 min), Active Countdown/Pomodoro, Undone Memos, and System Alerts */
    const auto upcoming = am.upcoming_alarms(watch_alarm::kUpcomingWindowMin);
    const auto alerts = am.list_notifications();
    const auto timer_st = Display::get_instance().timer_snapshot();
    const bool show_timer = (timer_st.is_countdown || timer_st.is_pomodoro) && timer_st.running && timer_st.remaining_ms > 0;
    auto &memo_mgr = watch_memo::MemoManager::get_instance();
    const size_t memo_undone = memo_mgr.undone_count();
    const auto latest_memo = memo_undone > 0 ? memo_mgr.latest_undone() : std::nullopt;
    const uint32_t doodle_unread = watch_doodle::unread_count();

    uint32_t h = 2166136261u;
    h = fnv_mix(h, static_cast<uint32_t>(watch_ui::current_theme_id()));
    h = fnv_mix(h, static_cast<uint32_t>(upcoming.size()));
    for (const auto &u : upcoming) {
        h = fnv_mix(h, u.item.id);
        h = fnv_mix(h, static_cast<uint32_t>(u.minutes_until));
        h = fnv_mix(h, u.is_snooze ? 1u : 0u);
    }
    h = fnv_mix(h, show_timer ? (timer_st.is_pomodoro ? (timer_st.is_break ? 3u : 2u) : 1u) : 0u);
    h = fnv_mix(h, memo_undone > 0 ? memo_mgr.revision() : 0u);
    h = fnv_mix(h, doodle_unread);
    h = fnv_mix(h, static_cast<uint32_t>(alerts.size()));
    for (const auto &a : alerts) {
        h = fnv_mix(h, a.id);
    }

    const bool wifi_no_internet = !web::WebConsole::current_ip().empty() &&
                                  (cloud.internet_offline || cloud.internet_checking);
    const bool xiaozhi_pending = cloud.xiaozhi_state.starts_with("pending");
    const bool monitor_allowed = client.monitoring_allowed();
    const auto monitor_records = monitor::list();
    if (monitor_permission_ && lv_obj_has_flag(monitor_permission_, LV_OBJ_FLAG_HIDDEN) == monitor_allowed) {
        lv_obj_set_flag(monitor_permission_, LV_OBJ_FLAG_HIDDEN, !monitor_allowed);
        const int list_top = monitor_allowed ? kListTopWithPermission : kListTop;
        lv_obj_set_height(list_, kListBottom - list_top);
        lv_obj_align(list_, LV_ALIGN_TOP_MID, 0, list_top);
    }
    h = fnv_mix(h, wifi_no_internet ? 1u : 0u);
    h = fnv_mix(h, cloud.internet_checking ? 1u : 0u);
    h = fnv_mix(h, xiaozhi_pending ? 1u : 0u);
    h = fnv_mix(h, cloud.ota_notice ? 1u : 0u);
    for (unsigned char c : cloud.ota_requested_version) h = fnv_mix(h, c);
    for (unsigned char c : cloud.xiaozhi_code) h = fnv_mix(h, c);
    if (cloud.ota_notice) for (unsigned char c : cloud.latest_version) h = fnv_mix(h, c);
    for (const auto &record : monitor_records) {
        h = fnv_mix(h, record.id);
        h = fnv_mix(h, static_cast<uint32_t>(record.state));
    }
    if (active_monitor_duration_ && !monitor_records.empty() && monitor_records.front().state == monitor::State::Active) {
        monitor_duration(active_monitor_duration_, monitor_records.front());
    }
    const bool has_any = wifi_no_internet || !activities.empty() || !monitor_records.empty() || xiaozhi_pending ||
        cloud.ota_notice || !cloud.ota_requested_version.empty() || show_music ||
        !upcoming.empty() || show_timer || latest_memo.has_value() || doodle_unread > 0 || !alerts.empty() || notice_dismissing_;
    if (top_pill_lbl_) {
        char hbuf[32];
        if (!activities.empty()) {
            std::snprintf(hbuf, sizeof(hbuf), "进行中 · %u", static_cast<unsigned>(activities.size()));
        } else if (!alerts.empty() || doodle_unread > 0) {
            std::snprintf(hbuf, sizeof(hbuf), "通知 · %lu",
                          static_cast<unsigned long>(alerts.size() + doodle_unread));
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
        active_monitor_duration_ = nullptr;
        lv_obj_clean(dynamic_box_);
        for (const auto &record : monitor_records) {
            const bool active = record.state == monitor::State::Active;
            auto *card = active ? lv_obj_create(dynamic_box_) : create_swipe_notice(kMonitorNotice | record.id);
            watch_ui::apply_theme_card(card, active, 18);
            lv_obj_set_size(card, 224, LV_SIZE_CONTENT);
            lv_obj_set_style_pad_all(card, 13, 0);
            lv_obj_set_style_pad_row(card, 5, 0);
            lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            const auto label = [&](const char *text, const lv_font_t *font, uint32_t color) {
                auto *item = lv_label_create(card);
                lv_obj_set_width(item, LV_PCT(100));
                lv_label_set_text(item, text);
                lv_obj_set_style_text_font(item, font, 0);
                lv_obj_set_style_text_color(item, watch_ui::lv_col(color), 0);
                return item;
            };
            label(monitor_title(record.state), &font_ui_20, active ? t.accent : t.text);
            label(("开始 " + monitor_time(record.started_at)).c_str(), &font_ui_14, t.text_sub);
            if (!active && record.ended_at) {
                label(("结束 " + monitor_time(record.ended_at)).c_str(), &font_ui_14, t.text_sub);
            }
            auto *duration = label("", &font_ui_14, t.text_sub);
            monitor_duration(duration, record);
            if (active) {
                active_monitor_duration_ = duration;
                auto *stop = watch_ui::create_solid_pill(card, "暂停监控", t.surface_hi, t.text, 112, 38);
                lv_obj_add_event_cb(stop, [](lv_event_t *) {
                    watch_cloud::CloudClient::get_instance().end_viewing("paused");
                }, LV_EVENT_SHORT_CLICKED, nullptr);
            }
        }
        if (wifi_no_internet) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, true, 20);
            lv_obj_set_size(card, 224, LV_SIZE_CONTENT);
            lv_obj_set_style_pad_hor(card, 14, 0);
            lv_obj_set_style_pad_ver(card, 11, 0);
            lv_obj_set_style_pad_row(card, 6, 0);
            lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.warn), 0);
            lv_label_set_text(tl, cloud.internet_checking ? "正在检查网络" : "外网探测超时");

            lv_obj_t *bl = lv_label_create(card);
            lv_obj_set_style_text_font(bl, &font_ui_14, 0);
            lv_obj_set_style_text_color(bl, watch_ui::lv_col(t.text_sub), 0);
            lv_obj_set_width(bl, 196);
            lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
            lv_label_set_text(bl, "Wi-Fi 已连接，暂未确认外网");

            lv_obj_t *act = lv_obj_create(card);
            lv_obj_remove_style_all(act);
            lv_obj_set_size(act, 196, 32);
            lv_obj_set_style_pad_top(act, 2, 0);
            lv_obj_set_flex_flow(act, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(act, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_remove_flag(act, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *retry_btn = watch_ui::create_solid_pill(act, cloud.internet_checking ? "" : "重新检测", t.warn, 0x111114, 94, 32);
            lv_obj_add_flag(retry_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(retry_btn, 4);
            if (cloud.internet_checking) {
                lv_obj_remove_flag(retry_btn, LV_OBJ_FLAG_CLICKABLE);
                auto *spinner = lv_spinner_create(retry_btn);
                lv_obj_set_size(spinner, 20, 20);
                lv_obj_center(spinner);
            } else {
                lv_obj_add_event_cb(retry_btn, [](lv_event_t *) {
                    if (!Display::get_instance().is_click_allowed()) return;
                    watch_cloud::CloudClient::get_instance().probe_internet_now();
                }, LV_EVENT_SHORT_CLICKED, nullptr);
            }

            lv_obj_t *wifi_btn = watch_ui::create_solid_pill(act, "网络设置", t.surface_hi, t.text, 94, 32);
            lv_obj_add_flag(wifi_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(wifi_btn, 4);
            lv_obj_add_event_cb(wifi_btn, [](lv_event_t *event) {
                Display::get_instance().reveal_action(event, DisplayAction::OpenWifiList);
            }, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        if (!cloud.ota_requested_version.empty()) {
            const auto message = "确认下载 v" + cloud.ota_requested_version;
            auto *open = watch_ui::create_solid_pill(dynamic_box_, message.c_str(), t.accent, t.accent_fg, 224, 48);
            lv_obj_add_event_cb(open, [](lv_event_t *event) {
                Display::get_instance().reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [] {
                    watch_cloud::CloudClient::get_instance().show_requested_ota();
                }, 155, Display::RevealTarget::InPlace);
            }, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        if (xiaozhi_pending) {
            const auto &theme = watch_ui::theme();
            const auto message = cloud.xiaozhi_code.empty() ? std::string("小智待绑定") :
                "小智绑定码 " + cloud.xiaozhi_code;
            auto *open = watch_ui::create_solid_pill(dynamic_box_, message.c_str(), theme.surface_hi, theme.text, 210, 48);
            lv_obj_add_event_cb(open, [](lv_event_t *event) {
                Display::get_instance().reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [] {
                    Display::get_instance().open_binding_or_update(true);
                });
            }, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        if (cloud.ota_notice) {
            const auto &theme = watch_ui::theme();
            const auto message = "更新 v" + cloud.latest_version;
            auto *open = watch_ui::create_solid_pill(dynamic_box_, message.c_str(), theme.accent, theme.accent_fg, 210, 48);
            lv_obj_add_event_cb(open, [](lv_event_t *event) {
                if (!Display::get_instance().is_click_allowed()) return;
                Display::get_instance().reveal_from(static_cast<lv_obj_t *>(lv_event_get_current_target(event)), [] {
                    Display::get_instance().open_binding_or_update(false);
                });
            }, LV_EVENT_SHORT_CLICKED, nullptr);
            auto *ignore = watch_ui::create_solid_pill(dynamic_box_, "忽略此版本", theme.surface_hi, theme.text, 210, 48);
            lv_obj_add_event_cb(ignore, [](lv_event_t *event) {
                if (!Display::get_instance().is_click_allowed()) return;
                watch_cloud::CloudClient::get_instance().ignore_ota_notice();
                static_cast<ScreenNotifications *>(lv_event_get_user_data(event))->schedule_rows_refresh();
            }, LV_EVENT_SHORT_CLICKED, this);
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
                    self->schedule_rows_refresh();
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

                lv_obj_t *bar = watch_ui::create_accent_stripe(card, 38, t.accent, -10);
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
                    self->schedule_rows_refresh();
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
            lv_obj_add_event_cb(card, [](lv_event_t *event) {
                Display::get_instance().reveal_action(event, DisplayAction::OpenAlarm);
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
            lv_obj_add_event_cb(card, [](lv_event_t *event) {
                Display::get_instance().reveal_action(event, DisplayAction::OpenTimer);
            }, LV_EVENT_CLICKED, nullptr);

            const uint32_t stripe_col = (timer_st.is_pomodoro && !timer_st.is_break) ? 0xFF6B4A : t.success;
            watch_ui::create_accent_stripe(card, 32, stripe_col, 10);

            countdown_label_ = lv_label_create(card);
            lv_obj_set_style_text_font(countdown_label_, &font_ui_20, 0);
            lv_obj_set_style_text_color(countdown_label_, watch_ui::lv_col(t.text), 0);
            lv_obj_align(countdown_label_, LV_ALIGN_LEFT_MID, 24, 0);
        }

        if (doodle_unread > 0) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false, 18);
            watch_ui::apply_theme_press(card);
            lv_obj_set_size(card, 224, 62);
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(card, [](lv_event_t *event) {
                Display::get_instance().reveal_action(event, DisplayAction::OpenDoodleMail);
            }, LV_EVENT_CLICKED, nullptr);

            watch_ui::create_accent_stripe(card, 36, 0xFF4D8D, 10);

            char dbuf[40];
            std::snprintf(dbuf, sizeof(dbuf), "未读涂鸦信 · %lu封", static_cast<unsigned long>(doodle_unread));
            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(0xFF8BB6), 0);
            lv_label_set_text(tl, dbuf);
            lv_obj_set_pos(tl, 22, 10);

            lv_obj_t *bl = lv_label_create(card);
            lv_obj_set_style_text_font(bl, &font_ui_14, 0);
            lv_obj_set_style_text_color(bl, watch_ui::lv_col(t.text), 0);
            lv_label_set_text(bl, "来自云端 · 点此打开信箱");
            lv_obj_set_pos(bl, 22, 34);
        }

        if (latest_memo.has_value()) {
            lv_obj_t *card = lv_obj_create(dynamic_box_);
            lv_obj_remove_style_all(card);
            watch_ui::apply_theme_card(card, false, 18);
            watch_ui::apply_theme_press(card);
            lv_obj_set_size(card, 224, 64);
            lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_event_cb(card, [](lv_event_t *event) {
                Display::get_instance().reveal_action(event, DisplayAction::OpenMemo);
            }, LV_EVENT_CLICKED, nullptr);

            watch_ui::create_accent_stripe(card, 36, t.warn, 10);

            char mbuf[32];
            std::snprintf(mbuf, sizeof(mbuf), "待办便签 · %u条", static_cast<unsigned>(memo_undone));
            lv_obj_t *tl = lv_label_create(card);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, watch_ui::lv_col(t.warn), 0);
            lv_label_set_text(tl, mbuf);
            lv_obj_set_pos(tl, 22, 10);

            const std::string clean_txt = watch_ui::sanitize_text(latest_memo->text, &font_ui_14);
            lv_obj_t *bl = lv_label_create(card);
            lv_obj_set_style_text_font(bl, &font_ui_14, 0);
            lv_obj_set_style_text_color(bl, watch_ui::lv_col(t.text), 0);
            lv_obj_set_width(bl, 190);
            lv_label_set_long_mode(bl, LV_LABEL_LONG_DOT);
            lv_label_set_text(bl, clean_txt.c_str());
            lv_obj_set_pos(bl, 22, 34);
        }

        if (alerts.size() >= 2) {
            lv_obj_t *clr = watch_ui::create_solid_pill(dynamic_box_, "全部已读清空", t.surface_hi, t.text, 140, 36);
            lv_obj_add_flag(clr, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(clr, [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenNotifications *>(lv_event_get_user_data(e));
                watch_alarm::AlarmManager::get_instance().clear_notifications();
                if (self) self->schedule_rows_refresh();
            }, LV_EVENT_CLICKED, this);
        }
    }

    // An empty LV_SIZE_CONTENT column still consumes a row gap in LVGL.
    if (dynamic_box_) {
        lv_obj_set_flag(dynamic_box_, LV_OBJ_FLAG_HIDDEN, lv_obj_get_child_count(dynamic_box_) == 0);
    }

    if (countdown_label_) {
        const uint64_t secs = (timer_st.remaining_ms + 999ULL) / 1000ULL;
        char buf[64];
        const char *tag = timer_st.is_pomodoro ? (timer_st.is_break ? "番茄休息" : "番茄专注") : "倒计时";
        std::snprintf(buf, sizeof(buf), "%s %02llu:%02llu",
                      tag,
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
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }

    auto &display = Display::get_instance();
    const bool follow = display.is_follow_drag();
    const bool from_emote = from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    if (from_emote && list_) lv_obj_scroll_to_y(list_, 0, LV_ANIM_OFF);
    const bool slide = from_emote && display.island_app_ != DisplayAction::OpenNotifications;
    const int offset = follow ? display.follow_offset() : (slide ? -30 : 0);
    const bool fast_snap = (follow || slide) && compositor_.has_snapshot();
    if (!fast_snap) {
        if (!follow) {
            for (const auto &item : age_labels_) {
                char age[32];
                fmt_rel_age(age, sizeof(age), item.created_us);
                const auto text = item.prefix + age;
                if (text != lv_label_get_text(item.label)) lv_label_set_text(item.label, text.c_str());
            }
            watch_cloud::CloudClient::get_instance().refresh_xiaozhi_binding();
        }
        refresh_content();
    }
    deferred_enter_refresh_ = (follow || slide);
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        if (follow || slide) {
            compositor_.set_offset(offset);
        } else {
            compositor_.reset();
        }
    }
    lv_screen_load(root_);

    if (!display.set_active_source_role(Display::DrawSource::Lvgl, [this, follow, slide]() {
            if (!is_active_.load(std::memory_order_acquire)) return;
            auto &display = Display::get_instance();
            if (follow) {
                if (display.pending_touch_frame_us_ != 0) lv_obj_invalidate(root_);
            } else if (slide && !display.is_follow_drag() && !display.follow_settling_) {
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
            if (self && self->is_active_.load(std::memory_order_acquire) &&
                !Display::get_instance().is_interaction_busy()) {
                self->refresh_content();
                self->refresh_announcement_titles();
            }
        }, 1000, this);
    }
    if (follow && refresh_timer_) {
        lv_timer_pause(refresh_timer_);
    } else if (refresh_timer_) {
        lv_timer_resume(refresh_timer_);
    }
    return true;
}

bool ScreenNotifications::on_exit(const std::string &to_state, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    deferred_enter_refresh_ = false;
    if (short_drag_target_) {
        lv_anim_delete(short_drag_target_, nullptr);
        lv_obj_set_style_translate_y(short_drag_target_, 0, 0);
        short_drag_target_ = nullptr;
    }
    close_announcement(false);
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
    if (to_emote && list_ && lv_obj_get_scroll_y(list_) != 0) {
        compositor_.mark_dirty();
    }
    if (panel_) {
        lv_anim_delete(panel_, nullptr);
        if (!to_emote) {
            compositor_.reset(false);
        } else {
            compositor_.pause_live_anims();
        }
    }
    if (!to_emote) {
        show_frozen_emote(false);
        if (init_screen_) lv_screen_load(init_screen_);
    }
    return true;
}
