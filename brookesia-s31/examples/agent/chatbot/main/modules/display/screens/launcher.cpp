/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "launcher.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "esp_log.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/power/battery.hpp"

#define UI_DEBUG_SHOT 0

using namespace esp_brookesia;
using WifiHelper = service::helper::Wifi;
using BtSpeakerHelper = service::helper::BtSpeaker;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

struct Entry {
    const char *icon;
    const char *title;
    const char *subtitle;
    uint32_t tint;
    const char *action;
};

const Entry kEntries[] = {
    {WI_CHAT,     "对话", "语音交互",     watch_ui::C_BLUE,   "BackToEmote"},
    {WI_CAMERA,   "相机", "拍照与录像",   watch_ui::C_CORAL,  "OpenCamera"},
    {WI_PICTURES, "相册", "照片与录像",   0xFF8A5A,           "OpenAlbum"},
    {WI_MUSIC,    "音乐", "在线与本地",   watch_ui::C_GREEN,  "OpenMusic"},
    {WI_ALBUM,    "文件", "查看SD卡文件", 0x39BEF7,           "OpenFiles"},
    {WI_CLOCK,    "闹钟", "日程提醒",     watch_ui::C_AMBER,  "OpenAlarm"},
    {WI_TIMER,    "计时", "秒表倒计时",   watch_ui::C_AMBER,  "OpenTimer"},
    {WI_CLOUD,    "天气", "彩云实时预报", watch_ui::C_CYAN,   "OpenWeather"},
    {WI_GAME,     "2048", "益智小游戏",   watch_ui::C_BLUE,   "OpenGame"},
    {WI_SETTINGS, "设置", "主题网络蓝牙", watch_ui::C_PURPLE, "OpenSettings"},
    {WI_INFO,     "关于", "硬件电量存储", watch_ui::C_TEAL,   "OpenAbout"},
};

constexpr int kItemW = 304;
constexpr int kMaxCapsuleInset = 38;
constexpr int kCapsuleFalloff = 136;
constexpr int kItemH = 78;
constexpr int kItemGap = 10;
constexpr int kItemCount = sizeof(kEntries) / sizeof(kEntries[0]);

constexpr int capsule_inset(int center_distance)
{
    const int dist = std::min(center_distance, kCapsuleFalloff);
    const int inset = kMaxCapsuleInset * dist * dist / (kCapsuleFalloff * kCapsuleFalloff);
    return inset & ~1;
}

static_assert(capsule_inset(0) == 0 && capsule_inset(kCapsuleFalloff) == kMaxCapsuleInset);

void update_capsule_widths(lv_obj_t *list)
{
    lv_area_t viewport;
    lv_obj_get_coords(list, &viewport);
    const int32_t center_y = (viewport.y1 + viewport.y2) / 2;
    const auto count = lv_obj_get_child_count(list);
    for (uint32_t i = 0; i < count; ++i) {
        auto *slot = lv_obj_get_child(list, static_cast<int32_t>(i));
        lv_area_t area;
        lv_obj_get_coords(slot, &area);
        if (area.y2 < viewport.y1 - kItemH || area.y1 > viewport.y2 + kItemH) {
            continue;
        }
        auto *item = lv_obj_get_child(slot, 0);
        const int inset = capsule_inset(std::abs((area.y1 + area.y2) / 2 - center_y));
        if (lv_obj_get_style_transform_width(item, LV_PART_MAIN) != -inset) {
            lv_obj_set_style_transform_width(item, -inset, LV_PART_MAIN);
        }
    }
}

int32_t s_focused_index = -1;

void update_focused_item(lv_obj_t *list)
{
    lv_area_t list_area;
    lv_obj_get_coords(list, &list_area);
    const int32_t center_y = (list_area.y1 + list_area.y2) / 2;

    int32_t focused_index = -1;
    int32_t best_dist = 60;
    const auto count = lv_obj_get_child_count(list);
    for (uint32_t i = 0; i < count; ++i) {
        lv_area_t area;
        lv_obj_get_coords(lv_obj_get_child(list, static_cast<int32_t>(i)), &area);
        const int32_t dist = std::abs((area.y1 + area.y2) / 2 - center_y);
        if (dist < best_dist) {
            best_dist = dist;
            focused_index = static_cast<int32_t>(i);
        }
    }
    if (focused_index == s_focused_index) {
        return;
    }
    auto update_color = [list](int32_t index, uint32_t color) {
        if (index >= 0) {
            auto *slot = lv_obj_get_child(list, index);
            lv_obj_set_style_bg_color(lv_obj_get_child(slot, 0), lv_color_hex(color), 0);
        }
    };
    const auto &t = watch_ui::theme();
    update_color(s_focused_index, t.surface);
    update_color(focused_index, t.surface_hi);
    s_focused_index = focused_index;
}

}  // namespace

ScreenLauncher::ScreenLauncher()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher))
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();

    init_screen_ = lv_screen_active();
    BROOKESIA_CHECK_NULL_EXIT(init_screen_, "Failed to get active screen");

    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
    });
}

ScreenLauncher::~ScreenLauncher()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (clock_timer_ != nullptr) {
        lv_timer_delete(clock_timer_);
        clock_timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenLauncher::show_frozen_emote(bool show)
{
    if (bg_emote_img_ == nullptr) {
        return;
    }
    if (!show) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const uint8_t *data = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!brookesia_emote_get_frozen_frame(&data, &w, &h) || data == nullptr || w == 0 || h == 0) {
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

void ScreenLauncher::set_drag_offset(int offset)
{
    if (panel_ == nullptr) {
        return;
    }
    const int clamped = std::clamp(offset, 0, round_ui::kScreenSize);
    if (clamped != 0 && bg_emote_img_ != nullptr && lv_obj_has_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN)) {
        show_frozen_emote(true);
    }
    watch_ui::apply_round_dial_drag(panel_, bg_emote_img_, watch_ui::DragAxis::Horizontal, clamped);
}

void ScreenLauncher::settle_drag(bool commit, bool dismissing)
{
    auto &display = Display::get_instance();
    if (panel_ == nullptr || !is_active_.load(std::memory_order_acquire)) {
        display.follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int from = lv_obj_get_style_x(panel_, LV_PART_MAIN);
    const bool go_emote = dismissing ? commit : !commit;
    const int to = go_emote ? round_ui::kScreenSize : 0;
    const int distance = std::abs(to - from);
    const uint32_t duration = std::clamp(85 + distance / 4, 85, 175);
    if (go_emote) {
        show_frozen_emote(true);
    }
    display.begin_transition_sample(true, go_emote);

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
        watch_ui::apply_round_dial_drag(p, bg, watch_ui::DragAxis::Horizontal, value);
    });
    const auto complete = [](lv_anim_t *a) {
        auto *self = static_cast<ScreenLauncher *>(lv_anim_get_user_data(a));
        auto &display = Display::get_instance();
        const bool exiting = lv_obj_get_style_x(self->panel_, LV_PART_MAIN) >= round_ui::kScreenSize;
        display.end_transition_sample(true, exiting);
        watch_ui::reset_round_dial_drag(self->panel_, self->bg_emote_img_);
        if (exiting) {
            if (display.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
            lv_obj_set_x(self->panel_, 0);
        }
        self->show_frozen_emote(false);
        display.follow_settling_ = false;
        self->refresh_header();
    };
    lv_anim_set_completed_cb(&anim, complete);
    if (lv_anim_start(&anim) == nullptr) {
        lv_obj_set_x(panel_, to);
        complete(&anim);
    }
}

void ScreenLauncher::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(root_, lv_color_hex(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* Frozen Emote backdrop (child 0, shown ONLY during left/right slide transition;
       hidden once settled at x=0 so vertical list scrolling incurs zero extra overdraw!) */
    bg_emote_img_ = lv_image_create(root_);
    lv_obj_set_pos(bg_emote_img_, 0, 0);
    lv_obj_set_size(bg_emote_img_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);

    /* High-layer cover container (same architecture as ScreenControlCenter so LVGL
       translate_x works smoothly 1:1 with the finger — root screens ignore translate_x!). */
    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(panel_, lv_color_hex(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    /* Keep original Launcher layout, elevated with rotating orbital perimeter ring */
    orbital_ring_.attach(panel_, 344, 3);

    /* Subtle top watch header */
    lv_obj_t *top_bar = lv_obj_create(panel_);
    lv_obj_remove_style_all(top_bar);
    lv_obj_set_size(top_bar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top_bar, 10, 0);
    lv_obj_set_style_pad_hor(top_bar, 12, 0);
    lv_obj_set_style_pad_ver(top_bar, 2, 0);
    lv_obj_set_style_bg_color(top_bar, lv_color_hex(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(top_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(top_bar, LV_ALIGN_TOP_MID, 0, 18);
    top_bar_ = top_bar;

    time_label_ = lv_label_create(top_bar);
    lv_obj_set_style_text_font(time_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(time_label_, lv_color_hex(watch_ui::C_TEXT), 0);
    lv_label_set_text(time_label_, "00:00");

    /* Status icons only - the SSID text made the header noisy and cost an extra RPC.
       Each glyph lives in a fixed 16x16 box and is centred inside it, otherwise the two symbol
       glyphs (different ascent) sit on different baselines. */
    auto create_status_icon = [&](const char *symbol) {
        lv_obj_t *box = lv_obj_create(top_bar);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, 16, 16);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *icon = lv_label_create(box);
        lv_obj_set_style_text_font(icon, &font_icons, 0);
        lv_obj_set_style_text_color(icon, lv_color_hex(watch_ui::C_SUB), 0);
        lv_label_set_text(icon, symbol);
        lv_obj_center(icon);
        return icon;
    };

    wifi_icon_ = create_status_icon(WI_WIFI);
    bt_icon_ = create_status_icon(WI_BT);

    /* Minimalist horizontal battery icon (gray when discharging, green when charging, no text). */
    lv_obj_t *batt_wrap = lv_obj_create(top_bar);
    lv_obj_remove_style_all(batt_wrap);
    lv_obj_set_size(batt_wrap, 27, 13);
    lv_obj_remove_flag(batt_wrap, LV_OBJ_FLAG_SCROLLABLE);

    batt_body_ = lv_obj_create(batt_wrap);
    lv_obj_remove_style_all(batt_body_);
    lv_obj_set_size(batt_body_, 24, 12);
    lv_obj_set_pos(batt_body_, 0, 0);
    lv_obj_set_style_bg_opa(batt_body_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(batt_body_, 1, 0);
    lv_obj_set_style_border_color(batt_body_, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_radius(batt_body_, 3, 0);
    lv_obj_remove_flag(batt_body_, LV_OBJ_FLAG_SCROLLABLE);

    batt_fill_ = lv_obj_create(batt_body_);
    lv_obj_remove_style_all(batt_fill_);
    lv_obj_set_size(batt_fill_, 18, 8);
    lv_obj_set_pos(batt_fill_, 2, 1);
    lv_obj_set_style_bg_color(batt_fill_, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_bg_opa(batt_fill_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(batt_fill_, 1, 0);
    lv_obj_remove_flag(batt_fill_, LV_OBJ_FLAG_SCROLLABLE);

    batt_nub_ = lv_obj_create(batt_wrap);
    lv_obj_remove_style_all(batt_nub_);
    lv_obj_set_size(batt_nub_, 2, 6);
    lv_obj_set_pos(batt_nub_, 25, 3);
    lv_obj_set_style_bg_color(batt_nub_, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_bg_opa(batt_nub_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(batt_nub_, 1, 0);
    lv_obj_remove_flag(batt_nub_, LV_OBJ_FLAG_SCROLLABLE);

    /* Classic curved vertical capsule list (starts cleanly below top_bar to avoid sibling overlap overdraw) */
    lv_obj_t *list = lv_obj_create(panel_);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 360, 280);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 48);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_top(list, 24, 0);
    lv_obj_set_style_pad_bottom(list, 148, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    /* Pure 1:1 free inertial scroll — NO LV_SCROLL_SNAP_CENTER (which caused holding/pressing
       an item to violently jump/auto-scroll the list up or down). */
    lv_obj_set_scroll_snap_y(list, LV_SCROLL_SNAP_NONE);
    menu_ = list;

    s_focused_index = -1;
    for (int i = 0; i < kItemCount; ++i) {
        const auto &entry = kEntries[i];

        // The slot fixes the scroll extent. Only the capsule's drawn outline changes.
        lv_obj_t *slot = lv_obj_create(list);
        lv_obj_remove_style_all(slot);
        lv_obj_set_size(slot, kItemW, kItemH);
        lv_obj_set_pos(slot, (round_ui::kScreenSize - kItemW) / 2, i * (kItemH + kItemGap));
        lv_obj_remove_flag(slot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(slot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(slot, LV_OBJ_FLAG_SCROLL_CHAIN);

        lv_obj_t *item = lv_obj_create(slot);
        watch_ui::style_card(item, watch_ui::C_SURFACE, kItemH / 2, 0);
        lv_obj_set_style_bg_color(item, lv_color_hex(watch_ui::C_SURFACE_PRESS), LV_STATE_PRESSED);
        lv_obj_set_size(item, kItemW, kItemH);
        lv_obj_set_pos(item, 0, 0);
        lv_obj_add_flag(item, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(item, LV_OBJ_FLAG_SCROLL_CHAIN);
        /* CRITICAL: never enable SCROLL_ON_FOCUS — holding a finger on a card would focus it
           and make LVGL auto-scroll the list even when the finger is completely still! */
        lv_obj_remove_flag(item, LV_OBJ_FLAG_SCROLL_ON_FOCUS);

        /* Crisp solid vector icon badge (no alpha border blend overhead) */
        lv_obj_t *circle = lv_obj_create(item);
        lv_obj_remove_style_all(circle);
        lv_obj_set_size(circle, 50, 50);
        lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(circle, lv_color_hex(entry.tint), 0);
        lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, 0);
        lv_obj_align(circle, LV_ALIGN_LEFT_MID, 14 + kMaxCapsuleInset, 0);
        lv_obj_remove_flag(circle, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *glyph = lv_label_create(circle);
        lv_label_set_text(glyph, entry.icon);
        lv_obj_set_style_text_font(glyph, &font_icons_28, 0);
        lv_obj_set_style_text_color(glyph, lv_color_white(), 0);
        lv_obj_center(glyph);

        lv_obj_t *title = lv_label_create(item);
        lv_label_set_text(title, entry.title);
        lv_obj_set_style_text_font(title, &font_ui_20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(watch_ui::C_TEXT), 0);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 76 + kMaxCapsuleInset, -11);

        lv_obj_t *sub = lv_label_create(item);
        lv_label_set_text(sub, entry.subtitle);
        lv_obj_set_style_text_font(sub, &font_ui_14, 0);
        lv_obj_set_style_text_color(sub, lv_color_hex(watch_ui::C_SUB), 0);
        lv_obj_align(sub, LV_ALIGN_LEFT_MID, 76 + kMaxCapsuleInset, 12);

        lv_obj_t *chev = lv_label_create(item);
        lv_label_set_text(chev, WI_CHEV_R);
        lv_obj_set_style_text_font(chev, &font_icons, 0);
        lv_obj_set_style_text_color(chev, lv_color_hex(watch_ui::C_SUB), 0);
        lv_obj_set_pos(chev, kItemW - 34 - kMaxCapsuleInset, (kItemH - 20) / 2);

        lv_obj_add_event_cb(item, [](lv_event_t *event) {
            if (!Display::get_instance().is_click_allowed()) {
                return;
            }
            if (auto *input = lv_event_get_indev(event)) {
                auto *capsule = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
                lv_point_t point;
                lv_indev_get_point(input, &point);
                lv_area_t bounds;
                lv_obj_get_coords(capsule, &bounds);
                const int expansion = lv_obj_get_style_transform_width(capsule, LV_PART_MAIN);
                if (point.x < bounds.x1 - expansion || point.x > bounds.x2 + expansion) {
                    return;
                }
            }
            const auto *action = static_cast<const char *>(lv_event_get_user_data(event));
            if (action == nullptr || action[0] == '\0') {
                return;
            }
            Display::get_instance().trigger_ui_action(action);
        }, LV_EVENT_SHORT_CLICKED, const_cast<char *>(entry.action));
    }

    /* The strip must stay above the capsules: a scrolled item used to slide over the clock
       and the status icons (only visible when entering with a non-zero scroll offset). */
    if (top_bar_ != nullptr) {
        lv_obj_move_foreground(top_bar_);
    }

    lv_obj_update_layout(list);
    if (lv_obj_get_child_count(list) > 0) {
        lv_obj_scroll_to_view(lv_obj_get_child(list, 0), LV_ANIM_OFF);
    }
    update_capsule_widths(list);
    update_focused_item(list);

    lv_obj_add_event_cb(list, [](lv_event_t *event) {
        Display::get_instance().notify_scroll_activity();
        update_capsule_widths(static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_SCROLL, nullptr);

    lv_obj_add_event_cb(list, [](lv_event_t *event) {
        Display::get_instance().notify_scroll_activity();
        lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
        update_focused_item(target);
    }, LV_EVENT_SCROLL_END, nullptr);

    apply_theme_styles();
}

void ScreenLauncher::apply_theme_styles()
{
    if (!panel_) return;
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(panel_);
    orbital_ring_.restyle();
    if (top_bar_) {
        lv_obj_set_style_bg_color(top_bar_, watch_ui::lv_col(t.bg), 0);
    }
    if (time_label_) {
        lv_obj_set_style_text_color(time_label_, watch_ui::lv_col(t.text), 0);
    }
    if (menu_) {
        const uint32_t count = lv_obj_get_child_count(menu_);
        for (uint32_t i = 0; i < count; ++i) {
            lv_obj_t *slot = lv_obj_get_child(menu_, static_cast<int32_t>(i));
            if (!slot || lv_obj_get_child_count(slot) == 0) continue;
            lv_obj_t *item = lv_obj_get_child(slot, 0);
            const bool focused = (static_cast<int32_t>(i) == s_focused_index);
            lv_obj_set_style_bg_color(item, watch_ui::lv_col(focused ? t.surface_hi : t.surface), 0);
            lv_obj_set_style_bg_color(item, watch_ui::lv_col(t.surface_press), LV_STATE_PRESSED);
            lv_obj_set_style_border_width(item, t.card_border_w, 0);
            if (t.card_border_w > 0) {
                lv_obj_set_style_border_color(item, watch_ui::lv_col(t.card_border_col), 0);
            }
            if (lv_obj_get_child_count(item) >= 4) {
                lv_obj_set_style_text_color(lv_obj_get_child(item, 1), watch_ui::lv_col(t.text), 0);
                lv_obj_set_style_text_color(lv_obj_get_child(item, 2), watch_ui::lv_col(t.text_sub), 0);
                lv_obj_set_style_text_color(lv_obj_get_child(item, 3), watch_ui::lv_col(t.text_sub), 0);
            }
        }
    }
}

void ScreenLauncher::destroy_ui()
{
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    bg_emote_img_ = nullptr;
    panel_ = nullptr;
    menu_ = nullptr;
    time_label_ = nullptr;
    wifi_icon_ = nullptr;
    bt_icon_ = nullptr;
    batt_body_ = batt_fill_ = batt_nub_ = nullptr;
}

void ScreenLauncher::refresh_header()
{
    if (time_label_ != nullptr) {
        char buf[16];
        time_t now = time(nullptr);
        struct tm tm_now = {};
        localtime_r(&now, &tm_now);
        snprintf(buf, sizeof(buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
        lv_label_set_text(time_label_, buf);
    }

    if (batt_body_ != nullptr && batt_fill_ != nullptr && batt_nub_ != nullptr) {
        const auto batt = battery::get();
        const int pct = batt.valid ? std::clamp(batt.percent, 0, 100) : 50;
        /* Minimalist watch style: neutral gray when discharging, green when charging, coral if <=15% */
        const uint32_t c = (batt.valid && batt.charging) ? 0x30D158
                         : ((batt.valid && pct <= 15) ? 0xFF453A : 0x8E8E93);
        const int fill_w = std::max(2, (pct * 18 + 50) / 100);
        lv_obj_set_width(batt_fill_, fill_w);
        lv_obj_set_style_border_color(batt_body_, lv_color_hex(c), 0);
        lv_obj_set_style_bg_color(batt_fill_, lv_color_hex(c), 0);
        lv_obj_set_style_bg_color(batt_nub_, lv_color_hex(c), 0);
    }

    if (WifiHelper::is_available()) {
        WifiHelper::call_function_async(WifiHelper::FunctionId::GetGeneralState,
        [this](service::FunctionResult && res) {
            bool connected = false;
            if (res.success && res.has_data()) {
                connected = (res.get_data<std::string>() == "Connected");
            }
            if (!is_active_.load(std::memory_order_acquire)) {
                return;
            }
            Display::get_instance().send_display_task([this, connected]() {
                if (!is_active_.load(std::memory_order_acquire) || wifi_icon_ == nullptr) {
                    return;
                }
                wifi_connected_ = connected;
                lv_obj_set_style_text_color(
                    wifi_icon_, lv_color_hex(connected ? watch_ui::C_GREEN : watch_ui::C_SUB), 0
                );
            });
        });
    }

    if (BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::GetState,
        [this](service::FunctionResult && res) {
            bool connected = false;
            if (res.success && res.has_data()) {
                BtSpeakerHelper::State st{};
                if (BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::object>(), st)) {
                    connected = st.is_connected;
                }
            }
            if (!is_active_.load(std::memory_order_acquire)) {
                return;
            }
            Display::get_instance().send_display_task([this, connected]() {
                if (!is_active_.load(std::memory_order_acquire) || bt_icon_ == nullptr) {
                    return;
                }
                bt_connected_ = connected;
                lv_obj_set_style_text_color(
                    bt_icon_, lv_color_hex(connected ? watch_ui::C_GREEN : watch_ui::C_SUB), 0
                );
            });
        });
    }
}

bool ScreenLauncher::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%'", get_name(), from_state, action);

    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    apply_theme_styles();

    auto &display = Display::get_instance();
    const bool follow = display.is_follow_drag();
    const bool from_emote = from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    if (panel_ != nullptr) {
        lv_anim_delete(panel_, nullptr);
        if (follow || from_emote) {
            const int offset = follow ? display.follow_offset() : 36;
            show_frozen_emote(true);
            watch_ui::apply_round_dial_drag(panel_, bg_emote_img_, watch_ui::DragAxis::Horizontal, offset);
        } else {
            /* Returning from any child app (Album/Settings/Music/etc.): never apply right-offset
             * Emote bounce! Reveal cleanly from left (-26 -> 0) matching right-swipe back physics. */
            show_frozen_emote(false);
            watch_ui::reset_round_dial_drag(panel_, bg_emote_img_);
            lv_obj_set_x(panel_, 0);
        }
    }
    lv_screen_load(root_);
    orbital_ring_.start_spin(false);
    if (!follow) {
        refresh_header();
        if (!from_emote && panel_ != nullptr) {
            watch_ui::slide_in_x(panel_, -26, 130);
        }
    }
    if (menu_ != nullptr) {
        lv_obj_update_layout(menu_);
        const int32_t target_y = from_emote ? 0 : std::max<int32_t>(0, saved_scroll_y_);
        lv_obj_scroll_to_y(menu_, target_y, LV_ANIM_OFF);
        update_capsule_widths(menu_);
        update_focused_item(menu_);
    }

    if (!display.set_active_source_role(Display::DrawSource::Lvgl, [this, follow, from_emote]() {
            if (!is_active_.load(std::memory_order_acquire)) {
                return;
            }
            auto &display = Display::get_instance();
            if (follow) {
                if (display.pending_touch_frame_us_ != 0) {
                    lv_obj_invalidate(root_);
                }
            } else if (from_emote && !display.is_follow_drag() && !display.follow_settling_) {
                settle_drag(true);
            }
        })) {
        display.follow_active_.store(false, std::memory_order_release);
        display.follow_settling_ = false;
        display.pending_touch_frame_us_ = 0;
        return false;
    }

    if (clock_timer_ == nullptr) {
        clock_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenLauncher *>(lv_timer_get_user_data(t));
            if (self != nullptr && self->is_active_.load(std::memory_order_acquire) &&
                    Display::get_instance().is_click_allowed()) {
                self->refresh_header();
            }
        }, 5000, this);
    }

#if UI_DEBUG_SHOT
    auto *shot_timer = lv_timer_create([](lv_timer_t * timer) {
        auto *self = static_cast<ScreenLauncher *>(lv_timer_get_user_data(timer));
        if (self) {
            self->dump_screenshot();
        }
    }, 1500, this);
    lv_timer_set_repeat_count(shot_timer, 1);
#endif

    return true;
}

bool ScreenLauncher::on_exit(const std::string &to_state, const std::string &action)
{
    Display::get_instance().cancel_transition_sample(true);
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Exiting '%1%' to '%2%' with action '%3%'", get_name(), to_state, action);

    is_active_.store(false, std::memory_order_release);
    orbital_ring_.stop_spin();
    if (clock_timer_ != nullptr) {
        lv_timer_delete(clock_timer_);
        clock_timer_ = nullptr;
    }
    auto &display = Display::get_instance();
    display.follow_settling_ = false;
    const bool to_emote = to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    if (menu_ != nullptr) {
        saved_scroll_y_ = to_emote ? 0 : std::max<int32_t>(0, lv_obj_get_scroll_y(menu_));
    }
    if (panel_ != nullptr) {
        lv_anim_delete(panel_, nullptr);
        watch_ui::reset_round_dial_drag(panel_, bg_emote_img_);
        if (!to_emote) {
            lv_obj_set_x(panel_, 0);
        }
    }
    if (!to_emote) {
        show_frozen_emote(false);
        if (init_screen_ != nullptr) {
            lv_screen_load(init_screen_);
        }
    }
    return true;
}

void ScreenLauncher::dump_screenshot()
{
    dump_screen_jpeg("SHOTL");
}
