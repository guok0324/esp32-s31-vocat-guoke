/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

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

constexpr uint32_t C_BG = watch_ui::C_BG;
constexpr uint32_t C_CARD = watch_ui::C_SURFACE;
constexpr uint32_t C_KEY = watch_ui::C_TRACK;
constexpr uint32_t C_KEY_HI = watch_ui::C_SURFACE_HI;
constexpr uint32_t C_TEXT = watch_ui::C_TEXT;
constexpr uint32_t C_DIM = watch_ui::C_SUB;
constexpr uint32_t C_BLUE = watch_ui::C_BLUE;
constexpr uint32_t C_GREEN = watch_ui::C_GREEN;
constexpr uint32_t C_RED = 0xF87171;

/* Round-panel safe zone (r <= 168):
   Row 0 (y=148..178): 10 keys * 29 + 9 * 3 = 317 px -> x = 21..338 (r_corner = 162)
   Row 3 (y=247..277): 4 control keys, total 248 px -> x = 56..304 (r_corner = 157)
   Bottom button (y=288..328): 140x40 -> x = 110..250 (r_corner = 163.7) */
constexpr int kKeyW = 29;
constexpr int kKeyH = 30;
constexpr int kKeyGap = 3;
constexpr int kKbY = 148;

constexpr int kFieldX = 52;
constexpr int kFieldW = 256;
constexpr int kFieldY = 82;
constexpr int kFieldH = 42;

const char *kRowsLower[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
const char *kRowsUpper[3] = {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
const char *kRowsSymbols[3] = {"1234567890", "-_+=:;()/?", "!@#$%^&*.,"};

std::string mask_password(const std::string &pw, bool visible)
{
    if (visible) {
        return pw;
    }
    return std::string(pw.size(), '*');
}

lv_obj_t *make_key(lv_obj_t *parent, const char *text, const lv_font_t *font,
                   lv_coord_t x, lv_coord_t y, lv_coord_t w,
                   lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, kKeyH);
    lv_obj_set_style_radius(btn, 7, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(C_KEY), 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(C_KEY_HI), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    if (cb != nullptr) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);
    }

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(label);
    return btn;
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
            [this](const std::string &event_name, const std::string &general_event, bool is_unexpected) {
                (void)event_name;
                (void)is_unexpected;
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

bool ScreenWifi::on_enter(const std::string &from_state, const std::string &action)
{
    ESP_LOGI(TAG, "entering from %s, action %s", from_state.c_str(), action.c_str());

    stop_timers();
    active_ = true;
    info_mode_ = false;
    password_visible_ = false;
    password_.clear();
    key_mode_ = KeyMode::Lower;
    busy_ = false;
    waiting_disconnect_ = false;
    waiting_start_ = false;

    auto &display = Display::get_instance();
    std::string info_ssid = display.take_pending_info_ssid();
    if (!info_ssid.empty()) {
        info_mode_ = true;
        ssid_ = info_ssid;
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
    lv_screen_load(root_);
    build_keyboard();
    refresh_title();
    refresh_ssid_row();
    apply_mode();
    refresh_input();
    set_status("", C_DIM);

    if (info_mode_) {
        refresh_info();
        info_timer_ = lv_timer_create([](lv_timer_t *timer) {
            auto *self = static_cast<ScreenWifi *>(lv_timer_get_user_data(timer));
            if (self != nullptr && self->active_) {
                self->refresh_info();
            }
        }, 2000, this);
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
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, kScreen, kScreen);
    lv_obj_set_style_bg_color(root_, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    title_label_ = lv_label_create(root_);
    lv_obj_set_style_text_font(title_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(title_label_, lv_color_hex(C_DIM), 0);
    lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 16);
    lv_label_set_text(title_label_, "连接 Wi-Fi");

    /* Back button + SSID pill side-by-side inside upper round safe zone */
    lv_obj_t *back = lv_button_create(root_);
    lv_obj_set_pos(back, 54, 40);
    lv_obj_set_size(back, 34, 34);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(C_KEY_HI), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_pad_all(back, 0, 0);
    lv_obj_remove_flag(back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(back, [](lv_event_t *event) {
        (void)event;
        Display::get_instance().trigger_ui_action("ScrollRight");
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *back_label = lv_label_create(back);
    lv_label_set_text(back_label, WI_BACK);
    lv_obj_set_style_text_font(back_label, &font_icons, 0);
    lv_obj_set_style_text_color(back_label, lv_color_hex(C_TEXT), 0);
    lv_obj_center(back_label);

    lv_obj_t *ssid_card = lv_obj_create(root_);
    lv_obj_remove_style_all(ssid_card);
    lv_obj_set_pos(ssid_card, 96, 42);
    lv_obj_set_size(ssid_card, 210, 30);
    lv_obj_set_style_radius(ssid_card, 15, 0);
    lv_obj_set_style_bg_color(ssid_card, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(ssid_card, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(ssid_card, 12, 0);
    lv_obj_remove_flag(ssid_card, LV_OBJ_FLAG_SCROLLABLE);

    ssid_label_ = lv_label_create(ssid_card);
    lv_obj_set_style_text_font(ssid_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(ssid_label_, lv_color_hex(C_TEXT), 0);
    lv_obj_set_width(ssid_label_, 186);
    lv_label_set_long_mode(ssid_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_center(ssid_label_);

    /* Password field */
    field_box_ = lv_obj_create(root_);
    lv_obj_remove_style_all(field_box_);
    lv_obj_set_pos(field_box_, kFieldX, kFieldY);
    lv_obj_set_size(field_box_, kFieldW, kFieldH);
    lv_obj_set_style_radius(field_box_, 12, 0);
    lv_obj_set_style_bg_color(field_box_, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(field_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(field_box_, 2, 0);
    lv_obj_set_style_border_color(field_box_, lv_color_hex(C_BLUE), 0);
    lv_obj_set_style_pad_hor(field_box_, 12, 0);
    lv_obj_remove_flag(field_box_, LV_OBJ_FLAG_SCROLLABLE);

    field_label_ = lv_label_create(field_box_);
    lv_obj_set_style_text_font(field_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(field_label_, lv_color_hex(C_TEXT), 0);
    lv_obj_align(field_label_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_label_set_long_mode(field_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(field_label_, kFieldW - 76);

    eye_label_ = lv_label_create(field_box_);
    lv_label_set_text(eye_label_, "显示");
    lv_obj_set_style_text_font(eye_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(eye_label_, lv_color_hex(C_BLUE), 0);
    lv_obj_align(eye_label_, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_flag(eye_label_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(eye_label_, [](lv_event_t *event) {
        static_cast<ScreenWifi *>(lv_event_get_user_data(event))->toggle_visible();
    }, LV_EVENT_CLICKED, this);

    status_label_ = lv_label_create(root_);
    lv_obj_set_style_text_font(status_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(status_label_, lv_color_hex(C_DIM), 0);
    lv_obj_align(status_label_, LV_ALIGN_TOP_MID, 0, 128);
    lv_label_set_text(status_label_, "");

    /* 4-row keyboard */
    kb_container_ = lv_obj_create(root_);
    lv_obj_remove_style_all(kb_container_);
    lv_obj_set_pos(kb_container_, 0, kKbY);
    lv_obj_set_size(kb_container_, kScreen, 4 * (kKeyH + kKeyGap));
    lv_obj_remove_flag(kb_container_, LV_OBJ_FLAG_SCROLLABLE);

    /* Bottom connect / disconnect button strictly inside r <= 168 */
    connect_arc_ = lv_button_create(root_);
    lv_obj_set_pos(connect_arc_, 110, 288);
    lv_obj_set_size(connect_arc_, 140, 40);
    lv_obj_set_style_radius(connect_arc_, 20, 0);
    lv_obj_set_style_bg_color(connect_arc_, lv_color_hex(C_BLUE), 0);
    lv_obj_set_style_bg_color(connect_arc_, lv_color_hex(0x2563EB), LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(connect_arc_, 0, 0);
    lv_obj_remove_flag(connect_arc_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(connect_arc_, [](lv_event_t *event) {
        auto *self = static_cast<ScreenWifi *>(lv_event_get_user_data(event));
        if (self == nullptr) {
            return;
        }
        if (self->info_mode_) {
            self->disconnect();
        } else {
            self->submit();
        }
    }, LV_EVENT_CLICKED, this);

    connect_label_ = lv_label_create(connect_arc_);
    lv_obj_set_style_text_font(connect_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(connect_label_, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(connect_label_, "连接");
    lv_obj_center(connect_label_);

    /* Info container (shown in connected-AP info mode) */
    info_container_ = lv_obj_create(root_);
    lv_obj_remove_style_all(info_container_);
    lv_obj_set_pos(info_container_, kFieldX, 96);
    lv_obj_set_size(info_container_, kFieldW, 170);
    lv_obj_set_style_radius(info_container_, 16, 0);
    lv_obj_set_style_bg_color(info_container_, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(info_container_, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(info_container_, 16, 0);
    lv_obj_remove_flag(info_container_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(info_container_, LV_OBJ_FLAG_HIDDEN);

    info_lines_ = lv_label_create(info_container_);
    lv_obj_set_style_text_font(info_lines_, &font_ui_14, 0);
    lv_obj_set_style_text_color(info_lines_, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_line_space(info_lines_, 10, 0);
    lv_obj_set_width(info_lines_, kFieldW - 32);

    build_keyboard();
}

void ScreenWifi::destroy_ui()
{
    if (root_ != nullptr) {
        if (lv_screen_active() == root_ && init_screen_ != nullptr) {
            lv_screen_load(init_screen_);
        }
        lv_obj_delete(root_);
    }
    root_ = nullptr;
    title_label_ = ssid_label_ = nullptr;
    field_box_ = field_label_ = eye_label_ = nullptr;
    status_label_ = kb_container_ = nullptr;
    info_container_ = info_lines_ = nullptr;
    connect_arc_ = connect_label_ = nullptr;
    init_screen_ = nullptr;
}

void ScreenWifi::build_keyboard()
{
    if (kb_container_ == nullptr) {
        return;
    }
    lv_obj_clean(kb_container_);

    const char **rows = (key_mode_ == KeyMode::Lower)
                        ? kRowsLower
                        : ((key_mode_ == KeyMode::Upper) ? kRowsUpper : kRowsSymbols);

    for (int r = 0; r < 3; ++r) {
        const char *row = rows[r];
        const int row_len = static_cast<int>(strlen(row));
        const int row_w = row_len * (kKeyW + kKeyGap) - kKeyGap;
        const int row_x = (kScreen - row_w) / 2;
        for (int i = 0; i < row_len; ++i) {
            char text[2] = {row[i], '\0'};
            lv_obj_t *btn = make_key(kb_container_, text, &font_ui_20,
                                     row_x + i * (kKeyW + kKeyGap),
                                     r * (kKeyH + kKeyGap), kKeyW, nullptr, nullptr);
            /* Pack char value directly into pointer (zero dynamic allocation / zero leak). */
            lv_obj_set_user_data(btn, reinterpret_cast<void *>(static_cast<uintptr_t>(static_cast<unsigned char>(row[i]))));
            lv_obj_add_event_cb(btn, [](lv_event_t *event) {
                uintptr_t code = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_target_obj(event)));
                if (code != 0) {
                    static_cast<ScreenWifi *>(lv_event_get_user_data(event))->append_char(static_cast<char>(code));
                }
            }, LV_EVENT_CLICKED, this);
        }
    }

    /* Row 3 (248 px centered -> x=56..304, strictly inside round glass):
       [大小写 54] [123/abc 54] [空格 74] [退格 54] with 4px gaps = 248 px */
    const int row3_y = 3 * (kKeyH + kKeyGap);
    int x = 56;
    const char *case_txt = (key_mode_ == KeyMode::Upper) ? "abc" : "ABC";
    make_key(kb_container_, case_txt, &font_ui_14, x, row3_y, 54, [](lv_event_t *e) {
        static_cast<ScreenWifi *>(lv_event_get_user_data(e))->toggle_case();
    }, this);
    x += 54 + 4;

    const char *sym_txt = (key_mode_ == KeyMode::Symbols) ? "字母" : "123";
    make_key(kb_container_, sym_txt, &font_ui_14, x, row3_y, 54, [](lv_event_t *e) {
        static_cast<ScreenWifi *>(lv_event_get_user_data(e))->toggle_symbols();
    }, this);
    x += 54 + 4;

    make_key(kb_container_, "空格", &font_ui_14, x, row3_y, 74, [](lv_event_t *e) {
        static_cast<ScreenWifi *>(lv_event_get_user_data(e))->append_char(' ');
    }, this);
    x += 74 + 4;

    make_key(kb_container_, "退格", &font_ui_14, x, row3_y, 54, [](lv_event_t *e) {
        static_cast<ScreenWifi *>(lv_event_get_user_data(e))->backspace();
    }, this);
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
    lv_obj_set_size(card, 228, 142);
    lv_obj_center(card);
    auto *title = lv_label_create(card);
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(awaiting ? theme.text : theme.success), 0);
    lv_label_set_text(title, text);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -21);
    auto *network = lv_label_create(card);
    lv_obj_set_width(network, 196);
    lv_label_set_long_mode(network, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(network, &font_ui_14, 0);
    lv_obj_set_style_text_color(network, lv_color_hex(theme.text_sub), 0);
    lv_obj_set_style_text_align(network, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(network, watch_ui::sanitize_text(ssid_, &font_ui_14).c_str());
    lv_obj_align(network, LV_ALIGN_CENTER, 0, 20);
}

void ScreenWifi::set_status(const char *text, uint32_t color_hex)
{
    if (connection_dialog_) {
        lv_obj_delete(connection_dialog_);
        connection_dialog_ = nullptr;
    }
    if (status_label_ != nullptr) {
        lv_label_set_text(status_label_, text ? text : "");
        lv_obj_set_style_text_color(status_label_, lv_color_hex(color_hex), 0);
    }
}

void ScreenWifi::refresh_title()
{
    if (title_label_ != nullptr) {
        lv_label_set_text(title_label_, info_mode_ ? "Wi-Fi 信息" : "连接 Wi-Fi");
    }
}

void ScreenWifi::refresh_ssid_row()
{
    if (ssid_label_ != nullptr) {

        const auto name = watch_ui::sanitize_text(ssid_, &font_ui_20);
        lv_label_set_text(ssid_label_, name.empty() ? "-" : name.c_str());
    }
}

void ScreenWifi::refresh_input()
{
    if (field_label_ == nullptr) {
        return;
    }
    std::string shown = mask_password(password_, password_visible_);
    if (shown.empty()) {
        lv_label_set_text(field_label_, "输入密码");
        lv_obj_set_style_text_color(field_label_, lv_color_hex(C_DIM), 0);
    } else {
        lv_label_set_text(field_label_, shown.c_str());
        lv_obj_set_style_text_color(field_label_, lv_color_hex(C_TEXT), 0);
    }
    if (eye_label_ != nullptr) {
        lv_label_set_text(eye_label_, password_visible_ ? "隐藏" : "显示");
    }
}

void ScreenWifi::refresh_info()
{
    if (!info_mode_) {
        return;
    }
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
    int rssi = 0;
    wifi_ap_record_t ap = {};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }
    char text[192];
    snprintf(text, sizeof(text), "状态: 已连接\nIP: %s\n网关: %s\n信号: %d dBm", ip.c_str(), gw.c_str(), rssi);
    if (info_lines_ != nullptr) {
        lv_label_set_text(info_lines_, text);
    }
}

void ScreenWifi::append_char(char c)
{
    if (busy_ || password_.size() >= 63) {
        return;
    }
    password_.push_back(c);
    refresh_input();
}

void ScreenWifi::backspace()
{
    if (busy_ || password_.empty()) {
        return;
    }
    password_.pop_back();
    refresh_input();
}

void ScreenWifi::toggle_visible()
{
    password_visible_ = !password_visible_;
    refresh_input();
}

void ScreenWifi::toggle_case()
{
    if (busy_) {
        return;
    }
    key_mode_ = (key_mode_ == KeyMode::Upper) ? KeyMode::Lower : KeyMode::Upper;
    build_keyboard();
}

void ScreenWifi::toggle_symbols()
{
    if (busy_) {
        return;
    }
    key_mode_ = (key_mode_ == KeyMode::Symbols) ? KeyMode::Lower : KeyMode::Symbols;
    build_keyboard();
}

void ScreenWifi::on_wifi_general_event(const std::string &general_event)
{
    if (!active_ || !busy_) {
        return;
    }
    WifiGeneralEvent evt = WifiGeneralEvent::Max;
    if (!BROOKESIA_DESCRIBE_STR_TO_ENUM(general_event, evt)) {
        return;
    }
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
        if (connect_label_ != nullptr) {
            lv_label_set_text(connect_label_, "已连接");
        }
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
        }, 1200, this);
        lv_timer_set_repeat_count(auto_back_timer_, 1);
    } else if (evt == WifiGeneralEvent::Disconnected) {
        busy_ = false;
        waiting_start_ = false;
        if (connect_timeout_timer_ != nullptr) {
            lv_timer_delete(connect_timeout_timer_);
            connect_timeout_timer_ = nullptr;
        }
        set_status("连接失败, 请检查密码", C_RED);
        if (connect_label_ != nullptr) {
            lv_label_set_text(connect_label_, "重试");
        }
    }
}

void ScreenWifi::submit()
{
    if (busy_) {
        return;
    }
    if (ssid_.empty()) {
        set_status("请先选择网络", C_RED);
        return;
    }
    /* Allow empty password for open APs; WPA/WPA2 requires >= 8 chars. */
    if (!password_.empty() && password_.size() < 8) {
        set_status("密码至少 8 位", C_RED);
        return;
    }

    busy_ = true;
    waiting_disconnect_ = false;
    waiting_start_ = false;
    show_connection_dialog("正在连接 Wi-Fi…", true);
    if (connect_label_ != nullptr) {
        lv_label_set_text(connect_label_, "连接中");
    }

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
                self->set_status("连接超时, 请重试", C_RED);
                if (self->connect_label_ != nullptr) {
                    lv_label_set_text(self->connect_label_, "连接");
                }
            }
        }
    }, 15000, this);
    lv_timer_set_repeat_count(connect_timeout_timer_, 1);

    ESP_LOGI(TAG, "async connecting to '%s' (pw_len=%u)", ssid_.c_str(), (unsigned)password_.size());
    /* 100% async chain: SetConnectAp -> GetGeneralState -> Disconnect (if connected) -> Connect */
    WifiHelper::call_function_async(
        WifiHelper::FunctionId::SetConnectAp, ssid_, password_,
        [this](service::FunctionResult &&res) {
            if (!res.success) {
                Display::get_instance().send_display_task([this]() {
                    if (!active_) return;
                    busy_ = false;
                    set_status("保存配置失败", C_RED);
                    if (connect_label_ != nullptr) lv_label_set_text(connect_label_, "连接");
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
                        if (!active_ || !busy_) {
                            return;
                        }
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

void ScreenWifi::disconnect()
{
    ESP_LOGI(TAG, "disconnect %s", ssid_.c_str());
    WifiHelper::call_function_async(WifiHelper::FunctionId::TriggerGeneralAction,
                                    BROOKESIA_DESCRIBE_TO_STR(WifiGeneralAction::Disconnect));
    Display::get_instance().trigger_ui_action("ScrollRight");
}

void ScreenWifi::apply_mode()
{
    if (info_mode_) {
        if (kb_container_ != nullptr) lv_obj_add_flag(kb_container_, LV_OBJ_FLAG_HIDDEN);
        if (field_box_ != nullptr) lv_obj_add_flag(field_box_, LV_OBJ_FLAG_HIDDEN);
        if (info_container_ != nullptr) lv_obj_remove_flag(info_container_, LV_OBJ_FLAG_HIDDEN);
        set_status("", C_DIM);
        if (connect_label_ != nullptr) lv_label_set_text(connect_label_, "断开");
        if (connect_arc_ != nullptr) lv_obj_set_style_bg_color(connect_arc_, lv_color_hex(0xEF4444), 0);
    } else {
        if (kb_container_ != nullptr) lv_obj_remove_flag(kb_container_, LV_OBJ_FLAG_HIDDEN);
        if (field_box_ != nullptr) lv_obj_remove_flag(field_box_, LV_OBJ_FLAG_HIDDEN);
        if (info_container_ != nullptr) lv_obj_add_flag(info_container_, LV_OBJ_FLAG_HIDDEN);
        if (connect_label_ != nullptr) lv_label_set_text(connect_label_, "连接");
        if (connect_arc_ != nullptr) lv_obj_set_style_bg_color(connect_arc_, lv_color_hex(C_BLUE), 0);
    }
}

void ScreenWifi::dump_screenshot()
{
    dump_screen_jpeg("SHOTW");
}
