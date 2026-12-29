/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#include "brookesia/service_helper/network/wifi.hpp"
#include "modules/display/display.hpp"
#include "wifi_setup.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/wifi_provisioning.hpp"

using namespace esp_brookesia;
using WifiHelper = service::helper::Wifi;
using WifiGeneralAction = service::helper::Wifi::GeneralAction;
using WifiGeneralEvent = service::helper::Wifi::GeneralEvent;
using WifiGeneralState = service::helper::Wifi::GeneralState;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;

namespace {

const char *TAG = "ScreenWifi";

constexpr int kScreen = 360;
constexpr int kFieldX = 56;
constexpr int kFieldW = 248;
constexpr int kFieldY = 78;
constexpr int kFieldH = 34;

std::string mask_password(const std::string &pw, bool visible)
{
    return visible ? pw : std::string(pw.size(), '*');
}

} // namespace

ScreenWifi::ScreenWifi()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Wifi))
{
    init_screen_ = lv_screen_active();
    build_ui();

    if (WifiHelper::is_available()) {
        wifi_event_conn_ = WifiHelper::subscribe_event(
            WifiHelper::EventId::GeneralEventHappened,
            [this](const std::string &, const std::string &general_event, bool) {
                Display::get_instance().send_display_task([this, general_event]() {
                    on_wifi_general_event(general_event);
                });
            });
    }
}

ScreenWifi::~ScreenWifi()
{
    wifi_event_conn_.disconnect();
    stop_timers();
    destroy_ui();
}

void ScreenWifi::stop_timers()
{
    if (connection_dialog_) {
        lv_obj_delete(connection_dialog_);
        connection_dialog_ = nullptr;
    }
    close_delete_confirm();
    if (info_timer_ != nullptr) {
        lv_timer_delete(info_timer_);
        info_timer_ = nullptr;
    }
    if (connect_timeout_timer_ != nullptr) {
        lv_timer_delete(connect_timeout_timer_);
        connect_timeout_timer_ = nullptr;
    }
    if (auto_back_timer_ != nullptr) {
        lv_timer_delete(auto_back_timer_);
        auto_back_timer_ = nullptr;
    }
}

void ScreenWifi::close_delete_confirm()
{
    if (delete_modal_) {
        lv_obj_delete(delete_modal_);
        delete_modal_ = nullptr;
    }
}

bool ScreenWifi::on_enter(const std::string &from_state, const std::string &action)
{
    ESP_LOGI(TAG, "entering from %s, action %s", from_state.c_str(), action.c_str());

    stop_timers();
    active_ = true;
    info_mode_ = false;
    info_connected_ = false;
    info_saved_ = false;
    info_locked_ = true;
    info_rssi_ = 0;
    password_visible_ = false;
    password_.clear();
    busy_ = false;
    waiting_disconnect_ = false;
    waiting_start_ = false;

    auto &display = Display::get_instance();
    Display::PendingWifiInfo pending_info = display.take_pending_wifi_info();
    if (!pending_info.ssid.empty()) {
        info_mode_ = true;
        ssid_ = pending_info.ssid;
        info_connected_ = pending_info.is_connected;
        info_saved_ = pending_info.is_saved;
        info_locked_ = pending_info.locked;
        info_rssi_ = pending_info.rssi;
    } else {
        std::string pending = display.take_pending_ssid();
        if (!pending.empty()) {
            ssid_ = pending;
        }
    }

    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    watch_ui::apply_screen_bg(root_);
    const auto &t = watch_ui::theme();
    lv_obj_set_style_bg_color(lv_obj_get_parent(back_label_), lv_color_hex(t.surface), 0);
    lv_obj_set_style_bg_color(lv_obj_get_parent(back_label_), lv_color_hex(t.surface_press), LV_STATE_PRESSED);
    lv_obj_set_style_text_color(back_label_, lv_color_hex(t.text), 0);
    lv_obj_set_style_bg_color(lv_obj_get_parent(ssid_label_), lv_color_hex(t.surface), 0);
    lv_obj_set_style_text_color(ssid_label_, lv_color_hex(t.text), 0);
    lv_obj_set_style_bg_color(field_box_, lv_color_hex(t.surface), 0);
    lv_obj_set_style_border_color(field_box_, lv_color_hex(t.accent), 0);
    lv_obj_set_style_bg_color(info_container_, lv_color_hex(t.surface), 0);
    lv_obj_set_style_text_color(info_lines_, lv_color_hex(t.text), 0);
    lv_obj_set_style_bg_color(info_pw_btn_, lv_color_hex(t.surface), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(info_pw_btn_, 0), lv_color_hex(t.text), 0);
    keyboard_.restyle();
    keyboard_.set_mode(watch_ui::RoundKeyboard::Mode::Lower, true);
    lv_screen_load(root_);
    refresh_title();
    refresh_ssid_row();
    apply_mode();
    refresh_input();

    if (info_mode_) {
        refresh_info();
        if (info_connected_) {
            info_timer_ = lv_timer_create([](lv_timer_t *timer) {
                auto *self = static_cast<ScreenWifi *>(lv_timer_get_user_data(timer));
                if (self && self->active_ && self->info_mode_ && self->info_connected_) {
                    self->refresh_info();
                }
            }, 2000, this);
        }
    }

    return true;
}

bool ScreenWifi::on_exit(const std::string &to_state, const std::string &action)
{
    ESP_LOGI(TAG, "exiting to %s, action %s", to_state.c_str(), action.c_str());

    active_ = false;
    busy_ = false;
    waiting_disconnect_ = false;
    waiting_start_ = false;
    stop_timers();

    if (init_screen_ != nullptr && lv_screen_active() == root_) {
        lv_screen_load(init_screen_);
    }
    return true;
}

void ScreenWifi::build_ui()
{
    const auto &t = watch_ui::theme();
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, kScreen, kScreen);
    lv_obj_set_style_bg_color(root_, lv_color_hex(t.bg), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* Top title / status line (y=18..36, strictly inside safe top chord) */
    title_label_ = lv_label_create(root_);
    lv_obj_set_style_text_font(title_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(title_label_, lv_color_hex(t.text_sub), 0);
    lv_obj_set_width(title_label_, 170);
    lv_label_set_long_mode(title_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 18);
    lv_label_set_text(title_label_, "连接 Wi-Fi");

    /* Back and SSID: keep the 48 px back target above the password field. */
    lv_obj_t *back = lv_button_create(root_);
    lv_obj_set_pos(back, 76, 39);
    lv_obj_set_size(back, 30, 30);
    lv_obj_set_ext_click_area(back, 9);
    lv_obj_set_style_radius(back, 15, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(t.surface), 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(t.surface_press), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_pad_all(back, 0, 0);
    lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(back, [](lv_event_t *) {
        if (Display::get_instance().is_click_allowed()) {
            Display::get_instance().trigger_ui_action("ScrollRight");
        }
    }, LV_EVENT_CLICKED, nullptr);
    back_label_ = lv_label_create(back);
    lv_label_set_text(back_label_, WI_BACK);
    lv_obj_set_style_text_font(back_label_, &font_icons, 0);
    lv_obj_set_style_text_color(back_label_, lv_color_hex(t.text), 0);
    lv_obj_center(back_label_);

    lv_obj_t *ssid_card = lv_obj_create(root_);
    lv_obj_remove_style_all(ssid_card);
    lv_obj_set_pos(ssid_card, 116, 39);
    lv_obj_set_size(ssid_card, 168, 30);
    lv_obj_set_style_radius(ssid_card, 15, 0);
    lv_obj_set_style_bg_color(ssid_card, lv_color_hex(t.surface), 0);
    lv_obj_set_style_bg_opa(ssid_card, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(ssid_card, 10, 0);
    lv_obj_remove_flag(ssid_card, LV_OBJ_FLAG_SCROLLABLE);

    ssid_label_ = lv_label_create(ssid_card);
    lv_obj_set_style_text_font(ssid_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(ssid_label_, lv_color_hex(t.text), 0);
    lv_obj_set_width(ssid_label_, 148);
    lv_label_set_long_mode(ssid_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_center(ssid_label_);

    /* Password field (y=78..112, x=56..304, r_corner = 160.5 <= 172) */
    field_box_ = lv_obj_create(root_);
    lv_obj_remove_style_all(field_box_);
    lv_obj_set_pos(field_box_, kFieldX, kFieldY);
    lv_obj_set_size(field_box_, kFieldW, kFieldH);
    lv_obj_set_style_radius(field_box_, 14, 0);
    lv_obj_set_style_bg_color(field_box_, lv_color_hex(t.surface), 0);
    lv_obj_set_style_bg_opa(field_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(field_box_, 2, 0);
    lv_obj_set_style_border_color(field_box_, lv_color_hex(t.accent), 0);
    lv_obj_set_style_pad_hor(field_box_, 12, 0);
    lv_obj_remove_flag(field_box_, LV_OBJ_FLAG_SCROLLABLE);

    field_label_ = lv_label_create(field_box_);
    lv_obj_set_style_text_font(field_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(field_label_, lv_color_hex(t.text), 0);
    lv_obj_align(field_label_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_label_set_long_mode(field_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(field_label_, kFieldW - 64);

    /* Drawn vector eye toggle button: closed (crossed-out) when hidden, open when visible */
    eye_btn_ = lv_obj_create(field_box_);
    lv_obj_remove_style_all(eye_btn_);
    lv_obj_set_size(eye_btn_, 36, 28);
    lv_obj_align(eye_btn_, LV_ALIGN_RIGHT_MID, 4, 0);
    lv_obj_remove_flag(eye_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(eye_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(eye_btn_, 8);
    lv_obj_add_event_cb(eye_btn_, [](lv_event_t *event) {
        if (!Display::get_instance().is_click_allowed()) return;
        static_cast<ScreenWifi *>(lv_event_get_user_data(event))->toggle_visible();
    }, LV_EVENT_CLICKED, this);

    eye_outline_ = lv_obj_create(eye_btn_);
    lv_obj_remove_style_all(eye_outline_);
    lv_obj_set_size(eye_outline_, 24, 14);
    lv_obj_center(eye_outline_);
    lv_obj_set_style_radius(eye_outline_, 7, 0);
    lv_obj_set_style_bg_opa(eye_outline_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(eye_outline_, 2, 0);
    lv_obj_set_style_border_color(eye_outline_, lv_color_hex(t.text_sub), 0);
    lv_obj_remove_flag(eye_outline_, LV_OBJ_FLAG_CLICKABLE);

    eye_pupil_ = lv_obj_create(eye_outline_);
    lv_obj_remove_style_all(eye_pupil_);
    lv_obj_set_size(eye_pupil_, 6, 6);
    lv_obj_center(eye_pupil_);
    lv_obj_set_style_radius(eye_pupil_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(eye_pupil_, lv_color_hex(t.text_sub), 0);
    lv_obj_set_style_bg_opa(eye_pupil_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye_pupil_, LV_OBJ_FLAG_CLICKABLE);

    static const lv_point_precise_t kEyeSlashPts[2] = {{6, 22}, {30, 6}};
    eye_slash_ = lv_line_create(eye_btn_);
    lv_line_set_points(eye_slash_, kEyeSlashPts, 2);
    lv_obj_set_style_line_width(eye_slash_, 2, 0);
    lv_obj_set_style_line_rounded(eye_slash_, true, 0);
    lv_obj_set_style_line_color(eye_slash_, lv_color_hex(t.text_sub), 0);
    lv_obj_remove_flag(eye_slash_, LV_OBJ_FLAG_CLICKABLE);

    /* Shared big-key multi-mode circular keyboard (y=116..312) */
    keyboard_.create(root_, 116, "连接", {
        .on_char = [this](char c) { append_char(c); },
        .on_backspace = [this]() { backspace(); },
        .on_confirm = [this]() { submit(); },
        .on_mode_changed = {},
    });

    /* Info container (shown for Connected & Saved APs) */
    info_container_ = lv_obj_create(root_);
    lv_obj_remove_style_all(info_container_);
    lv_obj_set_pos(info_container_, 54, 84);
    lv_obj_set_size(info_container_, 252, 122);
    lv_obj_set_style_radius(info_container_, 18, 0);
    lv_obj_set_style_bg_color(info_container_, lv_color_hex(t.surface), 0);
    lv_obj_set_style_bg_opa(info_container_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(info_container_, 14, 0);
    lv_obj_remove_flag(info_container_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(info_container_, LV_OBJ_FLAG_HIDDEN);

    info_lines_ = lv_label_create(info_container_);
    lv_obj_set_style_text_font(info_lines_, &font_ui_14, 0);
    lv_obj_set_style_text_color(info_lines_, lv_color_hex(t.text), 0);
    lv_obj_set_style_text_line_space(info_lines_, 8, 0);
    lv_obj_set_width(info_lines_, 224);

    /* Two 48 px rows with a 4 px gap. */
    info_actions_ = lv_obj_create(root_);
    lv_obj_remove_style_all(info_actions_);
    lv_obj_set_pos(info_actions_, 0, 212);
    lv_obj_set_size(info_actions_, kScreen, 100);
    lv_obj_remove_flag(info_actions_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(info_actions_, LV_OBJ_FLAG_HIDDEN);

    /* Row 1: [断开连接 / 连接网络] + [修改密码] (2x 118x48, gap 8 -> x=58..302) */
    info_primary_btn_ = watch_ui::create_solid_pill(info_actions_, "断开连接", t.surface, t.text, 118, 48, &info_primary_lbl_);
    lv_obj_set_pos(info_primary_btn_, 58, 0);
    lv_obj_add_flag(info_primary_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(info_primary_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWifi *>(lv_event_get_user_data(e));
        if (!self || self->busy_) return;
        if (self->info_connected_) self->disconnect();
        else self->connect_saved_now();
    }, LV_EVENT_CLICKED, this);

    info_pw_btn_ = watch_ui::create_solid_pill(info_actions_, "修改密码", t.surface, t.text, 118, 48);
    lv_obj_set_pos(info_pw_btn_, 184, 0);
    lv_obj_add_flag(info_pw_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(info_pw_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWifi *>(lv_event_get_user_data(e));
        if (self && !self->busy_) self->switch_to_password_mode();
    }, LV_EVENT_CLICKED, this);

    /* Row 2: [删除此 Wi-Fi] (164x48, y=264..312) */
    info_del_btn_ = watch_ui::create_solid_pill(info_actions_, "删除此 Wi-Fi", 0xAD1842, 0xFFFFFF, 164, 48);
    lv_obj_set_pos(info_del_btn_, (kScreen - 164) / 2, 52);
    lv_obj_add_flag(info_del_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(info_del_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenWifi *>(lv_event_get_user_data(e));
        if (self && !self->busy_) self->show_delete_confirm();
    }, LV_EVENT_CLICKED, this);
}

void ScreenWifi::destroy_ui()
{
    keyboard_.destroy();
    close_delete_confirm();
    if (connection_dialog_) {
        lv_obj_delete(connection_dialog_);
        connection_dialog_ = nullptr;
    }
    if (root_ != nullptr) {
        if (lv_screen_active() == root_ && init_screen_ != nullptr) {
            lv_screen_load(init_screen_);
        }
        lv_obj_delete(root_);
    }
    root_ = nullptr;
    back_label_ = title_label_ = ssid_label_ = nullptr;
    field_box_ = field_label_ = eye_btn_ = eye_outline_ = eye_pupil_ = eye_slash_ = nullptr;
    info_container_ = info_lines_ = info_actions_ = nullptr;
    info_primary_btn_ = info_primary_lbl_ = info_pw_btn_ = info_del_btn_ = nullptr;
    init_screen_ = nullptr;
}

void ScreenWifi::show_connection_dialog(const char *text, bool awaiting)
{
    if (connection_dialog_) lv_obj_delete(connection_dialog_);
    const auto &theme = watch_ui::theme();
    connection_dialog_ = lv_obj_create(root_);
    lv_obj_remove_style_all(connection_dialog_);
    lv_obj_set_size(connection_dialog_, 360, 360);
    lv_obj_set_style_bg_color(connection_dialog_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(connection_dialog_, LV_OPA_80, 0);
    lv_obj_remove_flag(connection_dialog_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(connection_dialog_, LV_OBJ_FLAG_CLICKABLE);

    auto *card = lv_obj_create(connection_dialog_);
    watch_ui::apply_theme_card(card, true, 22);
    lv_obj_set_size(card, 232, 138);
    lv_obj_center(card);
    auto *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(awaiting ? theme.text : theme.success), 0);
    lv_label_set_text(title, text);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -20);
    auto *network = lv_label_create(card);
    lv_obj_set_width(network, 198);
    lv_label_set_long_mode(network, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(network, &font_ui_14, 0);
    lv_obj_set_style_text_color(network, lv_color_hex(theme.text_sub), 0);
    lv_obj_set_style_text_align(network, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(network, watch_ui::sanitize_text(ssid_, &font_ui_14).c_str());
    lv_obj_align(network, LV_ALIGN_CENTER, 0, 20);
}

void ScreenWifi::show_delete_confirm()
{
    close_delete_confirm();
    if (!root_) return;
    const auto &t = watch_ui::theme();

    delete_modal_ = lv_obj_create(root_);
    lv_obj_remove_style_all(delete_modal_);
    lv_obj_set_size(delete_modal_, 360, 360);
    lv_obj_set_style_bg_color(delete_modal_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(delete_modal_, LV_OPA_80, 0);
    lv_obj_add_flag(delete_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(delete_modal_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(delete_modal_);
    watch_ui::apply_theme_card(card, true, 22);
    lv_obj_set_size(card, 248, 166);
    lv_obj_center(card);

    lv_obj_t *ttl = lv_label_create(card);
    lv_obj_set_style_text_font(ttl, &font_ui_20, 0);
    lv_obj_set_style_text_color(ttl, lv_color_hex(t.danger), 0);
    lv_label_set_text(ttl, "删除已保存 Wi-Fi？");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *sub = lv_label_create(card);
    lv_obj_set_width(sub, 212);
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(sub, &font_ui_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(t.text_sub), 0);
    lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(sub, watch_ui::sanitize_text(ssid_, &font_ui_14).c_str());
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 56);

    lv_obj_t *cancel = watch_ui::create_solid_pill(card, "取消", t.surface, t.text, 96, 38);
    lv_obj_set_pos(cancel, 22, 110);
    lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cancel, [](lv_event_t *e) {
        if (auto *self = static_cast<ScreenWifi *>(lv_event_get_user_data(e))) {
            self->close_delete_confirm();
        }
    }, LV_EVENT_CLICKED, this);

    lv_obj_t *confirm = watch_ui::create_solid_pill(card, "删除", t.danger, 0xFFFFFF, 100, 38);
    lv_obj_set_pos(confirm, 126, 110);
    lv_obj_add_flag(confirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(confirm, [](lv_event_t *e) {
        if (auto *self = static_cast<ScreenWifi *>(lv_event_get_user_data(e))) {
            self->close_delete_confirm();
            self->delete_saved_network();
        }
    }, LV_EVENT_CLICKED, this);
}

void ScreenWifi::set_status(const char *text, uint32_t color_hex)
{
    if (connection_dialog_) {
        lv_obj_delete(connection_dialog_);
        connection_dialog_ = nullptr;
    }
    if (title_label_ != nullptr) {
        if (text && text[0]) {
            lv_label_set_text(title_label_, text);
            lv_obj_set_style_text_color(title_label_, lv_color_hex(color_hex), 0);
        } else {
            refresh_title();
        }
    }
}

void ScreenWifi::refresh_title()
{
    if (title_label_ != nullptr) {
        lv_label_set_text(title_label_, info_mode_ ? "Wi-Fi 信息" : "连接 Wi-Fi");
        lv_obj_set_style_text_color(title_label_, lv_color_hex(watch_ui::theme().text_sub), 0);
    }
}

void ScreenWifi::refresh_ssid_row()
{
    if (ssid_label_ != nullptr) {
        const auto name = watch_ui::sanitize_text(ssid_, &font_ui_14);
        lv_label_set_text(ssid_label_, name.empty() ? "-" : name.c_str());
    }
}

void ScreenWifi::refresh_input()
{
    if (field_label_ == nullptr) return;
    const auto &t = watch_ui::theme();
    std::string shown = mask_password(password_, password_visible_);
    if (shown.empty()) {
        lv_label_set_text(field_label_, "输入密码");
        lv_obj_set_style_text_color(field_label_, lv_color_hex(t.text_sub), 0);
    } else {
        lv_label_set_text(field_label_, shown.c_str());
        lv_obj_set_style_text_color(field_label_, lv_color_hex(t.text), 0);
    }
    if (eye_outline_ != nullptr) {
        lv_obj_set_style_border_color(eye_outline_, lv_color_hex(password_visible_ ? t.accent : t.text_sub), 0);
    }
    if (eye_pupil_ != nullptr) {
        lv_obj_set_style_bg_color(eye_pupil_, lv_color_hex(password_visible_ ? 0xFFFFFF : t.text_sub), 0);
        if (password_visible_) lv_obj_remove_flag(eye_pupil_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(eye_pupil_, LV_OBJ_FLAG_HIDDEN);
    }
    if (eye_slash_ != nullptr) {
        lv_obj_set_style_line_color(eye_slash_, lv_color_hex(t.text_sub), 0);
        if (password_visible_) lv_obj_add_flag(eye_slash_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(eye_slash_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenWifi::refresh_info()
{
    if (!info_mode_ || !info_lines_) return;

    char text[192];
    if (info_connected_) {
        std::string ip = "-";
        std::string gw = "-";
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif != nullptr) {
            esp_netif_ip_info_t info = {};
            if (esp_netif_get_ip_info(netif, &info) == ESP_OK) {
                char buf[24];
                snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
                ip = buf;
                snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.gw));
                gw = buf;
            }
        }
        int rssi = info_rssi_;
        wifi_ap_record_t ap = {};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
        }
        snprintf(text, sizeof(text), "状态: 已连接\nIP: %s\n网关: %s\n信号: %d dBm",
                 ip.c_str(), gw.c_str(), rssi);
    } else {
        snprintf(text, sizeof(text), "状态: 已保存（未连接）\n信号: %d dBm\n安全: %s",
                 info_rssi_, info_locked_ ? "WPA 加密" : "开放网络");
    }
    lv_label_set_text(info_lines_, text);
}

void ScreenWifi::switch_to_password_mode(const char *status_hint)
{
    if (info_timer_) {
        lv_timer_delete(info_timer_);
        info_timer_ = nullptr;
    }
    info_mode_ = false;
    password_.clear();
    password_visible_ = false;
    apply_mode();
    refresh_input();
    if (status_hint && status_hint[0]) {
        set_status(status_hint, watch_ui::theme().danger);
    } else {
        refresh_title();
    }
}

void ScreenWifi::append_char(char c)
{
    if (busy_ || password_.size() >= 63) return;
    password_.push_back(c);
    refresh_input();
    refresh_title();
}

void ScreenWifi::backspace()
{
    if (busy_ || password_.empty()) return;
    password_.pop_back();
    refresh_input();
}

void ScreenWifi::toggle_visible()
{
    password_visible_ = !password_visible_;
    refresh_input();
}

void ScreenWifi::on_wifi_general_event(const std::string &general_event)
{
    if (!active_ || !busy_) return;
    WifiGeneralEvent evt = WifiGeneralEvent::Max;
    if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(general_event, evt)) return;
    ESP_LOGI(TAG, "wifi event while connecting: %s", general_event.c_str());

    if (evt == WifiGeneralEvent::Disconnected && waiting_disconnect_) {
        waiting_disconnect_ = false;
        WifiHelper::call_function_async(
            WifiHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Connect));
        return;
    }
    if (evt == WifiGeneralEvent::Started && waiting_start_) {
        waiting_start_ = false;
        WifiHelper::call_function_async(
            WifiHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Connect));
        return;
    }
    if (evt == WifiGeneralEvent::Connected) {
        busy_ = false;
        waiting_disconnect_ = false;
        waiting_start_ = false;
        if (connect_timeout_timer_ != nullptr) {
            lv_timer_delete(connect_timeout_timer_);
            connect_timeout_timer_ = nullptr;
        }
        show_connection_dialog("Wi-Fi 已连接", false);
        keyboard_.set_confirm_text("连接");
        auto_back_timer_ = lv_timer_create([](lv_timer_t *timer) {
            auto *self = static_cast<ScreenWifi *>(lv_timer_get_user_data(timer));
            if (self != nullptr) {
                self->auto_back_timer_ = nullptr;
                if (self->active_) {
                    auto &display = Display::get_instance();
                    if (WifiProvisioning::get_instance().finish_first_manual_setup()) {
                        std::string target;
                        std::string error;
                        display.open_app("emote", target, error);
                    } else {
                        display.trigger_ui_action("ScrollRight");
                    }
                }
            }
        }, 1100, this);
        lv_timer_set_repeat_count(auto_back_timer_, 1);
    } else if (evt == WifiGeneralEvent::Disconnected) {
        busy_ = false;
        waiting_start_ = false;
        if (connect_timeout_timer_ != nullptr) {
            lv_timer_delete(connect_timeout_timer_);
            connect_timeout_timer_ = nullptr;
        }
        keyboard_.set_confirm_text("重试");
        if (info_mode_) {
            switch_to_password_mode("连接失败，请重输密码");
        } else {
            set_status("连接失败，请检查密码", watch_ui::theme().danger);
        }
    }
}

void ScreenWifi::submit()
{
    if (busy_) return;
    if (ssid_.empty()) {
        set_status("请先选择网络", watch_ui::theme().danger);
        return;
    }
    if (!password_.empty() && password_.size() < 8) {
        set_status("密码至少 8 位", watch_ui::theme().danger);
        return;
    }
    connect_with_password(password_);
}

void ScreenWifi::connect_with_password(const std::string &pw)
{
    if (busy_ || ssid_.empty()) return;
    busy_ = true;
    waiting_disconnect_ = false;
    waiting_start_ = false;
    show_connection_dialog("正在连接 Wi-Fi…", true);
    keyboard_.set_confirm_text("连接中");

    if (connect_timeout_timer_ != nullptr) {
        lv_timer_delete(connect_timeout_timer_);
    }
    connect_timeout_timer_ = lv_timer_create([](lv_timer_t *timer) {
        auto *self = static_cast<ScreenWifi *>(lv_timer_get_user_data(timer));
        if (self != nullptr) {
            self->connect_timeout_timer_ = nullptr;
            if (self->active_ && self->busy_) {
                self->busy_ = false;
                self->waiting_disconnect_ = false;
                self->waiting_start_ = false;
                self->keyboard_.set_confirm_text("连接");
                if (self->info_mode_) {
                    self->switch_to_password_mode("连接超时，请重输密码");
                } else {
                    self->set_status("连接超时，请重试", watch_ui::theme().danger);
                }
            }
        }
    }, 15000, this);
    lv_timer_set_repeat_count(connect_timeout_timer_, 1);

    ESP_LOGI(TAG, "async connecting to '%s' (pw_len=%u)", ssid_.c_str(), (unsigned)pw.size());
    WifiHelper::call_function_async(
        WifiHelper::FunctionId::SetConnectAp, ssid_, pw,
        [this](service::FunctionResult &&res) {
            if (!res.success) {
                Display::get_instance().send_display_task([this]() {
                    if (!active_) return;
                    busy_ = false;
                    keyboard_.set_confirm_text("连接");
                    set_status("保存配置失败", watch_ui::theme().danger);
                });
                return;
            }
            WifiHelper::call_function_async(
                WifiHelper::FunctionId::GetGeneralState,
                [this](service::FunctionResult &&st_res) {
                    WifiGeneralState st = WifiGeneralState::Started;
                    if (st_res.success && st_res.has_data()) {
                        (void)BROOKESIA_DESCRIBE_STR_TO_ENUM(st_res.get_data<std::string>(), st);
                    }
                    Display::get_instance().send_display_task([this, st]() {
                        if (!active_ || !busy_) return;
                        if (st == WifiGeneralState::Connected || st == WifiGeneralState::Connecting) {
                            waiting_disconnect_ = true;
                            WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Disconnect));
                        } else if (st == WifiGeneralState::Started) {
                            WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Connect));
                        } else {
                            waiting_start_ = true;
                            WifiHelper::call_function_async(
                                WifiHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Start));
                        }
                    });
                });
        });
}

void ScreenWifi::connect_saved_now()
{
    if (busy_ || ssid_.empty() || !WifiHelper::is_available()) return;
    const std::string target_ssid = ssid_;
    WifiHelper::call_function_async(
        WifiHelper::FunctionId::GetConnectedAps,
        [this, target_ssid](service::FunctionResult &&res) {
            std::string found_pw;
            bool found = false;
            if (res.success && res.has_data()) {
                std::vector<WifiHelper::ConnectApInfo> saved;
                if (BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::array>(), saved)) {
                    for (const auto &ap : saved) {
                        if (ap.ssid == target_ssid) {
                            found_pw = ap.password;
                            found = true;
                            break;
                        }
                    }
                }
            }
            Display::get_instance().send_display_task([this, found, found_pw = std::move(found_pw)]() {
                if (!active_) return;
                if (found) connect_with_password(found_pw);
                else switch_to_password_mode("未找到已存密码");
            });
        });
}

void ScreenWifi::disconnect()
{
    ESP_LOGI(TAG, "disconnect %s", ssid_.c_str());
    WifiHelper::call_function_async(WifiHelper::FunctionId::TriggerGeneralAction,
                                    BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Disconnect));
    Display::get_instance().trigger_ui_action("ScrollRight");
}

void ScreenWifi::delete_saved_network()
{
    if (ssid_.empty() || !WifiHelper::is_available()) return;
    const std::string target = ssid_;
    const bool was_connected = info_connected_;
    ESP_LOGI(TAG, "removing saved AP: %s", target.c_str());

    if (was_connected) {
        WifiHelper::call_function_async(WifiHelper::FunctionId::TriggerGeneralAction,
                                        BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Disconnect));
    }
    WifiHelper::call_function_async(
        WifiHelper::FunctionId::RemoveConnectedAp, target,
        [this](service::FunctionResult &&) {
            Display::get_instance().send_display_task([this]() {
                if (active_) {
                    Display::get_instance().trigger_ui_action("ScrollRight");
                }
            });
        });
}

void ScreenWifi::apply_mode()
{
    const auto &t = watch_ui::theme();
    if (info_mode_) {
        keyboard_.set_visible(false);
        if (field_box_) lv_obj_add_flag(field_box_, LV_OBJ_FLAG_HIDDEN);
        if (info_container_) lv_obj_remove_flag(info_container_, LV_OBJ_FLAG_HIDDEN);
        if (info_actions_) lv_obj_remove_flag(info_actions_, LV_OBJ_FLAG_HIDDEN);
        if (info_primary_btn_ && info_primary_lbl_) {
            if (info_connected_) {
                lv_label_set_text(info_primary_lbl_, "断开连接");
                lv_obj_set_style_bg_color(info_primary_btn_, lv_color_hex(t.surface_hi), 0);
                lv_obj_set_style_text_color(info_primary_lbl_, lv_color_hex(t.text), 0);
            } else {
                lv_label_set_text(info_primary_lbl_, "连接网络");
                lv_obj_set_style_bg_color(info_primary_btn_, lv_color_hex(t.accent), 0);
                lv_obj_set_style_text_color(info_primary_lbl_, lv_color_hex(t.accent_fg), 0);
            }
        }
        if (info_del_btn_) {
            lv_obj_set_flag(info_del_btn_, LV_OBJ_FLAG_HIDDEN, !(info_saved_ || info_connected_));
        }
        refresh_title();
    } else {
        keyboard_.set_visible(true);
        keyboard_.set_confirm_text("连接");
        if (field_box_) lv_obj_remove_flag(field_box_, LV_OBJ_FLAG_HIDDEN);
        if (info_container_) lv_obj_add_flag(info_container_, LV_OBJ_FLAG_HIDDEN);
        if (info_actions_) lv_obj_add_flag(info_actions_, LV_OBJ_FLAG_HIDDEN);
        refresh_title();
    }
}

void ScreenWifi::dump_screenshot()
{
    dump_screen_jpeg("SHOTW");
}
