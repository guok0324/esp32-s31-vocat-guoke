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
        if (root_) watch_ui::apply_screen_bg(root_);
        if (panel_) watch_ui::apply_screen_bg(panel_);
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
    watch_ui::attach_ambient_blue_bg(panel_);

    /* ---------------- List View ---------------- */
    list_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(list_view_);
    lv_obj_set_size(list_view_, 360, 360);
    lv_obj_remove_flag(list_view_, LV_OBJ_FLAG_SCROLLABLE);

    make_circle_icon_btn(list_view_, 86, 34, 38, WI_BACK, watch_ui::blueos::C_GLASS_OFF,
                         watch_ui::C_TEXT, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollRight));
        }
    }, nullptr);

    lv_obj_t *title = lv_label_create(list_view_);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, "闹钟");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 40);

    make_circle_icon_btn(list_view_, 236, 34, 38, WI_PLUS, watch_ui::blueos::C_ACTIVE_BLUE,
                         0xFFFFFF, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (self) self->open_editor(nullptr);
    }, this);

    list_container_ = lv_obj_create(list_view_);
    lv_obj_remove_style_all(list_container_);
    lv_obj_set_size(list_container_, 286, 232);
    lv_obj_set_pos(list_container_, 37, 82);
    lv_obj_set_flex_flow(list_container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_container_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list_container_, 10, 0);
    lv_obj_set_style_pad_bottom(list_container_, 36, 0);
    lv_obj_add_flag(list_container_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list_container_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    empty_label_ = lv_label_create(list_view_);
    lv_obj_set_style_text_font(empty_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(empty_label_, col(watch_ui::blueos::C_TEXT_MUTED), 0);
    lv_obj_set_style_text_align(empty_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(empty_label_, "暂无闹钟\n点击右上角 + 添加");
    lv_obj_align(empty_label_, LV_ALIGN_CENTER, 0, 12);

    /* ---------------- Editor View ---------------- */
    editor_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(editor_view_);
    lv_obj_set_size(editor_view_, 360, 360);
    lv_obj_remove_flag(editor_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(editor_view_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ed_title = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_title, &font_ui_20, 0);
    lv_obj_set_style_text_color(ed_title, lv_color_white(), 0);
    lv_label_set_text(ed_title, "设置闹钟");
    lv_obj_align(ed_title, LV_ALIGN_TOP_MID, 0, 30);

    auto make_step_btn = [&](int x, int y, const char *sym, int delta_h, int delta_m) {
        lv_obj_t *b = lv_obj_create(editor_view_);
        watch_ui::style_card(b, watch_ui::blueos::C_GLASS_CARD, 18, watch_ui::blueos::C_GLASS_RIM);
        watch_ui::attach_press_style(b, watch_ui::blueos::C_GLASS_PRESS);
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
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
    };

    make_step_btn(78, 72, WI_PLUS, 1, 0);
    make_step_btn(78, 166, WI_MINUS, -1, 0);
    make_step_btn(206, 72, WI_PLUS, 0, 1);
    make_step_btn(206, 166, WI_MINUS, 0, -1);

    ed_hour_label_ = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_hour_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(ed_hour_label_, lv_color_white(), 0);
    lv_label_set_text(ed_hour_label_, "07");
    lv_obj_set_pos(ed_hour_label_, 98, 120);

    lv_obj_t *colon = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(colon, &font_ui_28, 0);
    lv_obj_set_style_text_color(colon, col(watch_ui::blueos::C_ACTIVE_BLUE), 0);
    lv_label_set_text(colon, ":");
    lv_obj_align(colon, LV_ALIGN_TOP_MID, 0, 118);

    ed_min_label_ = lv_label_create(editor_view_);
    lv_obj_set_style_text_font(ed_min_label_, &font_ui_28, 0);
    lv_obj_set_style_text_color(ed_min_label_, lv_color_white(), 0);
    lv_label_set_text(ed_min_label_, "30");
    lv_obj_set_pos(ed_min_label_, 226, 120);

    lv_obj_t *rep_btn = lv_obj_create(editor_view_);
    watch_ui::style_card(rep_btn, watch_ui::blueos::C_GLASS_CARD, 18, watch_ui::blueos::C_GLASS_RIM);
    watch_ui::attach_press_style(rep_btn, watch_ui::blueos::C_GLASS_PRESS);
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
    lv_obj_set_style_text_color(ed_repeat_label_, lv_color_white(), 0);
    lv_label_set_text(ed_repeat_label_, "重复: 仅一次");
    lv_obj_center(ed_repeat_label_);

    auto make_ed_action = [&](int x, int w, const char *txt, uint32_t bg, lv_event_cb_t cb) -> lv_obj_t * {
        lv_obj_t *b = lv_obj_create(editor_view_);
        watch_ui::style_card(b, bg, 20, watch_ui::blueos::C_GLASS_RIM);
        watch_ui::attach_press_style(b, watch_ui::blueos::C_GLASS_PRESS);
        lv_obj_set_size(b, w, 40);
        lv_obj_set_pos(b, x, 264);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        return b;
    };

    ed_delete_btn_ = make_ed_action(68, 72, "删除", watch_ui::blueos::C_MUTE_RED, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->editing_.id != 0) {
            watch_alarm::AlarmManager::get_instance().remove_alarm(self->editing_.id);
        }
        self->close_editor();
        self->rebuild_list();
    });

    make_ed_action(146, 68, "取消", watch_ui::blueos::C_GLASS_OFF, [](lv_event_t *e) {
        auto *self = static_cast<ScreenAlarm *>(lv_event_get_user_data(e));
        if (self) self->close_editor();
    });

    make_ed_action(220, 72, "保存", watch_ui::blueos::C_ACTIVE_BLUE, [](lv_event_t *e) {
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
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = list_view_ = list_container_ = empty_label_ = nullptr;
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
        watch_ui::apply_theme_card(card, false, t.card_radius);
        watch_ui::apply_theme_press(card);
        lv_obj_set_size(card, 276, 68);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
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

        char tbuf[16];
        std::snprintf(tbuf, sizeof(tbuf), "%02u:%02u", a.hour, a.minute);
        lv_obj_t *tl = lv_label_create(card);
        lv_obj_set_style_text_font(tl, &font_ui_28, 0);
        lv_obj_set_style_text_color(tl, a.enabled ? lv_color_white() : col(watch_ui::blueos::C_TEXT_MUTED), 0);
        lv_label_set_text(tl, tbuf);
        lv_obj_set_pos(tl, 16, 8);

        std::string sub = watch_alarm::format_repeat_mask(a.repeat_mask);
        if (!a.label.empty() && a.label != "闹钟") {
            sub += " · " + a.label;
        }
        lv_obj_t *sl = lv_label_create(card);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(watch_ui::blueos::C_TEXT_MUTED), 0);
        lv_obj_set_width(sl, 170);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
        lv_label_set_text(sl, sub.c_str());
        lv_obj_set_pos(sl, 16, 42);

        lv_obj_t *sw = lv_switch_create(card);
        lv_obj_set_size(sw, 48, 26);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -14, 0);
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
    close_editor();
    rebuild_list();
    lv_screen_load(root_);

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(r);
            watch_ui::slide_in_x(panel_, 24, 140);
        }), false, "Failed to activate LVGL display source");
    return true;
}

bool ScreenAlarm::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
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
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, 360, 360);
    lv_obj_set_style_bg_color(root_, col(0x1D4D8C), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, 360, 360);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
    watch_ui::apply_weather_sky_bg(panel_, nullptr);

    /* ---------------- 4-Page Vertical Scroll Container (Photos 2-5) ---------------- */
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

    /* ---- Page 0: Realtime Hero (Photo 2) ---- */
    lv_obj_t *p0 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p0);
    lv_obj_set_size(p0, 360, 360);
    lv_obj_remove_flag(p0, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p0, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p0, LV_OBJ_FLAG_SNAPPABLE);

    /* Top-left city switcher button (exact Photo 2 top-left circle icon -> opens Photo 6) */
    lv_obj_t *city_btn = lv_obj_create(p0);
    watch_ui::style_card(city_btn, 0x3A77C2, LV_RADIUS_CIRCLE, 0x89C0FA);
    watch_ui::attach_press_style(city_btn, 0x2D64A8);
    lv_obj_set_size(city_btn, 40, 40);
    lv_obj_set_pos(city_btn, 72, 40);
    lv_obj_add_flag(city_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(city_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->open_city_view(true);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Three neat horizontal list bars inside city_btn (resembles Photo 2's ☰ circle) */
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *dot = lv_obj_create(city_btn);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 3, 3);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_pos(dot, 10, 12 + i * 6);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *bar = lv_obj_create(city_btn);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 13, 2);
        lv_obj_set_style_radius(bar, 1, 0);
        lv_obj_set_style_bg_color(bar, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_set_pos(bar, 16, 12 + i * 6);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    }

    city_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(city_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(city_label_, lv_color_white(), 0);
    lv_label_set_text(city_label_, "北京");
    lv_obj_align(city_label_, LV_ALIGN_TOP_MID, 0, 92);

    hero_temp_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(hero_temp_label_, &font_weather_56, 0);
    lv_obj_set_style_text_color(hero_temp_label_, lv_color_white(), 0);
    lv_label_set_text(hero_temp_label_, "--°C");
    lv_obj_align(hero_temp_label_, LV_ALIGN_CENTER, 4, -6);

    hero_desc_label_ = lv_label_create(p0);
    lv_obj_set_style_text_font(hero_desc_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(hero_desc_label_, col(0xEEF6FF), 0);
    lv_label_set_text(hero_desc_label_, "正在加载彩云天气...");
    lv_obj_align(hero_desc_label_, LV_ALIGN_CENTER, 0, 56);

    /* Tap bottom hint to force refresh */
    lv_obj_t *ref_btn = lv_obj_create(p0);
    lv_obj_remove_style_all(ref_btn);
    lv_obj_set_size(ref_btn, 180, 34);
    lv_obj_align(ref_btn, LV_ALIGN_BOTTOM_MID, 0, -28);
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
    lv_obj_set_style_text_color(status_hint_label_, col(0xCBE3FF), 0);
    lv_label_set_text(status_hint_label_, "上滑查看预报 · 点击刷新");
    lv_obj_center(status_hint_label_);

    /* ---- Page 1: Hourly Forecast (Photo 3) ---- */
    lv_obj_t *p1 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p1);
    lv_obj_set_size(p1, 360, 360);
    lv_obj_remove_flag(p1, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p1, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p1, LV_OBJ_FLAG_SNAPPABLE);

    lv_obj_t *p1_t = lv_label_create(p1);
    lv_obj_set_style_text_font(p1_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p1_t, col(0xD8EBFF), 0);
    lv_label_set_text(p1_t, "逐小时预报");
    lv_obj_align(p1_t, LV_ALIGN_TOP_MID, 0, 34);

    hourly_box_ = lv_obj_create(p1);
    lv_obj_remove_style_all(hourly_box_);
    lv_obj_set_size(hourly_box_, 260, 232);
    lv_obj_align(hourly_box_, LV_ALIGN_TOP_MID, -4, 62);
    lv_obj_set_flex_flow(hourly_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hourly_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hourly_box_, 8, 0);
    lv_obj_add_flag(hourly_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(hourly_box_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(hourly_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(hourly_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    hourly_more_btn_ = lv_obj_create(p1);
    watch_ui::style_card(hourly_more_btn_, 0x3574BE, 14, 0x7EB8F5);
    watch_ui::attach_press_style(hourly_more_btn_, 0x295FA0);
    lv_obj_set_size(hourly_more_btn_, 88, 28);
    lv_obj_align(hourly_more_btn_, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_obj_add_flag(hourly_more_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(hourly_more_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (!self) return;
        self->hourly_expanded_ = !self->hourly_expanded_;
        self->last_rendered_update_us_ = -1;
        self->refresh_weather_ui();
    }, LV_EVENT_SHORT_CLICKED, this);

    hourly_more_lbl_ = lv_label_create(hourly_more_btn_);
    lv_obj_set_style_text_font(hourly_more_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hourly_more_lbl_, lv_color_white(), 0);
    lv_label_set_text(hourly_more_lbl_, "展开 24h");
    lv_obj_center(hourly_more_lbl_);

    /* ---- Page 2: Multi-Day Forecast (Photo 4) ---- */
    lv_obj_t *p2 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p2);
    lv_obj_set_size(p2, 360, 360);
    lv_obj_remove_flag(p2, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p2, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p2, LV_OBJ_FLAG_SNAPPABLE);

    lv_obj_t *p2_t = lv_label_create(p2);
    lv_obj_set_style_text_font(p2_t, &font_ui_14, 0);
    lv_obj_set_style_text_color(p2_t, col(0xD8EBFF), 0);
    lv_label_set_text(p2_t, "未来逐天预报");
    lv_obj_align(p2_t, LV_ALIGN_TOP_MID, 0, 34);

    daily_box_ = lv_obj_create(p2);
    lv_obj_remove_style_all(daily_box_);
    lv_obj_set_size(daily_box_, 264, 240);
    lv_obj_align(daily_box_, LV_ALIGN_CENTER, -4, 12);
    lv_obj_set_flex_flow(daily_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(daily_box_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(daily_box_, 16, 0);
    lv_obj_remove_flag(daily_box_, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- Page 3: AQI / UV / Wind / Humidity & 4 Life Indices (Photo 5) ---- */
    lv_obj_t *p3 = lv_obj_create(main_scroll_);
    lv_obj_remove_style_all(p3);
    lv_obj_set_size(p3, 360, 360);
    lv_obj_remove_flag(p3, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(p3, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(p3, LV_OBJ_FLAG_SNAPPABLE);

    metrics_box_ = lv_obj_create(p3);
    lv_obj_remove_style_all(metrics_box_);
    lv_obj_set_size(metrics_box_, 266, 266);
    lv_obj_align(metrics_box_, LV_ALIGN_CENTER, -4, 14);
    lv_obj_set_flex_flow(metrics_box_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(metrics_box_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(metrics_box_, 12, 0);
    lv_obj_set_style_pad_bottom(metrics_box_, 26, 0);
    lv_obj_add_flag(metrics_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(metrics_box_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(metrics_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(metrics_box_, LV_OBJ_FLAG_SCROLL_CHAIN);

    /* Persistent top-right time (Photo 2-5) & right-edge page dots overlay on panel_ */
    clock_label_ = lv_label_create(panel_);
    lv_obj_set_style_text_font(clock_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(clock_label_, col(0xE8F3FF), 0);
    lv_label_set_text(clock_label_, "15:11");
    lv_obj_set_pos(clock_label_, 246, 42);

    for (int i = 0; i < 4; ++i) {
        lv_obj_t *d = lv_obj_create(panel_);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, 5, 5);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(d, i == 0 ? lv_color_white() : col(0x9BC6F5), 0);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        lv_obj_set_pos(d, 338, 158 + i * 13);
        lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
        page_dots_[i] = d;
    }

    /* ---------------- City Switcher Overlay (Photo 6) ---------------- */
    city_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(city_view_);
    lv_obj_set_size(city_view_, 360, 360);
    lv_obj_set_style_bg_color(city_view_, col(0x060E1A), 0);
    lv_obj_set_style_bg_opa(city_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(city_view_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(city_view_, LV_OBJ_FLAG_HIDDEN);

    make_circle_icon_btn(city_view_, 76, 36, 36, WI_BACK, 0x1A2E44, 0xFFFFFF, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWeather *>(lv_event_get_user_data(e));
        if (self) self->open_city_view(false);
    }, this);

    lv_obj_t *cv_t = lv_label_create(city_view_);
    lv_obj_set_style_text_font(cv_t, &font_ui_20, 0);
    lv_obj_set_style_text_color(cv_t, lv_color_white(), 0);
    lv_label_set_text(cv_t, "切换城市");
    lv_obj_align(cv_t, LV_ALIGN_TOP_MID, 0, 42);

    city_clock_label_ = lv_label_create(city_view_);
    lv_obj_set_style_text_font(city_clock_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(city_clock_label_, col(0x9CB4CC), 0);
    lv_label_set_text(city_clock_label_, "15:11");
    lv_obj_set_pos(city_clock_label_, 246, 46);

    city_list_ = lv_obj_create(city_view_);
    lv_obj_remove_style_all(city_list_);
    lv_obj_set_size(city_list_, 286, 246);
    lv_obj_set_pos(city_list_, 37, 86);
    lv_obj_set_flex_flow(city_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(city_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(city_list_, 10, 0);
    lv_obj_set_style_pad_bottom(city_list_, 32, 0);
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
    panel_ = main_scroll_ = clock_label_ = nullptr;
    for (int i = 0; i < 4; ++i) page_dots_[i] = nullptr;
    city_label_ = hero_temp_label_ = hero_desc_label_ = status_hint_label_ = nullptr;
    hourly_box_ = hourly_more_btn_ = hourly_more_lbl_ = daily_box_ = metrics_box_ = nullptr;
    city_view_ = city_clock_label_ = city_list_ = nullptr;
}

void ScreenWeather::update_page_dots()
{
    if (!main_scroll_) return;
    const int sy = static_cast<int>(lv_obj_get_scroll_y(main_scroll_));
    const int pg = std::clamp((sy + 180) / 360, 0, 3);
    for (int i = 0; i < 4; ++i) {
        if (!page_dots_[i]) continue;
        lv_obj_set_size(page_dots_[i], i == pg ? 6 : 4, i == pg ? 6 : 4);
        lv_obj_set_style_bg_color(page_dots_[i], i == pg ? lv_color_white() : col(0x88B8EE), 0);
    }
}

void ScreenWeather::open_city_view(bool open)
{
    city_view_open_ = open;
    if (!city_view_) return;
    if (open) {
        rebuild_city_list();
        lv_obj_remove_flag(city_view_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(city_view_);
    } else {
        lv_obj_add_flag(city_view_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenWeather::handle_back()
{
    if (city_view_open_) {
        open_city_view(false);
    }
}

void ScreenWeather::rebuild_city_list()
{
    if (!city_list_) return;
    lv_obj_clean(city_list_);
    auto &ws = watch_weather::WeatherService::get_instance();
    const auto list = ws.cities();
    const int active = ws.active_city_index();

    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const auto &c = list[i];
        const bool is_cur = (i == active);
        lv_obj_t *card = lv_obj_create(city_list_);
        watch_ui::style_card(card, is_cur ? 0x2F7EE6 : 0x1F5FB5, 22, is_cur ? 0xA8D4FF : 0x4E8ED6);
        watch_ui::attach_press_style(card, 0x3D8DF2);
        lv_obj_set_size(card, 274, 72);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLL_CHAIN);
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

        std::string title = c.name + (is_cur ? " · 当前" : "");
        lv_obj_t *nl = lv_label_create(card);
        lv_obj_set_style_text_font(nl, &font_ui_20, 0);
        lv_obj_set_style_text_color(nl, lv_color_white(), 0);
        lv_label_set_text(nl, title.c_str());
        lv_obj_set_pos(nl, 18, 11);

        char sbuf[48];
        if (c.has_cache) {
            std::snprintf(sbuf, sizeof(sbuf), "%d ~ %d°C", c.cached_min, c.cached_max);
        } else {
            std::snprintf(sbuf, sizeof(sbuf), "%.2f, %.2f", c.lon, c.lat);
        }
        lv_obj_t *sl = lv_label_create(card);
        lv_obj_set_style_text_font(sl, &font_ui_14, 0);
        lv_obj_set_style_text_color(sl, col(0xD8ECFF), 0);
        lv_label_set_text(sl, sbuf);
        lv_obj_set_pos(sl, 18, 42);

        char tbuf[16];
        if (c.has_cache) std::snprintf(tbuf, sizeof(tbuf), "%d°C", c.cached_temp);
        else std::snprintf(tbuf, sizeof(tbuf), "--°");
        lv_obj_t *tl = lv_label_create(card);
        lv_obj_set_style_text_font(tl, &font_ui_28, 0);
        lv_obj_set_style_text_color(tl, lv_color_white(), 0);
        lv_label_set_text(tl, tbuf);
        lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -16, 0);
    }
}

void ScreenWeather::refresh_weather_ui()
{
    const std::string hhmm = current_hhmm();
    if (clock_label_) lv_label_set_text(clock_label_, hhmm.c_str());
    if (city_clock_label_) lv_label_set_text(city_clock_label_, hhmm.c_str());

    const auto snap = watch_weather::WeatherService::get_instance().snapshot();
    if (snap.updated_us == last_rendered_update_us_ &&
        snap.fetching == last_rendered_fetching_ &&
        snap.city_name == last_rendered_city_) {
        return;
    }
    last_rendered_update_us_ = snap.updated_us;
    last_rendered_fetching_ = snap.fetching;
    last_rendered_city_ = snap.city_name;

    watch_ui::apply_weather_sky_bg(panel_, snap.valid ? snap.skycon.c_str() : nullptr);

    if (city_label_) {
        lv_label_set_text(city_label_, snap.city_name.empty() ? "天气" : snap.city_name.c_str());
    }

    char buf[64];
    if (snap.valid) {
        if (hero_temp_label_) {
            std::snprintf(buf, sizeof(buf), "%d°C", snap.temp);
            lv_label_set_text(hero_temp_label_, buf);
        }
        if (hero_desc_label_) {
            std::snprintf(buf, sizeof(buf), "%s %d ~ %d°C",
                          snap.skycon_cn.c_str(), snap.min_temp, snap.max_temp);
            lv_label_set_text(hero_desc_label_, buf);
        }
        if (status_hint_label_) {
            lv_label_set_text(status_hint_label_, snap.fetching ? "正在更新天气..." : "上滑查看预报 · 点击刷新");
        }
    } else {
        if (hero_temp_label_) lv_label_set_text(hero_temp_label_, "--°C");
        if (hero_desc_label_) {
            lv_label_set_text(hero_desc_label_, snap.fetching ? "正在获取彩云天气..."
                                                              : (snap.error.empty() ? "等待联网获取" : snap.error.c_str()));
        }
        if (status_hint_label_) lv_label_set_text(status_hint_label_, "点击重试刷新");
    }

    /* ---- Rebuild Hourly List (Photo 3) ---- */
    if (hourly_box_) {
        lv_obj_clean(hourly_box_);
        const size_t limit = hourly_expanded_ ? snap.hourly.size() : std::min<size_t>(6, snap.hourly.size());
        for (size_t i = 0; i < limit; ++i) {
            const auto &hp = snap.hourly[i];
            lv_obj_t *row = lv_obj_create(hourly_box_);
            lv_obj_remove_style_all(row);
            lv_obj_set_size(row, 248, 30);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);

            lv_obj_t *t = lv_label_create(row);
            lv_obj_set_style_text_font(t, &font_ui_20, 0);
            lv_obj_set_style_text_color(t, lv_color_white(), 0);
            lv_label_set_text(t, hp.hhmm.c_str());
            lv_obj_align(t, LV_ALIGN_LEFT_MID, 14, 0);

            uint32_t icol = 0xFFFFFF;
            const char *sym = skycon_icon(hp.skycon, icol);
            lv_obj_t *ic = lv_label_create(row);
            lv_obj_set_style_text_font(ic, &font_icons, 0);
            lv_obj_set_style_text_color(ic, col(icol), 0);
            lv_label_set_text(ic, sym);
            lv_obj_align(ic, LV_ALIGN_CENTER, 0, 0);

            std::snprintf(buf, sizeof(buf), "%d°", hp.temp);
            lv_obj_t *tp = lv_label_create(row);
            lv_obj_set_style_text_font(tp, &font_ui_20, 0);
            lv_obj_set_style_text_color(tp, lv_color_white(), 0);
            lv_label_set_text(tp, buf);
            lv_obj_align(tp, LV_ALIGN_RIGHT_MID, -16, 0);
        }
        if (hourly_more_lbl_) {
            lv_label_set_text(hourly_more_lbl_, hourly_expanded_ ? "收起" : "展开 24h");
        }
    }

    /* ---- Rebuild Daily List (Photo 4) ---- */
    if (daily_box_) {
        lv_obj_clean(daily_box_);
        for (const auto &dp : snap.daily) {
            lv_obj_t *row = lv_obj_create(daily_box_);
            lv_obj_remove_style_all(row);
            lv_obj_set_size(row, 256, 36);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *dl = lv_label_create(row);
            lv_obj_set_style_text_font(dl, &font_ui_20, 0);
            lv_obj_set_style_text_color(dl, lv_color_white(), 0);
            lv_label_set_text(dl, dp.date_label.c_str());
            lv_obj_align(dl, LV_ALIGN_LEFT_MID, 12, 0);

            uint32_t icol = 0xFFE066;
            const char *sym = skycon_icon(dp.skycon, icol);
            lv_obj_t *ic = lv_label_create(row);
            lv_obj_set_style_text_font(ic, &font_icons, 0);
            lv_obj_set_style_text_color(ic, col(icol), 0);
            lv_label_set_text(ic, sym);
            lv_obj_align(ic, LV_ALIGN_CENTER, -6, 0);

            std::snprintf(buf, sizeof(buf), "%d°   %d°", dp.min_temp, dp.max_temp);
            lv_obj_t *tl = lv_label_create(row);
            lv_obj_set_style_text_font(tl, &font_ui_20, 0);
            lv_obj_set_style_text_color(tl, lv_color_white(), 0);
            lv_label_set_text(tl, buf);
            lv_obj_align(tl, LV_ALIGN_RIGHT_MID, -12, 0);
        }
    }

    /* ---- Rebuild Metrics & 4 Life Indices (Photo 5) ---- */
    if (metrics_box_) {
        lv_obj_clean(metrics_box_);
        auto add_metric = [&](const char *title, const std::string &big_val, const std::string &unit_desc) {
            lv_obj_t *box = lv_obj_create(metrics_box_);
            lv_obj_remove_style_all(box);
            lv_obj_set_size(box, 250, 56);
            lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLL_CHAIN);

            lv_obj_t *t = lv_label_create(box);
            lv_obj_set_style_text_font(t, &font_ui_14, 0);
            lv_obj_set_style_text_color(t, col(0xD8ECFF), 0);
            lv_label_set_text(t, title);
            lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 2);

            std::string val_line = big_val + (unit_desc.empty() ? "" : (" " + unit_desc));
            lv_obj_t *v = lv_label_create(box);
            lv_obj_set_style_text_font(v, &font_ui_28, 0);
            lv_obj_set_style_text_color(v, lv_color_white(), 0);
            lv_label_set_text(v, val_line.c_str());
            lv_obj_align(v, LV_ALIGN_BOTTOM_MID, 0, -2);
        };

        add_metric("空气质量", snap.valid ? std::to_string(snap.aqi_chn) : "--", snap.aqi_desc);
        add_metric("紫外线", snap.valid ? std::to_string(snap.uv_index) : "--", snap.uv_desc);
        add_metric(snap.wind_dir_cn.empty() ? "风力" : snap.wind_dir_cn.c_str(),
                   snap.valid ? (std::to_string(snap.wind_level) + "级") : "--", "");
        add_metric("相对湿度", snap.valid ? (std::to_string(snap.humidity_pct) + "%") : "--", "");

        if (snap.valid) {
            lv_obj_t *life_card = lv_obj_create(metrics_box_);
            watch_ui::style_card(life_card, 0x2F6DB8, 18, 0x7EB8F5);
            lv_obj_set_size(life_card, 252, 108);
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
            lv_obj_set_style_text_color(ll, lv_color_white(), 0);
            lv_obj_set_style_text_line_space(ll, 5, 0);
            lv_label_set_text(ll, lbuf);
            lv_obj_align(ll, LV_ALIGN_LEFT_MID, 16, 0);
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
            watch_ui::slide_in_x(panel_, 24, 140);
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
    if (init_screen_) {
        lv_screen_load(init_screen_);
    }
    return true;
}
