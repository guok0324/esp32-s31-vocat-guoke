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
#include "ambient_bg.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_weather_56;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

inline lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

uint8_t next_repeat_preset(uint8_t cur)
{
    if (cur == 0x00) return 0x7F; /* 每天 */
    if (cur == 0x7F) return 0x3E; /* 工作日 */
    if (cur == 0x3E) return 0x41; /* 周末 */
    return 0x00;                  /* 仅一次 */
}

lv_obj_t *make_circle_icon_btn(lv_obj_t *parent, int x, int y, int d, const char *sym,
                               uint32_t bg, uint32_t fg, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_obj_create(parent);
    watch_ui::style_card(b, bg, LV_RADIUS_CIRCLE, watch_ui::blueos::C_GLASS_RIM);
    watch_ui::attach_press_style(b, watch_ui::blueos::C_GLASS_PRESS);
    lv_obj_set_size(b, d, d);
    lv_obj_set_pos(b, x, y);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, ud);

    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &font_icons, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_label_set_text(l, sym);
    lv_obj_center(l);
    return b;
}

const char *skycon_icon(const std::string &sky, uint32_t &color_out)
{
    if (sky.find("CLEAR") != std::string::npos) {
        color_out = 0xFFE066;
        return WI_DISPLAY; /* Sun */
    }
    if (sky.find("RAIN") != std::string::npos || sky.find("STORM") != std::string::npos) {
        color_out = 0xBAE6FD;
        return WI_CLOUD;
    }
    if (sky.find("SNOW") != std::string::npos) {
        color_out = 0xFFFFFF;
        return WI_CLOUD;
    }
    color_out = 0xF1F7FF;
    return WI_CLOUD;
}

std::string current_hhmm()
{
    time_t now = std::time(nullptr);
    struct tm tm_now{};
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year + 1900 < 2024) return "--:--";
    char buf[12];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    return buf;
}

} // namespace

/* ============================================================================
 * ScreenAlarm
 * ========================================================================== */

ScreenAlarm::ScreenAlarm()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Alarm))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        const auto &t = watch_ui::theme();
        if (root_) watch_ui::apply_screen_bg(root_);
        if (panel_) watch_ui::apply_screen_bg(panel_);
        orbital_ring_.restyle();
        if (add_btn_) lv_obj_set_style_bg_color(add_btn_, col(t.accent), 0);
        if (add_lbl_) lv_obj_set_style_text_color(add_lbl_, col(t.accent_fg), 0);
        rebuild_list();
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

    orbital_ring_.attach(panel_, 344, 3);

    const auto &t = watch_ui::theme();

    /* ---------------- List View (Orbital Solid Cards + Pinned CTA) ---------------- */
    list_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_view_);
    lv_obj_set_size(list_view_, 360, 360);
    lv_obj_remove_flag(list_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(list_view_);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(t.text), 0);
    lv_label_set_text(title, "闹钟");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 34);

    list_container_ = lv_obj_create(list_view_);
    lv_obj_remove_style_all(list_container_);
    lv_obj_set_size(list_container_, 248, 184);
    lv_obj_align(list_container_, LV_ALIGN_TOP_MID, 0, 68);
    lv_obj_set_flex_flow(list_container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_container_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_container_, 8, 0);
    lv_obj_set_style_pad_bottom(list_container_, 16, 0);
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
    lv_obj_align(empty_label_, LV_ALIGN_CENTER, 0, -8);

    /* Pinned solid accent CTA pill cleanly inside lower circular chord */
    add_btn_ = watch_ui::create_solid_pill(list_view_, "+ 新建闹钟", t.accent, t.accent_fg, 152, 40, &add_lbl_);
    lv_obj_align(add_btn_, LV_ALIGN_TOP_MID, 0, 260);
    lv_obj_add_flag(add_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(add_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (self) self->open_editor(nullptr);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* ---------------- Editor View (Solid Borderless Controls) ---------------- */
    editor_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(editor_view_);
    lv_obj_set_size(editor_view_, 360, 360);
    lv_obj_remove_flag(editor_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ed_title = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_title, &font_ui_20, 0);
    lv_obj_set_style_text_color(ed_title, col(t.text), 0);
    lv_label_set_text(ed_title, "设置闹钟");
    lv_obj_align(ed_title, LV_ALIGN_TOP_MID, 0, 34);

    auto make_step_btn = [&](int x, int y, const char *sym, int delta_h, int delta_m) {
        lv_obj_t *b = lv_obj_create(editor_view_);
        watch_ui::style_card(b, t.surface, 18, 0);
        watch_ui::attach_press_style(b, t.surface_press);
        lv_obj_set_size(b, 76, 36);
        lv_obj_set_pos(b, x, y);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        const intptr_t packed = (delta_h << 8) | (delta_m & 0xFF);
        lv_obj_set_user_data(b, reinterpret_cast<void *>(packed));
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const intptr_t p = reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn));
            const int8_t dh = static_cast<int8_t>(p >> 8);
            const int8_t dm = static_cast<int8_t>(p & 0xFF);
            self->editing_.hour = static_cast<uint8_t>((static_cast<int>(self->editing_.hour) + dh + 24) % 24);
            self->editing_.minute = static_cast<uint8_t>((static_cast<int>(self->editing_.minute) + dm + 60) % 60);
            self->update_editor_labels();
        }, LV_EVENT_CLICKED, this);

        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_icons, 0);
        lv_obj_set_style_text_color(l, col(t.text), 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
    };

    make_step_btn(78, 74, WI_PLUS, 1, 0);
    make_step_btn(78, 166, WI_MINUS, -1, 0);
    make_step_btn(206, 74, WI_PLUS, 0, 1);
    make_step_btn(206, 166, WI_MINUS, 0, -1);

    ed_hour_label_ = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_hour_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(ed_hour_label_, col(t.text), 0);
    lv_label_set_text(ed_hour_label_, "07");
    lv_obj_set_pos(ed_hour_label_, 98, 120);

    lv_obj_t *colon = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(colon, &font_ui_28, 0);
    lv_obj_set_style_text_color(colon, col(t.accent), 0);
    lv_label_set_text(colon, ":");
    lv_obj_align(colon, LV_ALIGN_TOP_MID, 0, 118);

    ed_min_label_ = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_min_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(ed_min_label_, col(t.text), 0);
    lv_label_set_text(ed_min_label_, "30");
    lv_obj_set_pos(ed_min_label_, 226, 120);

    lv_obj_t *rep_btn = lv_obj_create(editor_view_);
    watch_ui::style_card(rep_btn, t.surface, 18, 0);
    watch_ui::attach_press_style(rep_btn, t.surface_press);
    lv_obj_set_size(rep_btn, 186, 36);
    lv_obj_align(rep_btn, LV_ALIGN_TOP_MID, 0, 214);
    lv_obj_add_flag(rep_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(rep_btn, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        self->editing_.repeat_mask = next_repeat_preset(self->editing_.repeat_mask);
        self->update_editor_labels();
    }, LV_EVENT_SHORT_CLICKED, this);

    ed_repeat_label_ = lv_label_create(rep_btn);
    lv_obj_set_style_text_font(ed_repeat_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(ed_repeat_label_, col(t.text), 0);
    lv_label_set_text(ed_repeat_label_, "重复: 仅一次");
    lv_obj_center(ed_repeat_label_);

    auto make_ed_action = [&](int x, int w, const char *txt, uint32_t bg, uint32_t fg, lv_event_cb_t cb) -> lv_obj_t * {
        lv_obj_t *b = lv_obj_create(editor_view_);
        watch_ui::style_card(b, bg, 20, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_80, LV_STATE_PRESSED);
        lv_obj_set_size(b, w, 40);
        lv_obj_set_pos(b, x, 264);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(fg), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        return b;
    };

    ed_delete_btn_ = make_ed_action(68, 72, "删除", t.danger, 0xFFFFFF, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->editing_.id != 0) {
            watch_alarm::AlarmManager::get_instance().remove_alarm(self->editing_.id);
        }
        self->close_editor();
        self->rebuild_list();
    });

    make_ed_action(146, 68, "取消", t.surface, t.text, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (self) self->close_editor();
    });

    make_ed_action(220, 72, "保存", t.accent, t.accent_fg, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        self->editing_.enabled = true;
        watch_alarm::AlarmManager::get_instance().upsert_alarm(self->editing_);
        self->close_editor();
        self->rebuild_list();
    });
}

void ScreenAlarm::destroy_ui()
{
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = list_view_ = list_container_ = empty_label_ = add_btn_ = add_lbl_ = nullptr;
    editor_view_ = ed_hour_label_ = ed_min_label_ = ed_repeat_label_ = ed_delete_btn_ = nullptr;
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

    for (const auto &a : alarms) {
        const auto &t = watch_ui::theme();
        lv_obj_t *card = lv_obj_create(list_container_);
        lv_obj_remove_style_all(card);
        /* Solid elevated card when enabled, calm dim solid card when disabled — ZERO wireframe outline! */
        watch_ui::apply_theme_card(card, a.enabled, 18);
        watch_ui::apply_theme_press(card);
        lv_obj_set_size(card, 238, 66);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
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

        /* Sleek solid vertical accent pill bar on left edge */
        watch_ui::create_accent_stripe(card, 38, a.enabled ? t.accent : t.rim, 10);

        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%02u:%02u", a.hour, a.minute);
        lv_obj_t *tl = lv_label_create(card);
        lv_obj_set_style_text_font(tl, &font_ui_28, 0);
        lv_obj_set_style_text_color(tl, col(a.enabled ? t.text : t.text_sub), 0);
        lv_label_set_text(tl, tbuf);
        lv_obj_set_pos(tl, 22, 6);

        std::string sub = watch_alarm::format_repeat_mask(a.repeat_mask);
        if (!a.label.empty() && a.label != "闹钟") {
            sub += " · " + a.label;
        }
        lv_obj_t *sl = lv_label_create(card);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(t.text_sub), 0);
        lv_obj_set_width(sl, 140);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
        lv_label_set_text(sl, sub.c_str());
        lv_obj_set_pos(sl, 22, 41);

        lv_obj_t *sw = lv_switch_create(card);
        lv_obj_set_size(sw, 46, 26);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -12, 0);
        lv_obj_set_style_bg_color(sw, col(t.track), LV_PART_MAIN);
        lv_obj_set_style_bg_color(sw, col(t.accent),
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
    update_editor_labels();
    if (ed_delete_btn_) {
        if (editing_.id != 0) lv_obj_remove_flag(ed_delete_btn_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(ed_delete_btn_, LV_OBJ_FLAG_HIDDEN);
    }
    if (list_view_) lv_obj_add_flag(list_view_, LV_OBJ_FLAG_HIDDEN);
    if (editor_view_) lv_obj_remove_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenAlarm::close_editor()
{
    editor_open_ = false;
    if (editor_view_) lv_obj_add_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);
    if (list_view_) lv_obj_remove_flag(list_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenAlarm::handle_back()
{
    if (editor_open_) {
        close_editor();
    }
}

void ScreenAlarm::update_editor_labels()
{
    char buf[16];
    if (ed_hour_label_) {
        std::snprintf(buf, sizeof(buf), "%02u", editing_.hour);
        lv_label_set_text(ed_hour_label_, buf);
    }
    if (ed_min_label_) {
        std::snprintf(buf, sizeof(buf), "%02u", editing_.minute);
        lv_label_set_text(ed_min_label_, buf);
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
    orbital_ring_.start_spin(false);
    close_editor();
    rebuild_list();
    watch_ui::slide_in_x(panel_, 24, 140);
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
    orbital_ring_.stop_spin();
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}

/* ============================================================================
 * ScreenWeather (Full Caiyun v2.6 5-Page BlueOS Watch Weather — Photos 2-6)
 * ========================================================================== */

ScreenWeather::ScreenWeather()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Weather))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        if (root_) lv_obj_set_style_bg_color(root_, col(watch_ui::theme().weather_day), 0);
        if (city_view_) watch_ui::apply_screen_bg(city_view_);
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

    /* Signature Watch OS v4.0 rotating perimeter orbital ring */
    orbital_ring_.attach(panel_, 344, 3);

    /* ---------------- 4-Page Vertical Scroll Container ---------------- */
    main_scroll_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(main_scroll_);
    lv_obj_set_size(main_scroll_, 360, 360);
    lv_obj_set_pos(main_scroll_, 0, 0);
    lv_obj_set_flex_flow(main_scroll_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(main_scroll_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(main_scroll_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(main_scroll_, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(main_scroll_, LV_SCROLL_SNAP_START);
    lv_obj_set_scrollbar_mode(main_scroll_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(main_scroll_, [](lv_event_t *e) {
        Display::get_instance().notify_scroll_activity();
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->update_page_dots();
    }, LV_EVENT_SCROLL, this);

    /* ---- Page 0: Orbital Kinetic Realtime Hero ---- */
    lv_obj_t *p0 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p0);
    lv_obj_set_size(p0, 360, 360);
    lv_obj_remove_flag(p0, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p0, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p0, LV_OBJ_FLAG_SNAPPABLE);

    /* Top solid clickable city switcher pill (ZERO border!) */
    city_pill_ = watch_ui::create_solid_pill(p0, "北京 · 切换", t.surface, t.text, 134, 28, &city_label_);
    lv_obj_align(city_pill_, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_add_flag(city_pill_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(city_pill_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->open_city_view(true);
    }, LV_EVENT_SHORT_CLICKED, this);

    hero_cond_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(hero_cond_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hero_cond_label_, col(t.accent), 0);
    lv_label_set_text(hero_cond_label_, "彩云实况");
    lv_obj_align(hero_cond_label_, LV_ALIGN_TOP_MID, 0, 68);

    hero_temp_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(hero_temp_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(hero_temp_label_, col(t.text), 0);
    lv_label_set_text(hero_temp_label_, "--°");
    lv_obj_align(hero_temp_label_, LV_ALIGN_TOP_MID, 6, 94);

    /* Signature 5-Bar Solid Thermal Capsule Strip */
    lv_obj_t *th_wrap = lv_obj_create(p0);
    lv_obj_remove_style_all(th_wrap);
    lv_obj_set_size(th_wrap, 109, 48);
    lv_obj_align(th_wrap, LV_ALIGN_TOP_MID, 0, 178);
    lv_obj_remove_flag(th_wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(th_wrap, LV_OBJ_FLAG_SCROLLABLE);

    static constexpr int kDefH[5] = {20, 32, 46, 30, 18};
    for (int i = 0; i < 5; ++i) {
        lv_obj_t *b = lv_obj_create(th_wrap);
        lv_obj_remove_style_all(b);
        lv_obj_set_size(b, 13, kDefH[i]);
        lv_obj_set_style_radius(b, 6, 0);
        lv_obj_set_style_bg_color(b, col(i == 2 ? t.text : t.accent), 0);
        lv_obj_set_style_bg_opa(b, (i == 0 || i == 4) ? LV_OPA_50 : LV_OPA_COVER, 0);
        lv_obj_align(b, LV_ALIGN_BOTTOM_LEFT, i * 24, 0);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
        thermal_bars_[i] = b;
    }

    hero_desc_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(hero_desc_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hero_desc_label_, col(t.text_sub), 0);
    lv_label_set_text(hero_desc_label_, "正在获取彩云天气...");
    lv_obj_align(hero_desc_label_, LV_ALIGN_TOP_MID, 0, 240);

    /* Tap bottom status line to force refresh */
    lv_obj_t *ref_btn = lv_obj_create(p0);
    lv_obj_remove_style_all(ref_btn);
    lv_obj_set_size(ref_btn, 210, 34);
    lv_obj_align(ref_btn, LV_ALIGN_TOP_MID, 0, 266);
    lv_obj_add_flag(ref_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(ref_btn, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(ref_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        watch_weather::WeatherService::get_instance().request_refresh(true);
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->refresh_weather_ui();
    }, LV_EVENT_SHORT_CLICKED, this);

    status_hint_label_ = lv_label_create(ref_btn);
    lv_obj_set_style_text_font(status_hint_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(status_hint_label_, col(t.text_sub), 0);
    lv_label_set_text(status_hint_label_, "上滑 / 左滑预报 · 点击刷新");
    lv_obj_center(status_hint_label_);

    /* ---- Page 1: Hourly Forecast ---- */
    lv_obj_t *p1 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p1);
    lv_obj_set_size(p1, 360, 360);
    lv_obj_remove_flag(p1, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p1, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p1, LV_OBJ_FLAG_SNAPPABLE);

    lv_obj_t *p1_t = lv_label_create(p1);
    lv_obj_set_style_text_font(p1_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p1_t, col(t.accent), 0);
    lv_label_set_text(p1_t, "逐小时预报");
    lv_obj_align(p1_t, LV_ALIGN_TOP_MID, 0, 34);

    hourly_box_ = lv_obj_create(p1);
    lv_obj_remove_style_all(hourly_box_);
    lv_obj_set_size(hourly_box_, 244, 214);
    lv_obj_align(hourly_box_, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_flex_flow(hourly_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hourly_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hourly_box_, 7, 0);
    lv_obj_add_flag(hourly_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(hourly_box_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(hourly_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(hourly_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    hourly_more_btn_ = watch_ui::create_solid_pill(p1, "展开 24h", t.surface, t.text, 108, 32, &hourly_more_lbl_);
    lv_obj_align(hourly_more_btn_, LV_ALIGN_BOTTOM_MID, 0, -34);
    lv_obj_add_flag(hourly_more_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hourly_more_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (!self) return;
        self->hourly_expanded_ = !self->hourly_expanded_;
        self->last_rendered_update_us_ = -1;
        self->refresh_weather_ui();
    }, LV_EVENT_SHORT_CLICKED, this);

    /* ---- Page 2: Multi-Day Forecast ---- */
    lv_obj_t *p2 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p2);
    lv_obj_set_size(p2, 360, 360);
    lv_obj_remove_flag(p2, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p2, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p2, LV_OBJ_FLAG_SNAPPABLE);

    lv_obj_t *p2_t = lv_label_create(p2);
    lv_obj_set_style_text_font(p2_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p2_t, col(t.accent), 0);
    lv_label_set_text(p2_t, "未来逐天预报");
    lv_obj_align(p2_t, LV_ALIGN_TOP_MID, 0, 34);

    daily_box_ = lv_obj_create(p2);
    lv_obj_remove_style_all(daily_box_);
    lv_obj_set_size(daily_box_, 244, 224);
    lv_obj_align(daily_box_, LV_ALIGN_CENTER, 0, 10);
    lv_obj_set_flex_flow(daily_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(daily_box_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(daily_box_, 10, 0);
    lv_obj_remove_flag(daily_box_, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- Page 3: AQI / UV / Wind / Humidity & 4 Life Indices ---- */
    lv_obj_t *p3 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p3);
    lv_obj_set_size(p3, 360, 360);
    lv_obj_remove_flag(p3, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p3, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p3, LV_OBJ_FLAG_SNAPPABLE);

    lv_obj_t *p3_t = lv_label_create(p3);
    lv_obj_set_style_text_font(p3_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p3_t, col(t.accent), 0);
    lv_label_set_text(p3_t, "空气与生活指数");
    lv_obj_align(p3_t, LV_ALIGN_TOP_MID, 0, 34);

    metrics_box_ = lv_obj_create(p3);
    lv_obj_remove_style_all(metrics_box_);
    lv_obj_set_size(metrics_box_, 244, 244);
    lv_obj_align(metrics_box_, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_flex_flow(metrics_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(metrics_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(metrics_box_, 8, 0);
    lv_obj_set_style_pad_bottom(metrics_box_, 28, 0);
    lv_obj_add_flag(metrics_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(metrics_box_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(metrics_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(metrics_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Right-edge subtle page dots inside safe ring */
    for (int i = 0; i < 4; ++i) {
        lv_obj_t *d = lv_obj_create(panel_);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, 5, 5);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, col(i == 0 ? t.accent : t.rim), 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_pos(d, 330, 158 + i * 13);
        lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
        page_dots_[i] = d;
    }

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
    lv_obj_align(cv_t, LV_ALIGN_TOP_MID, 0, 36);

    city_list_ = lv_obj_create(city_view_);
    lv_obj_remove_style_all(city_list_);
    lv_obj_set_size(city_list_, 244, 224);
    lv_obj_align(city_list_, LV_ALIGN_TOP_MID, 0, 72);
    lv_obj_set_flex_flow(city_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(city_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(city_list_, 8, 0);
    lv_obj_set_style_pad_bottom(city_list_, 28, 0);
    lv_obj_add_flag(city_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(city_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(city_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(city_list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);
}

void ScreenWeather::destroy_ui()
{
    orbital_ring_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = main_scroll_ = clock_label_ = nullptr;
    for (int i = 0; i < 4; ++i) page_dots_[i] = nullptr;
    for (int i = 0; i < 5; ++i) thermal_bars_[i] = nullptr;
    city_pill_ = city_label_ = hero_cond_label_ = hero_temp_label_ = hero_desc_label_ = status_hint_label_ = nullptr;
    hourly_box_ = hourly_more_btn_ = hourly_more_lbl_ = daily_box_ = metrics_box_ = nullptr;
    city_view_ = city_clock_label_ = city_list_ = nullptr;
}

void ScreenWeather::update_page_dots()
{
    if (!main_scroll_) return;
    const auto &t = watch_ui::theme();
    const int sy = static_cast<int>(lv_obj_get_scroll_y(main_scroll_));
    const int pg = std::clamp((sy + 180) / 360, 0, 3);
    for (int i = 0; i < 4; ++i) {
        if (!page_dots_[i]) continue;
        lv_obj_set_size(page_dots_[i], i == pg ? 6 : 4, i == pg ? 6 : 4);
        lv_obj_set_style_bg_color(page_dots_[i], col(i == pg ? t.accent : t.rim), 0);
    }
}

bool ScreenWeather::is_subview_open() const
{
    if (city_view_open_) return true;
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
        if (orbital_ring_.arc) lv_obj_move_foreground(orbital_ring_.arc);
    } else {
        lv_obj_add_flag(city_view_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenWeather::handle_back()
{
    if (city_view_open_) {
        open_city_view(false);
    } else if (main_scroll_ && lv_obj_get_scroll_y(main_scroll_) >= 180) {
        lv_obj_scroll_to_y(main_scroll_, 0, LV_ANIM_ON);
    }
}

void ScreenWeather::handle_swipe_left()
{
    if (city_view_open_ || !main_scroll_) return;
    const int cur_pg = std::clamp((static_cast<int>(lv_obj_get_scroll_y(main_scroll_)) + 180) / 360, 0, 3);
    const int next_pg = (cur_pg + 1) % 4;
    lv_obj_scroll_to_y(main_scroll_, next_pg * 360, LV_ANIM_ON);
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
        lv_obj_set_size(card, 238, 66);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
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
        lv_obj_set_pos(nl, 16, 8);

        char sbuf[48];
        if (c.has_cache) {
            std::snprintf(sbuf, sizeof(sbuf), "%d ~ %d°", c.cached_min, c.cached_max);
        } else {
            std::snprintf(sbuf, sizeof(sbuf), "%.2f, %.2f", c.lon, c.lat);
        }
        lv_obj_t *sl = lv_label_create(card);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(sub), 0);
        lv_obj_set_style_text_opa(sl, is_cur ? LV_OPA_80 : LV_OPA_COVER, 0);
        lv_label_set_text(sl, sbuf);
        lv_obj_set_pos(sl, 16, 38);

        char tbuf[16];
        if (c.has_cache) std::snprintf(tbuf, sizeof(tbuf), "%d°", c.cached_temp);
        else std::snprintf(tbuf, sizeof(tbuf), "--°");
        lv_obj_t *tl = lv_label_create(card);
        lv_obj_set_style_text_font(tl, &font_ui_28, 0);
        lv_obj_set_style_text_color(tl, col(fg), 0);
        lv_label_set_text(tl, tbuf);
        lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -16, 0);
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
    orbital_ring_.restyle();
    if (city_pill_) lv_obj_set_style_bg_color(city_pill_, col(t.surface), 0);
    if (city_label_) {
        lv_obj_set_style_text_color(city_label_, col(t.text), 0);
        std::string cl = (snap.city_name.empty() ? std::string("天气") : snap.city_name) + " · 切换";
        lv_label_set_text(city_label_, cl.c_str());
    }
    if (hero_cond_label_) lv_obj_set_style_text_color(hero_cond_label_, col(t.accent), 0);
    if (hero_temp_label_) lv_obj_set_style_text_color(hero_temp_label_, col(t.text), 0);
    if (hero_desc_label_) lv_obj_set_style_text_color(hero_desc_label_, col(t.text_sub), 0);
    if (status_hint_label_) lv_obj_set_style_text_color(status_hint_label_, col(t.text_sub), 0);
    if (hourly_more_btn_) lv_obj_set_style_bg_color(hourly_more_btn_, col(t.surface), 0);
    if (hourly_more_lbl_) lv_obj_set_style_text_color(hourly_more_lbl_, col(t.text), 0);

    /* Update 5-bar thermal capsules dynamically from hourly temperatures */
    static constexpr int kDefH[5] = {20, 32, 46, 30, 18};
    int bar_h[5] = {kDefH[0], kDefH[1], kDefH[2], kDefH[3], kDefH[4]};
    if (snap.valid && snap.hourly.size() >= 5) {
        int mn = 99, mx = -99;
        for (int i = 0; i < 5; ++i) {
            mn = std::min(mn, snap.hourly[i].temp);
            mx = std::max(mx, snap.hourly[i].temp);
        }
        const int span = std::max(4, mx - mn);
        for (int i = 0; i < 5; ++i) {
            bar_h[i] = 16 + ((snap.hourly[i].temp - mn) * 30) / span;
        }
    }
    for (int i = 0; i < 5; ++i) {
        if (!thermal_bars_[i]) continue;
        lv_obj_set_height(thermal_bars_[i], bar_h[i]);
        lv_obj_set_style_bg_color(thermal_bars_[i], col(i == 2 ? t.text : t.accent), 0);
        lv_obj_set_style_bg_opa(thermal_bars_[i], (i == 0 || i == 4) ? LV_OPA_50 : LV_OPA_COVER, 0);
    }

    char buf[80];
    if (snap.valid) {
        if (hero_cond_label_) {
            std::string cond = snap.skycon_cn;
            if (!snap.aqi_desc.empty()) cond += " · 空气" + snap.aqi_desc;
            lv_label_set_text(hero_cond_label_, cond.c_str());
        }
        if (hero_temp_label_) {
            std::snprintf(buf, sizeof(buf), "%d°", snap.temp);
            lv_label_set_text(hero_temp_label_, buf);
        }
        if (hero_desc_label_) {
            std::snprintf(buf, sizeof(buf), "最高 %d° · 最低 %d°", snap.max_temp, snap.min_temp);
            lv_label_set_text(hero_desc_label_, buf);
        }
        if (status_hint_label_) {
            if (snap.fetching) {
                lv_label_set_text(status_hint_label_, "正在更新天气...");
            } else {
                std::snprintf(buf, sizeof(buf), "湿度 %d%% · %s %d级",
                              snap.humidity_pct,
                              snap.wind_dir_cn.empty() ? "风" : snap.wind_dir_cn.c_str(),
                              snap.wind_level);
                lv_label_set_text(status_hint_label_, buf);
            }
        }
    } else {
        if (hero_cond_label_) lv_label_set_text(hero_cond_label_, snap.fetching ? "正在更新" : "等待联网");
        if (hero_temp_label_) lv_label_set_text(hero_temp_label_, "--°");
        if (hero_desc_label_) {
            lv_label_set_text(hero_desc_label_, snap.fetching ? "正在获取彩云天气..."
                                                              : (snap.error.empty() ? "等待联网获取" : snap.error.c_str()));
        }
        if (status_hint_label_) lv_label_set_text(status_hint_label_, "点击重试刷新");
    }

    /* ---- Rebuild Hourly List (Solid Borderless Rows) ---- */
    if (hourly_box_) {
        lv_obj_clean(hourly_box_);
        const size_t limit = hourly_expanded_ ? snap.hourly.size() : std::min<size_t>(6, snap.hourly.size());
        for (size_t i = 0; i < limit; ++i) {
            const auto &hp = snap.hourly[i];
            lv_obj_t *row = lv_obj_create(hourly_box_);
            lv_obj_remove_style_all(row);
            watch_ui::apply_theme_card(row, i == 0, 14);
            lv_obj_set_size(row, 236, 34);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

            lv_obj_t *tl = lv_label_create(row);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, col(i == 0 ? t.accent : t.text), 0);
            lv_label_set_text(tl, hp.hhmm.c_str());
            lv_obj_align(tl, LV_ALIGN_LEFT_MID, 14, 0);

            uint32_t icol = t.accent;
            const char *sym = skycon_icon(hp.skycon, icol);
            lv_obj_t *ic = lv_label_create(row);
            lv_obj_set_style_text_font(ic, &font_icons, 0);
            lv_obj_set_style_text_color(ic, col(icol), 0);
            lv_label_set_text(ic, sym);
            lv_obj_align(ic, LV_ALIGN_CENTER, 0, 0);

            std::snprintf(buf, sizeof(buf), "%d°", hp.temp);
            lv_obj_t *tp = lv_label_create(row);
            lv_obj_set_style_text_font(tp, &font_ui_14, 0);
            lv_obj_set_style_text_color(tp, col(t.text), 0);
            lv_label_set_text(tp, buf);
            lv_obj_align(tp, LV_ALIGN_RIGHT_MID, -14, 0);
        }
        if (hourly_more_lbl_) {
            lv_label_set_text(hourly_more_lbl_, hourly_expanded_ ? "收起" : "展开 24h");
        }
    }

    /* ---- Rebuild Daily List (Solid Borderless Cards) ---- */
    if (daily_box_) {
        lv_obj_clean(daily_box_);
        for (const auto &dp : snap.daily) {
            lv_obj_t *row = lv_obj_create(daily_box_);
            lv_obj_remove_style_all(row);
            watch_ui::apply_theme_card(row, false, 16);
            lv_obj_set_size(row, 236, 46);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *dl = lv_label_create(row);
            lv_obj_set_style_text_font(dl, &font_ui_14, 0);
            lv_obj_set_style_text_color(dl, col(t.text), 0);
            lv_label_set_text(dl, dp.date_label.c_str());
            lv_obj_align(dl, LV_ALIGN_LEFT_MID, 14, 0);

            uint32_t icol = t.warn;
            const char *sym = skycon_icon(dp.skycon, icol);
            lv_obj_t *ic = lv_label_create(row);
            lv_obj_set_style_text_font(ic, &font_icons, 0);
            lv_obj_set_style_text_color(ic, col(icol), 0);
            lv_label_set_text(ic, sym);
            lv_obj_align(ic, LV_ALIGN_CENTER, -4, 0);

            std::snprintf(buf, sizeof(buf), "%d° / %d°", dp.min_temp, dp.max_temp);
            lv_obj_t *tl = lv_label_create(row);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, col(t.text), 0);
            lv_label_set_text(tl, buf);
            lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -14, 0);
        }
    }

    /* ---- Rebuild Metrics & 4 Life Indices (Solid Borderless Cards) ---- */
    if (metrics_box_) {
        lv_obj_clean(metrics_box_);
        auto add_metric = [&](const char *title, const std::string &big_val, const std::string &unit_desc) {
            lv_obj_t *box = lv_obj_create(metrics_box_);
            lv_obj_remove_style_all(box);
            watch_ui::apply_theme_card(box, false, 16);
            lv_obj_set_size(box, 236, 50);
            lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLL_CHAIN);

            lv_obj_t *tl = lv_label_create(box);
            lv_obj_set_style_text_font(tl, &font_ui_14, 0);
            lv_obj_set_style_text_color(tl, col(t.text_sub), 0);
            lv_label_set_text(tl, title);
            lv_obj_align(tl, LV_ALIGN_LEFT_MID, 14, 0);

            std::string val_line = big_val + (unit_desc.empty() ? "" : (" " + unit_desc));
            lv_obj_t *vl = lv_label_create(box);
            lv_obj_set_style_text_font(vl, &font_ui_20, 0);
            lv_obj_set_style_text_color(vl, col(t.accent), 0);
            lv_label_set_text(vl, val_line.c_str());
            lv_obj_align(vl, LV_ALIGN_RIGHT_MID, -14, 0);
        };

        add_metric("空气质量", snap.valid ? std::to_string(snap.aqi_chn) : "--", snap.aqi_desc);
        add_metric("紫外线", snap.valid ? std::to_string(snap.uv_index) : "--", snap.uv_desc);
        add_metric(snap.wind_dir_cn.empty() ? "风力" : snap.wind_dir_cn.c_str(),
                   snap.valid ? (std::to_string(snap.wind_level) + "级") : "--", "");
        add_metric("相对湿度", snap.valid ? (std::to_string(snap.humidity_pct) + "%") : "--", "");

        if (snap.valid) {
            lv_obj_t *life_card = lv_obj_create(metrics_box_);
            lv_obj_remove_style_all(life_card);
            watch_ui::apply_theme_card(life_card, true, 16);
            lv_obj_set_size(life_card, 236, 102);
            lv_obj_remove_flag(life_card, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(life_card, LV_OBJ_FLAG_SCROLL_CHAIN);

            char lbuf[160];
            std::snprintf(lbuf, sizeof(lbuf),
                          "穿衣: %s\n舒适: %s\n感冒: %s\n洗车: %s",
                          snap.dressing.desc.empty() ? "--" : snap.dressing.desc.c_str(),
                          snap.comfort.desc.empty() ? "--" : snap.comfort.desc.c_str(),
                          snap.cold_risk.desc.empty() ? "--" : snap.cold_risk.desc.c_str(),
                          snap.car_washing.desc.empty() ? "--" : snap.car_washing.desc.c_str());
            lv_obj_t *ll = lv_label_create(life_card);
            lv_obj_set_style_text_font(ll, &font_ui_14, 0);
            lv_obj_set_style_text_color(ll, col(t.text), 0);
            lv_obj_set_style_text_line_space(ll, 4, 0);
            lv_label_set_text(ll, lbuf);
            lv_obj_align(ll, LV_ALIGN_LEFT_MID, 14, 0);
        }
    }
}

bool ScreenWeather::on_enter(const std::string &, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    hourly_expanded_ = false;
    open_city_view(false);
    if (main_scroll_) lv_obj_scroll_to_y(main_scroll_, 0, LV_ANIM_OFF);
    update_page_dots();

    watch_weather::WeatherService::get_instance().request_refresh(false);
    last_rendered_update_us_ = -1;
    refresh_weather_ui();
    orbital_ring_.start_spin(false);
    watch_ui::slide_in_x(panel_, 24, 140);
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
    orbital_ring_.stop_spin();
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}
