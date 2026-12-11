/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <array>
#include <string>

#include "lvgl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "common.hpp"

class ScreenCamera : public esp_brookesia::lib_utils::StateBase {
public:
    void show_captured_photo(const uint16_t *pixels);
    ScreenCamera();
    ~ScreenCamera();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    void dump_screenshot();

    /* Show a short hint in the top status capsule (nullptr/"" hides it). */
    void show_status(const char *text, uint32_t auto_hide_ms = 0);

private:
    void build_ui();
    void destroy_ui();
    void release_preview();
    static void on_frame_timer(lv_timer_t *timer);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *image_ = nullptr;
    lv_obj_t *title_ = nullptr;
    lv_obj_t *status_ = nullptr;
    std::array<lv_obj_t *, 3> capture_controls_{};
};
