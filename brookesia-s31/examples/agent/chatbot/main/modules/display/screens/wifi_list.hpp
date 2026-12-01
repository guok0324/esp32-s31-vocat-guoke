/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "lvgl.h"
#include "brookesia/service_helper.hpp"
#include "brookesia/lib_utils/state_base.hpp"
#include "common.hpp"

class ScreenWifiList : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenWifiList();
    ~ScreenWifiList();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    void dump_screenshot();

    /* Called from the Wi-Fi service thread (marshalled to the UI task). */
    void apply_scan_result(const std::vector<esp_brookesia::service::helper::Wifi::ScanApInfo> &aps);

private:
    static constexpr size_t kMaxRows = 12;

    struct RowSlot {
        lv_obj_t *row = nullptr;
        lv_obj_t *name_label = nullptr;
        lv_obj_t *info_label = nullptr;
        std::string ssid;
        bool locked = false;
        int rssi = 0;
    };

    void build_ui();
    void destroy_ui();
    void request_scan(bool clear_existing);
    void start_scan_animation();
    void stop_scan_animation();
    void show_status(const char *text);
    void refresh_connected_ssid_async();
    void update_scan_row(RowSlot &slot);

    lv_timer_t *scan_anim_timer_ = nullptr;
    int scan_dots_ = 0;

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *status_label_ = nullptr;
    lv_obj_t *list_container_ = nullptr;
    std::array<RowSlot, kMaxRows> rows_{};
    std::string connected_ssid_;
    int64_t scan_deadline_us_ = 0;
    std::shared_ptr<std::atomic<uint32_t>> scan_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    esp_brookesia::service::EventRegistry::SignalConnection scan_conn_;
    bool has_cached_results_ = false;
};
