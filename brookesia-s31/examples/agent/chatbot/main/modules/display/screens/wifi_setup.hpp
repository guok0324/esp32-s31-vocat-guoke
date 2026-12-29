/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <string>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "brookesia/service_helper/network/wifi.hpp"
#include "common.hpp"
#include "modules/display/ui/round_keyboard.hpp"

class ScreenWifi : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenWifi();
    ~ScreenWifi();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    void dump_screenshot();

private:
    void build_ui();
    void destroy_ui();
    void apply_mode();
    void refresh_title();
    void refresh_ssid_row();
    void refresh_input();
    void refresh_info();
    void set_status(const char *text, uint32_t color_hex);
    void show_connection_dialog(const char *text, bool awaiting);
    void show_delete_confirm();
    void close_delete_confirm();
    void stop_timers();
    void append_char(char c);
    void backspace();
    void toggle_visible();
    void submit();
    void connect_with_password(const std::string &pw);
    void connect_saved_now();
    void disconnect();
    void delete_saved_network();
    void switch_to_password_mode(const char *status_hint = nullptr);
    void on_wifi_general_event(const std::string &general_event);

    esp_brookesia::service::EventRegistry::SignalConnection wifi_event_conn_;

    lv_timer_t *info_timer_ = nullptr;
    lv_timer_t *connect_timeout_timer_ = nullptr;
    lv_timer_t *auto_back_timer_ = nullptr;
    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *connection_dialog_ = nullptr;
    lv_obj_t *delete_modal_ = nullptr;
    lv_obj_t *back_label_ = nullptr;
    lv_obj_t *title_label_ = nullptr;
    lv_obj_t *ssid_label_ = nullptr;
    lv_obj_t *field_box_ = nullptr;
    lv_obj_t *field_label_ = nullptr;
    lv_obj_t *eye_btn_ = nullptr;
    lv_obj_t *eye_outline_ = nullptr;
    lv_obj_t *eye_pupil_ = nullptr;
    lv_obj_t *eye_slash_ = nullptr;
    lv_obj_t *info_container_ = nullptr;
    lv_obj_t *info_lines_ = nullptr;
    lv_obj_t *info_actions_ = nullptr;
    lv_obj_t *info_primary_btn_ = nullptr;
    lv_obj_t *info_primary_lbl_ = nullptr;
    lv_obj_t *info_pw_btn_ = nullptr;
    lv_obj_t *info_del_btn_ = nullptr;

    watch_ui::RoundKeyboard keyboard_{};

    bool active_ = false;
    bool info_mode_ = false;
    bool info_connected_ = false;
    bool info_saved_ = false;
    bool info_locked_ = true;
    int info_rssi_ = 0;
    bool password_visible_ = false;
    bool busy_ = false;
    bool waiting_disconnect_ = false;
    bool waiting_start_ = false;
    std::string ssid_;
    std::string password_;
};
