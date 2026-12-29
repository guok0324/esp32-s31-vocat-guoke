/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "alarm_weather.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "private/utils.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/weather/weather_service.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_weather_56;
extern lv_font_t font_icons;

namespace {

inline lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

constexpr uint32_t kAlarmOrange = 0xFF7A29;
constexpr uint32_t kAlarmInk = 0x160B02;

/* Weekday pill mapping: visual Mon..Sun -> struct tm::tm_wday bit (1..6, 0). */
constexpr uint8_t kDayBit[7] = {1, 2, 3, 4, 5, 6, 0};
constexpr const char *kDayName[7] = {"一", "二", "三", "四", "五", "六", "日"};

uint8_t next_repeat_preset(uint8_t cur)
{
    if (cur == 0x00) return 0x7F; /* 每天 */
    if (cur == 0x7F) return 0x3E; /* 工作日 */
    if (cur == 0x3E) return 0x41; /* 周末 */
    return 0x00;                  /* 仅一次 */
}

const char *hour_roller_opts()
{
    static const char *kOpts =
        "00\n01\n02\n03\n04\n05\n06\n07\n08\n09\n10\n11\n"
        "12\n13\n14\n15\n16\n17\n18\n19\n20\n21\n22\n23";
    return kOpts;
}

const char *min_roller_opts()
{
    static const char *kOpts =
        "00\n01\n02\n03\n04\n05\n06\n07\n08\n09\n"
        "10\n11\n12\n13\n14\n15\n16\n17\n18\n19\n"
        "20\n21\n22\n23\n24\n25\n26\n27\n28\n29\n"
        "30\n31\n32\n33\n34\n35\n36\n37\n38\n39\n"
        "40\n41\n42\n43\n44\n45\n46\n47\n48\n49\n"
        "50\n51\n52\n53\n54\n55\n56\n57\n58\n59";
    return kOpts;
}

void style_chrono_roller(lv_obj_t *r)
{
    const auto &t = watch_ui::theme();
    lv_obj_set_style_bg_color(r, col(t.surface), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(r, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(r, 16, LV_PART_MAIN);
    lv_obj_set_style_text_font(r, &font_ui_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(r, col(t.text_sub), LV_PART_MAIN);
    lv_obj_set_style_text_line_space(r, 8, LV_PART_MAIN);

    lv_obj_set_style_bg_color(r, col(t.surface_hi), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_radius(r, 10, LV_PART_SELECTED);
    lv_obj_set_style_text_font(r, &font_ui_28, LV_PART_SELECTED);
    lv_obj_set_style_text_color(r, col(t.text), LV_PART_SELECTED);
}

/* ============================================================================
 * Custom Multi-Color LVGL Vector Weather Icons (10 Distinct Scenes, 0 ROM Cost)
 * ========================================================================== */

lv_obj_t *make_part(lv_obj_t *p, int x, int y, int w, int h, int rad, uint32_t hex)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, std::max(1, w), std::max(1, h));
    lv_obj_set_style_radius(o, rad, 0);
    lv_obj_set_style_bg_color(o, col(hex), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_remove_flag(o, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    return o;
}

void draw_cloud_shape(lv_obj_t *box, int s, int ox, int oy, int cw, uint32_t hex)
{
    const int base_h = std::max(5, cw * 44 / 100);
    const int base_y = oy + cw * 30 / 100;
    make_part(box, ox, base_y, cw, base_h, base_h / 2, hex);
    const int d1 = std::max(5, cw * 52 / 100);
    make_part(box, ox + cw * 14 / 100, oy + cw * 8 / 100, d1, d1, LV_RADIUS_CIRCLE, hex);
    const int d2 = std::max(4, cw * 40 / 100);
    make_part(box, ox + cw * 48 / 100, oy + cw * 16 / 100, d2, d2, LV_RADIUS_CIRCLE, hex);
    (void)s;
}

lv_obj_t *create_weather_vector_icon(lv_obj_t *parent, const std::string &sky, int size, uint32_t mask_bg)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, size, size);
    lv_obj_remove_flag(box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    const auto sc = [&](int v) -> int { return std::max(1, (v * size + 22) / 44); };

    if (sky == "CLEAR_DAY") {
        const int r_sz = sc(22);
        make_part(box, (size - r_sz) / 2, (size - r_sz) / 2, r_sz, r_sz, LV_RADIUS_CIRCLE, 0xFBBF24);
        const int t = sc(4);
        const int len = sc(6);
        make_part(box, (size - t) / 2, sc(2), t, len, LV_RADIUS_CIRCLE, 0xFDE68A);
        make_part(box, (size - t) / 2, size - sc(2) - len, t, len, LV_RADIUS_CIRCLE, 0xFDE68A);
        make_part(box, sc(2), (size - t) / 2, len, t, LV_RADIUS_CIRCLE, 0xFDE68A);
        make_part(box, size - sc(2) - len, (size - t) / 2, len, t, LV_RADIUS_CIRCLE, 0xFDE68A);
        return box;
    }

    if (sky == "CLEAR_NIGHT") {
        const int d = sc(26);
        make_part(box, sc(8), sc(9), d, d, LV_RADIUS_CIRCLE, 0xFCD34D);
        make_part(box, sc(16), sc(6), sc(22), sc(22), LV_RADIUS_CIRCLE, mask_bg);
        const int st = sc(4);
        make_part(box, sc(32), sc(10), st, st, LV_RADIUS_CIRCLE, 0xE0F2FE);
        make_part(box, sc(28), sc(28), std::max(2, st - 1), std::max(2, st - 1), LV_RADIUS_CIRCLE, 0xBAE6FD);
        return box;
    }

    if (sky == "PARTLY_CLOUDY_DAY") {
        make_part(box, sc(20), sc(6), sc(18), sc(18), LV_RADIUS_CIRCLE, 0xFBBF24);
        draw_cloud_shape(box, size, sc(3), sc(12), sc(34), 0xF1F5F9);
        return box;
    }

    if (sky == "PARTLY_CLOUDY_NIGHT") {
        make_part(box, sc(22), sc(6), sc(15), sc(15), LV_RADIUS_CIRCLE, 0xFCD34D);
        make_part(box, sc(27), sc(4), sc(13), sc(13), LV_RADIUS_CIRCLE, mask_bg);
        draw_cloud_shape(box, size, sc(3), sc(13), sc(34), 0xCBD5E1);
        return box;
    }

    if (sky == "STORM_RAIN") {
        draw_cloud_shape(box, size, sc(4), sc(3), sc(36), 0x94A3B8);
        /* Crisp amber lightning bolt + 2 sky-blue drops */
        make_part(box, sc(19), sc(27), sc(7), sc(5), 2, 0xFACC15);
        make_part(box, sc(17), sc(31), sc(7), sc(5), 2, 0xFACC15);
        make_part(box, sc(20), sc(35), sc(4), sc(6), 2, 0xF59E0B);
        make_part(box, sc(9), sc(31), sc(3), sc(8), LV_RADIUS_CIRCLE, 0x38BDF8);
        make_part(box, sc(31), sc(31), sc(3), sc(8), LV_RADIUS_CIRCLE, 0x38BDF8);
        return box;
    }

    if (sky.find("RAIN") != std::string::npos) {
        const bool heavy = (sky.find("HEAVY") != std::string::npos);
        const bool light = (sky.find("LIGHT") != std::string::npos);
        draw_cloud_shape(box, size, sc(4), sc(4), sc(36), heavy ? 0x94A3B8 : 0xCBD5E1);
        const uint32_t drop_col = heavy ? 0x0EA5E9 : 0x38BDF8;
        const int dw = sc(3);
        const int dh = sc(heavy ? 10 : 8);
        if (light) {
            make_part(box, sc(15), sc(30), dw, dh, LV_RADIUS_CIRCLE, drop_col);
            make_part(box, sc(26), sc(32), dw, dh, LV_RADIUS_CIRCLE, drop_col);
        } else {
            make_part(box, sc(10), sc(30), dw, dh, LV_RADIUS_CIRCLE, drop_col);
            make_part(box, sc(20), sc(32), dw, dh, LV_RADIUS_CIRCLE, drop_col);
            make_part(box, sc(30), sc(30), dw, dh, LV_RADIUS_CIRCLE, drop_col);
        }
        return box;
    }

    if (sky.find("SNOW") != std::string::npos) {
        draw_cloud_shape(box, size, sc(4), sc(4), sc(36), 0xE2E8F0);
        const int f = sc(5);
        make_part(box, sc(10), sc(31), f, f, LV_RADIUS_CIRCLE, 0xFFFFFF);
        make_part(box, sc(20), sc(34), f, f, LV_RADIUS_CIRCLE, 0xE0F2FE);
        make_part(box, sc(30), sc(31), f, f, LV_RADIUS_CIRCLE, 0xFFFFFF);
        return box;
    }

    if (sky.find("HAZE") != std::string::npos || sky == "FOG" || sky == "DUST" || sky == "SAND") {
        const bool warm = (sky != "FOG");
        const uint32_t c1 = warm ? 0xFBBF24 : 0xCBD5E1;
        const uint32_t c2 = warm ? 0xD97706 : 0x94A3B8;
        const int bh = sc(5);
        make_part(box, sc(5), sc(11), sc(28), bh, LV_RADIUS_CIRCLE, c1);
        make_part(box, sc(11), sc(20), sc(28), bh, LV_RADIUS_CIRCLE, c2);
        make_part(box, sc(7), sc(29), sc(24), bh, LV_RADIUS_CIRCLE, c1);
        return box;
    }

    if (sky == "WIND") {
        const int bh = sc(4);
        make_part(box, sc(4), sc(12), sc(26), bh, LV_RADIUS_CIRCLE, 0x7DD3FC);
        make_part(box, sc(27), sc(9), sc(7), sc(7), LV_RADIUS_CIRCLE, 0x7DD3FC);
        make_part(box, sc(8), sc(21), sc(30), bh, LV_RADIUS_CIRCLE, 0xE2E8F0);
        make_part(box, sc(6), sc(30), sc(22), bh, LV_RADIUS_CIRCLE, 0x38BDF8);
        return box;
    }

    /* CLOUDY (default overcast) */
    draw_cloud_shape(box, size, sc(10), sc(6), sc(28), 0x94A3B8);
    draw_cloud_shape(box, size, sc(3), sc(13), sc(34), 0xE2E8F0);
    return box;
}

uint32_t aqi_dot_color(int aqi)
{
    if (aqi <= 50) return 0x22C55E;
    if (aqi <= 100) return 0xF59E0B;
    if (aqi <= 150) return 0xF97316;
    return 0xEF4444;
}

} // namespace

/* ============================================================================
 * ScreenAlarm (Chrono Instrument UI — Non-Wrapping Subtitle + Dual Roller Editor)
 * ========================================================================== */

ScreenAlarm::ScreenAlarm()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Alarm))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        if (root_) watch_ui::apply_screen_bg(root_);
        if (panel_) watch_ui::apply_screen_bg(panel_);
        if (ed_hour_roller_) style_chrono_roller(ed_hour_roller_);
        if (ed_min_roller_) style_chrono_roller(ed_min_roller_);
        rebuild_list();
        update_editor_ui();
    });
}

ScreenAlarm::~ScreenAlarm()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    destroy_ui();
}

void ScreenAlarm::build_ui()
{
    const auto &t = watch_ui::theme();
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, 360, 360);
    watch_ui::apply_screen_bg(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, 360, 360);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
    watch_ui::apply_screen_bg(panel_);

    /* ---------------- List View ---------------- */
    list_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_view_);
    lv_obj_set_size(list_view_, 360, 360);
    lv_obj_remove_flag(list_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(list_view_);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(t.text), 0);
    lv_label_set_text(title, "闹钟");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 26);

    list_container_ = lv_obj_create(list_view_);
    lv_obj_remove_style_all(list_container_);
    lv_obj_set_size(list_container_, 252, 198);
    lv_obj_align(list_container_, LV_ALIGN_TOP_MID, 0, 58);
    lv_obj_set_flex_flow(list_container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_container_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_container_, 8, 0);
    lv_obj_set_style_pad_bottom(list_container_, 14, 0);
    lv_obj_add_flag(list_container_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_container_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    empty_label_ = lv_label_create(list_view_);
    lv_obj_set_style_text_font(empty_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(empty_label_, col(t.text_sub), 0);
    lv_obj_set_style_text_align(empty_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(empty_label_, "暂无闹钟\n点击下方按钮新建");
    lv_obj_align(empty_label_, LV_ALIGN_CENTER, 0, -10);

    add_btn_ = watch_ui::create_solid_pill(list_view_, "+ 新建闹钟", kAlarmOrange, kAlarmInk, 148, 38, &add_lbl_);
    lv_obj_align(add_btn_, LV_ALIGN_TOP_MID, 0, 266);
    lv_obj_add_flag(add_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(add_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (self) self->open_editor(nullptr);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* ---------------- Editor View (Dual Roller + 7 Weekday Pills) ---------------- */
    editor_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(editor_view_);
    lv_obj_set_size(editor_view_, 360, 360);
    lv_obj_remove_flag(editor_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);

    ed_title_label_ = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_title_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(ed_title_label_, col(t.text), 0);
    lv_obj_set_width(ed_title_label_, 168);
    lv_obj_set_height(ed_title_label_, lv_font_get_line_height(&font_ui_20));
    lv_label_set_long_mode(ed_title_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(ed_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ed_title_label_, "设置闹钟");
    lv_obj_align(ed_title_label_, LV_ALIGN_TOP_MID, 0, 24);

    ed_hour_roller_ = lv_roller_create(editor_view_);
    lv_roller_set_options(ed_hour_roller_, hour_roller_opts(), LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(ed_hour_roller_, 3);
    lv_obj_set_size(ed_hour_roller_, 82, 112);
    lv_obj_set_pos(ed_hour_roller_, 84, 58);
    style_chrono_roller(ed_hour_roller_);
    lv_obj_add_event_cb(ed_hour_roller_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        auto *r = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        if (self && r) self->editing_.hour = static_cast<uint8_t>(lv_roller_get_selected(r) % 24);
    }, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(ed_hour_roller_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* Horological twin-dot colon between rollers */
    make_part(editor_view_, 177, 102, 6, 6, LV_RADIUS_CIRCLE, kAlarmOrange);
    make_part(editor_view_, 177, 118, 6, 6, LV_RADIUS_CIRCLE, kAlarmOrange);

    ed_min_roller_ = lv_roller_create(editor_view_);
    lv_roller_set_options(ed_min_roller_, min_roller_opts(), LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(ed_min_roller_, 3);
    lv_obj_set_size(ed_min_roller_, 82, 112);
    lv_obj_set_pos(ed_min_roller_, 194, 58);
    style_chrono_roller(ed_min_roller_);
    lv_obj_add_event_cb(ed_min_roller_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        auto *r = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        if (self && r) self->editing_.minute = static_cast<uint8_t>(lv_roller_get_selected(r) % 60);
    }, LV_EVENT_VALUE_CHANGED, this);
    lv_obj_add_event_cb(ed_min_roller_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* 7 Weekday circular toggle pills (Mon..Sun, total width 226px centered at y=180) */
    constexpr int kPillD = 28;
    constexpr int kPillGap = 5;
    constexpr int kStartX = (360 - (7 * kPillD + 6 * kPillGap)) / 2;
    for (int i = 0; i < 7; ++i) {
        lv_obj_t *b = lv_obj_create(editor_view_);
        watch_ui::style_card(b, t.surface, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(b, kPillD, kPillD);
        lv_obj_set_pos(b, kStartX + i * (kPillD + kPillGap), 180);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
            if (idx >= 0 && idx < 7) {
                self->editing_.repeat_mask ^= static_cast<uint8_t>(1u << kDayBit[idx]);
                self->update_editor_ui();
            }
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(t.text_sub), 0);
        lv_label_set_text(l, kDayName[i]);
        lv_obj_center(l);
        ed_day_btns_[i] = b;
        ed_day_lbls_[i] = l;
    }

    /* Quick repeat preset tap bar */
    lv_obj_t *rep_btn = lv_obj_create(editor_view_);
    watch_ui::style_card(rep_btn, t.surface, 14, 0);
    watch_ui::attach_press_style(rep_btn, t.surface_press);
    lv_obj_set_size(rep_btn, 184, 28);
    lv_obj_align(rep_btn, LV_ALIGN_TOP_MID, 0, 218);
    lv_obj_add_flag(rep_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(rep_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        self->editing_.repeat_mask = next_repeat_preset(self->editing_.repeat_mask);
        self->update_editor_ui();
    }, LV_EVENT_SHORT_CLICKED, this);

    ed_repeat_label_ = lv_label_create(rep_btn);
    lv_obj_set_style_text_font(ed_repeat_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(ed_repeat_label_, col(t.text_sub), 0);
    lv_obj_set_width(ed_repeat_label_, 164);
    lv_obj_set_height(ed_repeat_label_, lv_font_get_line_height(&font_ui_14));
    lv_label_set_long_mode(ed_repeat_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(ed_repeat_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ed_repeat_label_, "重复: 仅一次");
    lv_obj_center(ed_repeat_label_);

    auto make_ed_action = [&](int w, const char *txt, uint32_t bg, uint32_t fg, lv_event_cb_t cb) -> lv_obj_t * {
        lv_obj_t *b = lv_obj_create(editor_view_);
        watch_ui::style_card(b, bg, 19, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_80, LV_STATE_PRESSED);
        lv_obj_set_size(b, w, 38);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(fg), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        return b;
    };

    ed_delete_btn_ = make_ed_action(64, "删除", t.danger, 0xFFFFFF, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->editing_.id != 0) {
            watch_alarm::AlarmManager::get_instance().remove_alarm(self->editing_.id);
        }
        self->close_editor();
        self->rebuild_list();
    });

    ed_cancel_btn_ = make_ed_action(68, "取消", t.surface, t.text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (self) self->close_editor();
    });

    ed_save_btn_ = make_ed_action(74, "保存", kAlarmOrange, kAlarmInk, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->ed_hour_roller_) self->editing_.hour = static_cast<uint8_t>(lv_roller_get_selected(self->ed_hour_roller_) % 24);
        if (self->ed_min_roller_) self->editing_.minute = static_cast<uint8_t>(lv_roller_get_selected(self->ed_min_roller_) % 60);
        if (!watch_alarm::AlarmManager::get_instance().upsert_alarm(self->editing_)) {
            watch_alarm::AlarmManager::get_instance().push_notification("保存失败", "闹钟数量已满", "系统");
            return;
        }
        self->close_editor();
        self->rebuild_list();
    });
}

void ScreenAlarm::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = list_view_ = list_container_ = empty_label_ = add_btn_ = add_lbl_ = nullptr;
    editor_view_ = ed_title_label_ = ed_hour_roller_ = ed_min_roller_ = ed_repeat_label_ = nullptr;
    ed_delete_btn_ = ed_cancel_btn_ = ed_save_btn_ = nullptr;
    for (int i = 0; i < 7; ++i) {
        ed_day_btns_[i] = nullptr;
        ed_day_lbls_[i] = nullptr;
    }
}

void ScreenAlarm::rebuild_list()
{
    if (!list_container_) return;
    lv_obj_clean(list_container_);

    const auto alarms = watch_alarm::AlarmManager::get_instance().list_alarms();
    if (empty_label_) {
        if (alarms.empty()) lv_obj_remove_flag(empty_label_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(empty_label_, LV_OBJ_FLAG_HIDDEN);
    }

    const int line_h = lv_font_get_line_height(&font_ui_14);
    for (const auto &a : alarms) {
        const auto &t = watch_ui::theme();
        lv_obj_t *card = lv_obj_create(list_container_);
        lv_obj_remove_style_all(card);
        watch_ui::apply_theme_card(card, a.enabled, 18);
        watch_ui::apply_theme_press(card);
        lv_obj_set_size(card, 240, 64);
        lv_obj_add_flag(card, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(card, reinterpret_cast<void *>(static_cast<uintptr_t>(a.id)));
        lv_obj_add_event_cb(card, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
            auto *c = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !c) return;
            const uint8_t id = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(c)));
            for (const auto &item : watch_alarm::AlarmManager::get_instance().list_alarms()) {
                if (item.id == id) {
                    self->open_editor(&item);
                    break;
                }
            }
        }, LV_EVENT_SHORT_CLICKED, this);

        /* Subtle leading status dot instead of side-stripe */
        make_part(card, 12, 28, 8, 8, LV_RADIUS_CIRCLE, a.enabled ? kAlarmOrange : t.rim);

        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%02u:%02u", a.hour, a.minute);
        lv_obj_t *tl = lv_label_create(card);
        lv_obj_set_style_text_font(tl, &font_ui_28, 0);
        lv_obj_set_style_text_color(tl, col(a.enabled ? t.text : t.text_sub), 0);
        lv_label_set_text(tl, tbuf);
        lv_obj_set_pos(tl, 28, 5);

        std::string sub = watch_alarm::format_repeat_mask(a.repeat_mask);
        if (!a.label.empty() && a.label != "闹钟") {
            sub += " · " + a.label;
        }
        lv_obj_t *sl = lv_label_create(card);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(t.text_sub), 0);
        lv_obj_set_size(sl, 142, line_h);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_anim_duration(sl, 4200, 0);
        lv_label_set_text(sl, sub.c_str());
        lv_obj_set_pos(sl, 28, 39);

        lv_obj_t *sw = lv_switch_create(card);
        lv_obj_set_size(sw, 46, 26);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -12, 0);
        lv_obj_set_style_bg_color(sw, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_bg_color(sw, col(kAlarmOrange),
                                  static_cast<lv_style_selector_t>(LV_PART_INDICATOR) | LV_STATE_CHECKED);
        if (a.enabled) lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_obj_set_user_data(sw, reinterpret_cast<void *>(static_cast<uintptr_t>(a.id)));
        lv_obj_add_event_cb(sw, [](lv_event_t *e) {
            auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
            auto *s = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !s) return;
            const uint8_t id = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(s)));
            const bool en = lv_obj_has_state(s, LV_STATE_CHECKED);
            watch_alarm::AlarmManager::get_instance().set_enabled(id, en);
            self->rebuild_list();
        }, LV_EVENT_VALUE_CHANGED, this);
    }
}

void ScreenAlarm::open_editor(const watch_alarm::AlarmItem *existing)
{
    if (existing != nullptr) {
        editing_ = *existing;
    } else {
        editing_ = watch_alarm::AlarmItem{};
        time_t now = std::time(nullptr);
        struct tm tm_now{};
        localtime_r(&now, &tm_now);
        if (tm_now.tm_year + 1900 >= 2024) {
            editing_.hour = static_cast<uint8_t>(tm_now.tm_hour);
            editing_.minute = static_cast<uint8_t>((tm_now.tm_min + 5) % 60);
            if (tm_now.tm_min + 5 >= 60) {
                editing_.hour = static_cast<uint8_t>((editing_.hour + 1) % 24);
            }
        }
    }
    editor_open_ = true;
    if (ed_hour_roller_) lv_roller_set_selected(ed_hour_roller_, editing_.hour % 24, LV_ANIM_OFF);
    if (ed_min_roller_) lv_roller_set_selected(ed_min_roller_, editing_.minute % 60, LV_ANIM_OFF);
    update_editor_ui();

    /* Center bottom action buttons safely inside R_safe <= 168 */
    const bool has_del = (editing_.id != 0);
    if (ed_delete_btn_) {
        if (has_del) {
            lv_obj_remove_flag(ed_delete_btn_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(ed_delete_btn_, 72, 258);
        } else {
            lv_obj_add_flag(ed_delete_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (ed_cancel_btn_ && ed_save_btn_) {
        if (has_del) {
            lv_obj_set_size(ed_cancel_btn_, 66, 38);
            lv_obj_set_pos(ed_cancel_btn_, 144, 258);
            lv_obj_set_size(ed_save_btn_, 72, 38);
            lv_obj_set_pos(ed_save_btn_, 216, 258);
        } else {
            lv_obj_set_size(ed_cancel_btn_, 80, 38);
            lv_obj_set_pos(ed_cancel_btn_, 90, 258);
            lv_obj_set_size(ed_save_btn_, 90, 38);
            lv_obj_set_pos(ed_save_btn_, 180, 258);
        }
    }
    if (list_view_) lv_obj_add_flag(list_view_, LV_OBJ_FLAG_HIDDEN);
    if (editor_view_) {
        lv_obj_remove_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);
        watch_ui::slide_in_y(editor_view_, 14, 140);
    }
}

void ScreenAlarm::close_editor()
{
    editor_open_ = false;
    if (editor_view_) lv_obj_add_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);
    if (list_view_) lv_obj_remove_flag(list_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenAlarm::handle_back()
{
    if (editor_open_) close_editor();
}

void ScreenAlarm::update_editor_ui()
{
    const auto &t = watch_ui::theme();
    if (ed_title_label_) {
        const bool has_custom = !editing_.label.empty() && editing_.label != "闹钟";
        lv_label_set_text(ed_title_label_, has_custom ? editing_.label.c_str()
                                                      : (editing_.id ? "编辑闹钟" : "新建闹钟"));
    }
    for (int i = 0; i < 7; ++i) {
        const bool on = (editing_.repeat_mask & static_cast<uint8_t>(1u << kDayBit[i])) != 0;
        if (ed_day_btns_[i]) {
            lv_obj_set_style_bg_color(ed_day_btns_[i], col(on ? kAlarmOrange : t.surface), 0);
        }
        if (ed_day_lbls_[i]) {
            lv_obj_set_style_text_color(ed_day_lbls_[i], col(on ? kAlarmInk : t.text_sub), 0);
        }
    }
    if (ed_repeat_label_) {
        std::string r = "重复: " + watch_alarm::format_repeat_mask(editing_.repeat_mask);
        lv_label_set_text(ed_repeat_label_, r.c_str());
    }
}

bool ScreenAlarm::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (root_) watch_ui::apply_screen_bg(root_);
    if (panel_) watch_ui::apply_screen_bg(panel_);
    close_editor();
    rebuild_list();
    lv_screen_load(root_);

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
        }), false, "Failed to activate LVGL display source");
    return true;
}

bool ScreenAlarm::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    if (init_screen_) lv_screen_load(init_screen_);
    return true;
}

/* ============================================================================
 * ScreenWeather (4 Discrete Swipe-Up Sub-Pages + 10 Multi-Color Vector Icons)
 * ========================================================================== */

ScreenWeather::ScreenWeather()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Weather))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        if (root_) watch_ui::apply_screen_bg(root_);
        if (panel_) watch_ui::apply_screen_bg(panel_);
        if (city_view_) watch_ui::apply_screen_bg(city_view_);
        if (hourly_24h_view_) watch_ui::apply_screen_bg(hourly_24h_view_);
        last_rendered_update_us_ = -1;
        refresh_weather_ui();
    });
}

ScreenWeather::~ScreenWeather()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenWeather::build_ui()
{
    const auto &t = watch_ui::theme();
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, 360, 360);
    watch_ui::apply_screen_bg(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, 360, 360);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
    watch_ui::apply_screen_bg(panel_);

    /* ---------------- 4-Page Discrete Swipe-Up Container (Zero Nested Scrolls!) ---------------- */
    main_scroll_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(main_scroll_);
    lv_obj_set_size(main_scroll_, 360, 360);
    lv_obj_set_pos(main_scroll_, 0, 0);
    lv_obj_set_flex_flow(main_scroll_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(main_scroll_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(main_scroll_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_SCROLL_ONE));
    lv_obj_set_scroll_dir(main_scroll_, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(main_scroll_, LV_SCROLL_SNAP_START);
    lv_obj_set_scrollbar_mode(main_scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(main_scroll_, [](lv_event_t *e) {
        Display::get_instance().notify_scroll_activity();
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->update_page_dots();
    }, LV_EVENT_SCROLL, this);

    auto make_subpage = [&]() -> lv_obj_t * {
        lv_obj_t *p = lv_obj_create(main_scroll_);
        lv_obj_remove_style_all(p);
        lv_obj_set_size(p, 360, 360);
        lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(p, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLL_CHAIN | LV_OBJ_FLAG_SNAPPABLE));
        return p;
    };

    /* ---- Page 0: Realtime Hero ---- */
    lv_obj_t *p0 = make_subpage();

    city_pill_ = watch_ui::create_solid_pill(p0, "北京 · 切换", t.surface, t.text, 138, 28, &city_label_);
    lv_obj_align(city_pill_, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_add_flag(city_pill_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
    lv_obj_add_event_cb(city_pill_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->open_city_view(true);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Centered Hero Row: 46px Vector Weather Icon + 56px Giant Temperature */
    lv_obj_t *hero_row = lv_obj_create(p0);
    lv_obj_remove_style_all(hero_row);
    lv_obj_set_size(hero_row, LV_SIZE_CONTENT, 76);
    lv_obj_set_flex_flow(hero_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hero_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hero_row, 10, 0);
    lv_obj_remove_flag(hero_row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_add_flag(hero_row, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_align(hero_row, LV_ALIGN_TOP_MID, 0, 68);

    hero_icon_box_ = lv_obj_create(hero_row);
    lv_obj_remove_style_all(hero_icon_box_);
    lv_obj_set_size(hero_icon_box_, 48, 48);
    lv_obj_remove_flag(hero_icon_box_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    hero_temp_label_ = lv_label_create(hero_row);
    lv_obj_set_style_text_font(hero_temp_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(hero_temp_label_, col(t.text), 0);
    lv_label_set_text(hero_temp_label_, "--°");

    /* Condition + AQI badge pill */
    hero_cond_pill_ = lv_obj_create(p0);
    watch_ui::style_card(hero_cond_pill_, t.surface_hi, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(hero_cond_pill_, LV_SIZE_CONTENT, 28);
    lv_obj_set_style_pad_hor(hero_cond_pill_, 14, 0);
    lv_obj_set_style_pad_column(hero_cond_pill_, 6, 0);
    lv_obj_set_flex_flow(hero_cond_pill_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hero_cond_pill_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(hero_cond_pill_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_align(hero_cond_pill_, LV_ALIGN_TOP_MID, 0, 152);

    hero_cond_dot_ = make_part(hero_cond_pill_, 0, 0, 7, 7, LV_RADIUS_CIRCLE, t.accent);
    hero_cond_label_ = lv_label_create(hero_cond_pill_);
    lv_obj_set_style_text_font(hero_cond_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hero_cond_label_, col(t.text), 0);
    lv_label_set_text(hero_cond_label_, "彩云实况");

    hero_range_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(hero_range_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hero_range_label_, col(t.text_sub), 0);
    lv_label_set_text(hero_range_label_, "正在获取彩云天气...");
    lv_obj_align(hero_range_label_, LV_ALIGN_TOP_MID, 0, 190);

    /* Compact Twin Metric Strip (Humidity & Wind) */
    lv_obj_t *m_row = lv_obj_create(p0);
    lv_obj_remove_style_all(m_row);
    lv_obj_set_size(m_row, 224, 34);
    lv_obj_set_flex_flow(m_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(m_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(m_row, 8, 0);
    lv_obj_remove_flag(m_row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_align(m_row, LV_ALIGN_TOP_MID, 0, 222);

    auto make_mini_pill = [&](const char *txt, lv_obj_t **lbl_out) {
        lv_obj_t *c = lv_obj_create(m_row);
        watch_ui::style_card(c, t.surface, 14, 0);
        lv_obj_set_size(c, 108, 32);
        lv_obj_t *l = lv_label_create(c);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(t.text), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        *lbl_out = l;
    };
    make_mini_pill("湿度 --%", &hero_hum_label_);
    make_mini_pill("风力 --", &hero_wind_label_);

    lv_obj_t *ref_btn = lv_obj_create(p0);
    lv_obj_remove_style_all(ref_btn);
    lv_obj_set_size(ref_btn, 210, 34);
    lv_obj_align(ref_btn, LV_ALIGN_TOP_MID, 0, 270);
    lv_obj_add_flag(ref_btn, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
    lv_obj_add_event_cb(ref_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        watch_weather::WeatherService::get_instance().request_refresh(true);
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->refresh_weather_ui();
    }, LV_EVENT_SHORT_CLICKED, this);

    status_hint_label_ = lv_label_create(ref_btn);
    lv_obj_set_style_text_font(status_hint_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(status_hint_label_, col(t.text_sub), 0);
    lv_label_set_text(status_hint_label_, "上滑看逐小时 · 点击刷新");
    lv_obj_center(status_hint_label_);

    /* ---- Page 1: Hourly Forecast (5 Static Rows + Dedicated 24h Overlay Button) ---- */
    lv_obj_t *p1 = make_subpage();

    lv_obj_t *p1_t = lv_label_create(p1);
    lv_obj_set_style_text_font(p1_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p1_t, col(t.accent), 0);
    lv_label_set_text(p1_t, "逐小时预报");
    lv_obj_align(p1_t, LV_ALIGN_TOP_MID, 0, 26);

    hourly_box_ = lv_obj_create(p1);
    lv_obj_remove_style_all(hourly_box_);
    lv_obj_set_size(hourly_box_, 246, 208);
    lv_obj_align(hourly_box_, LV_ALIGN_TOP_MID, 0, 54);
    lv_obj_set_flex_flow(hourly_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hourly_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hourly_box_, 6, 0);
    lv_obj_remove_flag(hourly_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(hourly_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    hourly_more_btn_ = watch_ui::create_solid_pill(p1, "展开 24h", t.surface_hi, t.text, 122, 32, &hourly_more_lbl_);
    lv_obj_align(hourly_more_btn_, LV_ALIGN_TOP_MID, 0, 274);
    lv_obj_add_flag(hourly_more_btn_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
    lv_obj_add_event_cb(hourly_more_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->open_hourly_24h_view(true);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* ---- Page 2: Multi-Day Forecast (Static Rows) ---- */
    lv_obj_t *p2 = make_subpage();

    lv_obj_t *p2_t = lv_label_create(p2);
    lv_obj_set_style_text_font(p2_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p2_t, col(t.accent), 0);
    lv_label_set_text(p2_t, "未来逐天预报");
    lv_obj_align(p2_t, LV_ALIGN_TOP_MID, 0, 26);

    daily_box_ = lv_obj_create(p2);
    lv_obj_remove_style_all(daily_box_);
    lv_obj_set_size(daily_box_, 246, 232);
    lv_obj_align(daily_box_, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_flex_flow(daily_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(daily_box_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(daily_box_, 6, 0);
    lv_obj_remove_flag(daily_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(daily_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* ---- Page 3: Air Quality & Life Indices (Non-Scrollable Compact 2x2 + 2x2) ---- */
    lv_obj_t *p3 = make_subpage();

    lv_obj_t *p3_t = lv_label_create(p3);
    lv_obj_set_style_text_font(p3_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p3_t, col(t.accent), 0);
    lv_label_set_text(p3_t, "空气与生活指数");
    lv_obj_align(p3_t, LV_ALIGN_TOP_MID, 0, 26);

    metrics_box_ = lv_obj_create(p3);
    lv_obj_remove_style_all(metrics_box_);
    lv_obj_set_size(metrics_box_, 246, 240);
    lv_obj_align(metrics_box_, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_flex_flow(metrics_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(metrics_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(metrics_box_, 8, 0);
    lv_obj_remove_flag(metrics_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(metrics_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Right-edge subtle 4-page dots inside safe ring */
    for (int i = 0; i < 4; ++i) {
        lv_obj_t *d = lv_obj_create(panel_);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, 4, i == 0 ? 12 : 4);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, col(i == 0 ? t.accent : t.rim), 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_pos(d, 336, 152 + i * 15);
        lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
        page_dots_[i] = d;
    }

    /* ---------------- Dedicated 24h Hourly Scroll Overlay ---------------- */
    hourly_24h_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(hourly_24h_view_);
    lv_obj_set_size(hourly_24h_view_, 360, 360);
    watch_ui::apply_screen_bg(hourly_24h_view_);
    lv_obj_remove_flag(hourly_24h_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(hourly_24h_view_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *h24_t = lv_label_create(hourly_24h_view_);
    lv_obj_set_style_text_font(h24_t, &font_ui_20, 0);
    lv_obj_set_style_text_color(h24_t, col(t.text), 0);
    lv_label_set_text(h24_t, "24小时预报");
    lv_obj_align(h24_t, LV_ALIGN_TOP_MID, 0, 26);

    hourly_24h_list_ = lv_obj_create(hourly_24h_view_);
    lv_obj_remove_style_all(hourly_24h_list_);
    lv_obj_set_size(hourly_24h_list_, 248, 224);
    lv_obj_align(hourly_24h_list_, LV_ALIGN_TOP_MID, 0, 58);
    lv_obj_set_flex_flow(hourly_24h_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hourly_24h_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hourly_24h_list_, 6, 0);
    lv_obj_set_style_pad_bottom(hourly_24h_list_, 18, 0);
    lv_obj_add_flag(hourly_24h_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(hourly_24h_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(hourly_24h_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(hourly_24h_list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    lv_obj_t *h24_close = watch_ui::create_solid_pill(hourly_24h_view_, "收起", t.surface, t.text, 96, 32);
    lv_obj_align(h24_close, LV_ALIGN_TOP_MID, 0, 288);
    lv_obj_add_flag(h24_close, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(h24_close, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->open_hourly_24h_view(false);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* ---------------- City Switcher Overlay ---------------- */
    city_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(city_view_);
    lv_obj_set_size(city_view_, 360, 360);
    watch_ui::apply_screen_bg(city_view_);
    lv_obj_remove_flag(city_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(city_view_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *cv_t = lv_label_create(city_view_);
    lv_obj_set_style_text_font(cv_t, &font_ui_20, 0);
    lv_obj_set_style_text_color(cv_t, col(t.text), 0);
    lv_label_set_text(cv_t, "切换城市");
    lv_obj_align(cv_t, LV_ALIGN_TOP_MID, 0, 28);

    city_list_ = lv_obj_create(city_view_);
    lv_obj_remove_style_all(city_list_);
    lv_obj_set_size(city_list_, 248, 232);
    lv_obj_align(city_list_, LV_ALIGN_TOP_MID, 0, 66);
    lv_obj_set_flex_flow(city_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(city_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(city_list_, 8, 0);
    lv_obj_set_style_pad_bottom(city_list_, 24, 0);
    lv_obj_add_flag(city_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(city_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(city_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(city_list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);
}

void ScreenWeather::destroy_ui()
{
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = main_scroll_ = nullptr;
    for (int i = 0; i < 4; ++i) page_dots_[i] = nullptr;
    city_pill_ = city_label_ = hero_icon_box_ = hero_temp_label_ = nullptr;
    hero_cond_pill_ = hero_cond_dot_ = hero_cond_label_ = hero_range_label_ = nullptr;
    hero_hum_label_ = hero_wind_label_ = status_hint_label_ = nullptr;
    hourly_box_ = hourly_more_btn_ = hourly_more_lbl_ = daily_box_ = metrics_box_ = nullptr;
    hourly_24h_view_ = hourly_24h_list_ = city_view_ = city_list_ = nullptr;
}

void ScreenWeather::update_page_dots()
{
    if (!main_scroll_) return;
    const auto &t = watch_ui::theme();
    const int sy = static_cast<int>(lv_obj_get_scroll_y(main_scroll_));
    const int pg = std::clamp((sy + 180) / 360, 0, 3);
    int y = 152;
    for (int i = 0; i < 4; ++i) {
        if (!page_dots_[i]) continue;
        const int h = (i == pg) ? 14 : 5;
        lv_obj_set_size(page_dots_[i], 4, h);
        lv_obj_set_pos(page_dots_[i], 336, y);
        lv_obj_set_style_bg_color(page_dots_[i], col(i == pg ? t.accent : t.rim), 0);
        y += h + 6;
    }
}

bool ScreenWeather::is_subview_open() const
{
    if (city_view_open_ || hourly_24h_open_) return true;
    if (main_scroll_ && lv_obj_get_scroll_y(main_scroll_) >= 180) return true;
    return false;
}

void ScreenWeather::open_city_view(bool open)
{
    city_view_open_ = open;
    if (!city_view_) return;
    if (open) {
        watch_ui::apply_screen_bg(city_view_);
        rebuild_city_list();
        lv_obj_remove_flag(city_view_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(city_view_);
        watch_ui::slide_in_y(city_view_, 14, 140);
    } else {
        lv_obj_add_flag(city_view_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenWeather::open_hourly_24h_view(bool open)
{
    hourly_24h_open_ = open;
    if (!hourly_24h_view_) return;
    if (open) {
        watch_ui::apply_screen_bg(hourly_24h_view_);
        rebuild_hourly_24h_list();
        lv_obj_remove_flag(hourly_24h_view_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(hourly_24h_view_);
        watch_ui::slide_in_y(hourly_24h_view_, 14, 140);
    } else {
        lv_obj_add_flag(hourly_24h_view_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenWeather::handle_back()
{
    if (hourly_24h_open_) {
        open_hourly_24h_view(false);
    } else if (city_view_open_) {
        open_city_view(false);
    } else if (main_scroll_ && lv_obj_get_scroll_y(main_scroll_) >= 180) {
        lv_obj_scroll_to_y(main_scroll_, 0, LV_ANIM_ON);
    }
}

void ScreenWeather::handle_swipe_left()
{
    if (city_view_open_ || hourly_24h_open_ || !main_scroll_) return;
    const int cur_pg = std::clamp((static_cast<int>(lv_obj_get_scroll_y(main_scroll_)) + 180) / 360, 0, 3);
    const int next_pg = (cur_pg + 1) % 4;
    lv_obj_scroll_to_y(main_scroll_, next_pg * 360, LV_ANIM_ON);
}

void ScreenWeather::rebuild_hourly_24h_list()
{
    if (!hourly_24h_list_) return;
    lv_obj_clean(hourly_24h_list_);
    const auto &t = watch_ui::theme();
    const auto snap = watch_weather::WeatherService::get_instance().snapshot();
    char buf[24];
    for (size_t i = 0; i < snap.hourly.size(); ++i) {
        const auto &hp = snap.hourly[i];
        lv_obj_t *row = lv_obj_create(hourly_24h_list_);
        lv_obj_remove_style_all(row);
        watch_ui::apply_theme_card(row, i == 0, 14);
        lv_obj_set_size(row, 240, 36);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

        lv_obj_t *tl = lv_label_create(row);
        lv_obj_set_style_text_font(tl, &font_ui_14, 0);
        lv_obj_set_style_text_color(tl, col(i == 0 ? t.accent : t.text), 0);
        lv_label_set_text(tl, hp.hhmm.c_str());
        lv_obj_align(tl, LV_ALIGN_LEFT_MID, 12, 0);

        lv_obj_t *ic = create_weather_vector_icon(row, hp.skycon, 22, i == 0 ? t.surface_hi : t.surface);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 66, 0);

        const std::string cn = watch_weather::skycon_to_cn(hp.skycon);
        lv_obj_t *cl = lv_label_create(row);
        lv_obj_set_style_text_font(cl, &font_ui_14, 0);
        lv_obj_set_style_text_color(cl, col(t.text_sub), 0);
        lv_obj_set_width(cl, 84);
        lv_label_set_long_mode(cl, LV_LABEL_LONG_DOT);
        lv_label_set_text(cl, cn.c_str());
        lv_obj_align(cl, LV_ALIGN_LEFT_MID, 96, 0);

        std::snprintf(buf, sizeof(buf), "%d°", hp.temp);
        lv_obj_t *tp = lv_label_create(row);
        lv_obj_set_style_text_font(tp, &font_ui_14, 0);
        lv_obj_set_style_text_color(tp, col(t.text), 0);
        lv_label_set_text(tp, buf);
        lv_obj_align(tp, LV_ALIGN_RIGHT_MID, -12, 0);
    }
}

void ScreenWeather::rebuild_city_list()
{
    if (!city_list_) return;
    lv_obj_clean(city_list_);
    const auto &t = watch_ui::theme();
    auto &ws = watch_weather::WeatherService::get_instance();
    const auto list = ws.cities();
    const int active = ws.active_city_index();

    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const auto &c = list[i];
        const bool is_cur = (i == active);
        lv_obj_t *card = lv_obj_create(city_list_);
        lv_obj_remove_style_all(card);
        if (is_cur) {
            watch_ui::apply_solid_accent_card(card, false, 18);
        } else {
            watch_ui::apply_theme_card(card, false, 18);
            watch_ui::apply_theme_press(card);
        }
        lv_obj_set_size(card, 240, 64);
        lv_obj_add_flag(card, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(card, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(card, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
            auto *card_obj = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !card_obj) return;
            const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(card_obj)));
            watch_weather::WeatherService::get_instance().select_city(idx, true);
            self->open_city_view(false);
            if (self->main_scroll_) lv_obj_scroll_to_y(self->main_scroll_, 0, LV_ANIM_OFF);
            self->update_page_dots();
            self->last_rendered_update_us_ = -1;
            self->refresh_weather_ui();
        }, LV_EVENT_SHORT_CLICKED, this);

        const uint32_t fg = is_cur ? t.accent_fg : t.text;
        const uint32_t sub = is_cur ? t.accent_fg : t.text_sub;

        std::string title = c.name + (is_cur ? " · 当前" : "");
        lv_obj_t *nl = lv_label_create(card);
        lv_obj_set_style_text_font(nl, &font_ui_20, 0);
        lv_obj_set_style_text_color(nl, col(fg), 0);
        lv_label_set_text(nl, title.c_str());
        lv_obj_set_pos(nl, 14, 7);

        char sbuf[48];
        if (c.has_cache) {
            const std::string cn = watch_weather::skycon_to_cn(c.cached_skycon);
            std::snprintf(sbuf, sizeof(sbuf), "%s · %d~%d°", cn.c_str(), c.cached_min, c.cached_max);
        } else {
            std::snprintf(sbuf, sizeof(sbuf), "%.2f, %.2f", c.lon, c.lat);
        }
        lv_obj_t *sl = lv_label_create(card);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(sub), 0);
        lv_obj_set_style_text_opa(sl, is_cur ? LV_OPA_80 : LV_OPA_COVER, 0);
        lv_label_set_text(sl, sbuf);
        lv_obj_set_pos(sl, 14, 37);

        char tbuf[16];
        if (c.has_cache) std::snprintf(tbuf, sizeof(tbuf), "%d°", c.cached_temp);
        else std::snprintf(tbuf, sizeof(tbuf), "--°");
        lv_obj_t *tl = lv_label_create(card);
        lv_obj_set_style_text_font(tl, &font_ui_28, 0);
        lv_obj_set_style_text_color(tl, col(fg), 0);
        lv_label_set_text(tl, tbuf);
        lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -14, 0);
    }
}

void ScreenWeather::refresh_weather_ui()
{
    const auto &t = watch_ui::theme();
    const auto snap = watch_weather::WeatherService::get_instance().snapshot();
    if (snap.updated_us == last_rendered_update_us_ &&
        snap.fetching == last_rendered_fetching_ &&
        snap.city_name == last_rendered_city_) {
        return;
    }
    last_rendered_update_us_ = snap.updated_us;
    last_rendered_fetching_ = snap.fetching;
    last_rendered_city_ = snap.city_name;

    watch_ui::apply_screen_bg(root_);
    watch_ui::apply_screen_bg(panel_);
    if (city_pill_) lv_obj_set_style_bg_color(city_pill_, col(t.surface), 0);
    if (city_label_) {
        lv_obj_set_style_text_color(city_label_, col(t.text), 0);
        std::string cl = (snap.city_name.empty() ? std::string("天气") : snap.city_name) + " · 切换";
        lv_label_set_text(city_label_, cl.c_str());
    }
    if (hero_icon_box_) {
        lv_obj_clean(hero_icon_box_);
        lv_obj_t *ic = create_weather_vector_icon(hero_icon_box_, snap.valid ? snap.skycon : "PARTLY_CLOUDY_DAY", 46, t.bg);
        lv_obj_center(ic);
    }
    if (hero_temp_label_) lv_obj_set_style_text_color(hero_temp_label_, col(t.text), 0);
    if (hero_cond_pill_) lv_obj_set_style_bg_color(hero_cond_pill_, col(t.surface_hi), 0);
    if (hero_cond_label_) lv_obj_set_style_text_color(hero_cond_label_, col(t.text), 0);
    if (hero_range_label_) lv_obj_set_style_text_color(hero_range_label_, col(t.text_sub), 0);
    if (status_hint_label_) lv_obj_set_style_text_color(status_hint_label_, col(t.text_sub), 0);
    if (hourly_more_btn_) lv_obj_set_style_bg_color(hourly_more_btn_, col(t.surface_hi), 0);
    if (hourly_more_lbl_) lv_obj_set_style_text_color(hourly_more_lbl_, col(t.text), 0);

    char buf[80];
    if (snap.valid) {
        if (hero_cond_dot_) lv_obj_set_style_bg_color(hero_cond_dot_, col(aqi_dot_color(snap.aqi_chn)), 0);
        if (hero_cond_label_) {
            std::string cond = snap.skycon_cn.empty() ? watch_weather::skycon_to_cn(snap.skycon) : snap.skycon_cn;
            if (!snap.aqi_desc.empty()) cond += " · 空气" + snap.aqi_desc;
            lv_label_set_text(hero_cond_label_, cond.c_str());
        }
        if (hero_temp_label_) {
            std::snprintf(buf, sizeof(buf), "%d°", snap.temp);
            lv_label_set_text(hero_temp_label_, buf);
        }
        if (hero_range_label_) {
            std::snprintf(buf, sizeof(buf), "最高 %d° · 最低 %d° · 体感 %d°",
                          snap.max_temp, snap.min_temp, snap.apparent_temp);
            lv_label_set_text(hero_range_label_, buf);
        }
        if (hero_hum_label_) {
            std::snprintf(buf, sizeof(buf), "湿度 %d%%", snap.humidity_pct);
            lv_label_set_text(hero_hum_label_, buf);
        }
        if (hero_wind_label_) {
            std::snprintf(buf, sizeof(buf), "%s %d级",
                          snap.wind_dir_cn.empty() ? "微风" : snap.wind_dir_cn.c_str(), snap.wind_level);
            lv_label_set_text(hero_wind_label_, buf);
        }
        if (status_hint_label_) {
            lv_label_set_text(status_hint_label_, snap.fetching ? "正在更新天气..." : "上滑看逐小时 · 点击刷新");
        }
    } else {
        if (hero_cond_dot_) lv_obj_set_style_bg_color(hero_cond_dot_, col(t.accent), 0);
        if (hero_cond_label_) lv_label_set_text(hero_cond_label_, snap.fetching ? "正在更新" : "等待联网");
        if (hero_temp_label_) lv_label_set_text(hero_temp_label_, "--°");
        if (hero_range_label_) {
            lv_label_set_text(hero_range_label_, snap.fetching ? "正在获取彩云天气..."
                                                               : (snap.error.empty() ? "等待联网获取" : snap.error.c_str()));
        }
        if (hero_hum_label_) lv_label_set_text(hero_hum_label_, "湿度 --%");
        if (hero_wind_label_) lv_label_set_text(hero_wind_label_, "风力 --");
        if (status_hint_label_) lv_label_set_text(status_hint_label_, "点击重试刷新");
    }

    /* ---- Page 1: 5 Static Hourly Rows (Time + Vector Icon + Chinese Text + Temp) ---- */
    if (hourly_box_) {
        lv_obj_clean(hourly_box_);
        const size_t limit = std::min<size_t>(5, snap.hourly.size());
        for (size_t i = 0; i < limit; ++i) {
            const auto &hp = snap.hourly[i];
            lv_obj_t *row = lv_obj_create(hourly_box_);
            lv_obj_remove_style_all(row);
            watch_ui::apply_theme_card(row, i == 0, 14);
            lv_obj_set_size(row, 242, 36);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

            lv_obj_t *tl = lv_label_create(row);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, col(i == 0 ? t.accent : t.text), 0);
            lv_label_set_text(tl, hp.hhmm.c_str());
            lv_obj_align(tl, LV_ALIGN_LEFT_MID, 12, 0);

            lv_obj_t *ic = create_weather_vector_icon(row, hp.skycon, 22, i == 0 ? t.surface_hi : t.surface);
            lv_obj_align(ic, LV_ALIGN_LEFT_MID, 66, 0);

            const std::string cn = watch_weather::skycon_to_cn(hp.skycon);
            lv_obj_t *cl = lv_label_create(row);
            lv_obj_set_style_text_font(cl, &font_ui_14, 0);
            lv_obj_set_style_text_color(cl, col(t.text_sub), 0);
            lv_obj_set_width(cl, 82);
            lv_label_set_long_mode(cl, LV_LABEL_LONG_DOT);
            lv_label_set_text(cl, cn.c_str());
            lv_obj_align(cl, LV_ALIGN_LEFT_MID, 96, 0);

            std::snprintf(buf, sizeof(buf), "%d°", hp.temp);
            lv_obj_t *tp = lv_label_create(row);
            lv_obj_set_style_text_font(tp, &font_ui_14, 0);
            lv_obj_set_style_text_color(tp, col(t.text), 0);
            lv_label_set_text(tp, buf);
            lv_obj_align(tp, LV_ALIGN_RIGHT_MID, -12, 0);
        }
        if (hourly_more_btn_) {
            if (snap.hourly.size() > 5) lv_obj_remove_flag(hourly_more_btn_, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(hourly_more_btn_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* ---- Page 2: Daily Forecast (Date + Vector Icon + Chinese Text + Min/Max) ---- */
    if (daily_box_) {
        lv_obj_clean(daily_box_);
        const size_t dlim = std::min<size_t>(5, snap.daily.size());
        for (size_t i = 0; i < dlim; ++i) {
            const auto &dp = snap.daily[i];
            lv_obj_t *row = lv_obj_create(daily_box_);
            lv_obj_remove_style_all(row);
            watch_ui::apply_theme_card(row, i == 0, 14);
            lv_obj_set_size(row, 242, 40);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

            lv_obj_t *dl = lv_label_create(row);
            lv_obj_set_style_text_font(dl, &font_ui_14, 0);
            lv_obj_set_style_text_color(dl, col(i == 0 ? t.accent : t.text), 0);
            lv_label_set_text(dl, dp.date_label.c_str());
            lv_obj_align(dl, LV_ALIGN_LEFT_MID, 12, 0);

            lv_obj_t *ic = create_weather_vector_icon(row, dp.skycon, 22, i == 0 ? t.surface_hi : t.surface);
            lv_obj_align(ic, LV_ALIGN_LEFT_MID, 58, 0);

            const std::string cn = watch_weather::skycon_to_cn(dp.skycon);
            lv_obj_t *cl = lv_label_create(row);
            lv_obj_set_style_text_font(cl, &font_ui_14, 0);
            lv_obj_set_style_text_color(cl, col(t.text_sub), 0);
            lv_obj_set_width(cl, 64);
            lv_label_set_long_mode(cl, LV_LABEL_LONG_DOT);
            lv_label_set_text(cl, cn.c_str());
            lv_obj_align(cl, LV_ALIGN_LEFT_MID, 86, 0);

            std::snprintf(buf, sizeof(buf), "%d°/%d°", dp.min_temp, dp.max_temp);
            lv_obj_t *tl = lv_label_create(row);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, col(t.text), 0);
            lv_label_set_text(tl, buf);
            lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -12, 0);
        }
    }

    /* ---- Page 3: Non-Scrollable 2x2 Metrics + 2x2 Life Indices ---- */
    if (metrics_box_) {
        lv_obj_clean(metrics_box_);
        auto make_metric_row = [&](const char *k1, const std::string &v1, uint32_t c1,
                                   const char *k2, const std::string &v2, uint32_t c2) {
            lv_obj_t *r = lv_obj_create(metrics_box_);
            lv_obj_remove_style_all(r);
            lv_obj_set_size(r, 244, 54);
            lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(r, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(r, 8, 0);
            lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(r, LV_OBJ_FLAG_SCROLL_CHAIN);

            auto add_tile = [&](const char *k, const std::string &v, uint32_t accent) {
                lv_obj_t *box = lv_obj_create(r);
                watch_ui::apply_theme_card(box, false, 14);
                lv_obj_set_size(box, 118, 54);
                lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLL_CHAIN);

                lv_obj_t *kl = lv_label_create(box);
                lv_obj_set_style_text_font(kl, &font_ui_14, 0);
                lv_obj_set_style_text_color(kl, col(t.text_sub), 0);
                lv_label_set_text(kl, k);
                lv_obj_set_pos(kl, 12, 6);

                lv_obj_t *vl = lv_label_create(box);
                lv_obj_set_style_text_font(vl, &font_ui_14, 0);
                lv_obj_set_style_text_color(vl, col(accent), 0);
                lv_obj_set_width(vl, 96);
                lv_label_set_long_mode(vl, LV_LABEL_LONG_DOT);
                lv_label_set_text(vl, v.c_str());
                lv_obj_set_pos(vl, 12, 29);
            };
            add_tile(k1, v1, c1);
            add_tile(k2, v2, c2);
        };

        const std::string aqi_str = snap.valid ? (std::to_string(snap.aqi_chn) + " " + snap.aqi_desc) : "--";
        const std::string uv_str = snap.valid ? (std::to_string(snap.uv_index) + " " + snap.uv_desc) : "--";
        const std::string hum_str = snap.valid ? (std::to_string(snap.humidity_pct) + "%") : "--";
        const std::string wnd_str = snap.valid
            ? ((snap.wind_dir_cn.empty() ? std::string("风") : snap.wind_dir_cn) + " " + std::to_string(snap.wind_level) + "级")
            : "--";

        make_metric_row("空气质量", aqi_str, snap.valid ? aqi_dot_color(snap.aqi_chn) : t.accent,
                        "紫外线", uv_str, t.warn);
        make_metric_row("相对湿度", hum_str, t.accent,
                        "风向风力", wnd_str, t.text);

        /* Compact 2x2 Life Index card */
        lv_obj_t *life_card = lv_obj_create(metrics_box_);
        watch_ui::apply_theme_card(life_card, true, 16);
        lv_obj_set_size(life_card, 244, 108);
        lv_obj_remove_flag(life_card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(life_card, LV_OBJ_FLAG_SCROLL_CHAIN);

        auto add_life = [&](int col_i, int row_i, const char *k, const std::string &v) {
            const int x = 12 + col_i * 118;
            const int y = 10 + row_i * 46;
            lv_obj_t *kl = lv_label_create(life_card);
            lv_obj_set_style_text_font(kl, &font_ui_14, 0);
            lv_obj_set_style_text_color(kl, col(t.text_sub), 0);
            lv_label_set_text(kl, k);
            lv_obj_set_pos(kl, x, y);

            lv_obj_t *vl = lv_label_create(life_card);
            lv_obj_set_style_text_font(vl, &font_ui_14, 0);
            lv_obj_set_style_text_color(vl, col(t.text), 0);
            lv_obj_set_width(vl, 104);
            lv_label_set_long_mode(vl, LV_LABEL_LONG_DOT);
            lv_label_set_text(vl, (!snap.valid || v.empty()) ? "--" : v.c_str());
            lv_obj_set_pos(vl, x, y + 20);
        };
        add_life(0, 0, "穿衣指数", snap.dressing.desc);
        add_life(1, 0, "舒适度", snap.comfort.desc);
        add_life(0, 1, "感冒风险", snap.cold_risk.desc);
        add_life(1, 1, "洗车建议", snap.car_washing.desc);
    }

    if (hourly_24h_open_) {
        rebuild_hourly_24h_list();
    }
}

bool ScreenWeather::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    open_hourly_24h_view(false);
    open_city_view(false);
    if (main_scroll_) lv_obj_scroll_to_y(main_scroll_, 0, LV_ANIM_OFF);
    update_page_dots();

    watch_weather::WeatherService::get_instance().request_refresh(false);
    last_rendered_update_us_ = -1;
    refresh_weather_ui();
    lv_screen_load(root_);

    if (!refresh_timer_) {
        refresh_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenWeather *>(lv_timer_get_user_data(t));
            if (self && self->is_active_.load(std::memory_order_acquire)) {
                self->refresh_weather_ui();
            }
        }, 1200, this);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
        }), false, "Failed to activate LVGL display source");
    return true;
}

bool ScreenWeather::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    if (init_screen_) lv_screen_load(init_screen_);
    return true;
}
