/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include "lvgl.h"

namespace watch_ui {

/* Reusable big-key circular keyboard (360x360 safe chord, R_safe <= 172):
 * Modes: 123 (large phone keypad), abc (2-page QWERTY), ABC (2-page), #+= (2-page symbols).
 * Fits cleanly at y = 116..312 (height 196 px), leaving y = 0..115 for header/input/candidates. */
class RoundKeyboard {
public:
    enum class Mode : uint8_t {
        Digits = 0,
        Lower = 1,
        Upper = 2,
        Symbols = 3,
    };

    struct Callbacks {
        std::function<void(char)> on_char{};
        std::function<void()> on_backspace{};
        std::function<void()> on_confirm{};
        std::function<void(Mode)> on_mode_changed{};
    };

    void create(lv_obj_t *parent, int y_top, const char *confirm_text, Callbacks cbs);
    void destroy();
    void set_mode(Mode mode, bool reset_page = true);
    void set_confirm_text(const char *text);
    void set_visible(bool visible);
    void restyle();

    Mode mode() const { return mode_; }
    lv_obj_t *container() const { return container_; }

private:
    void rebuild_keys();
    void update_mode_pills();
    void show_preview(lv_obj_t *btn, const char *text);
    void hide_preview();

    lv_obj_t *parent_ = nullptr;
    lv_obj_t *container_ = nullptr;
    lv_obj_t *mode_btns_[4]{};
    lv_obj_t *mode_lbls_[4]{};
    lv_obj_t *grid_wrap_ = nullptr;
    lv_obj_t *action_wrap_ = nullptr;
    lv_obj_t *confirm_btn_ = nullptr;
    lv_obj_t *confirm_lbl_ = nullptr;
    lv_obj_t *preview_pill_ = nullptr;
    lv_obj_t *preview_lbl_ = nullptr;

    Mode mode_ = Mode::Lower;
    uint8_t page_ = 0;
    int y_top_ = 116;
    std::string confirm_text_ = "确认";
    Callbacks cbs_{};
};

} // namespace watch_ui
