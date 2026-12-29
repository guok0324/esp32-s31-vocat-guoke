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
    bool owns_zoom_gesture() const;
    void trigger_voice_countdown(bool is_video);
    void on_capture_or_record_finished(uint32_t voice_rearm_delay_ms = 0);
    void trigger_photo_capture();
    void trigger_video_toggle();
    void set_rec_dot_active(bool active);
    void update_voice_btn_ui();

private:
    enum class DragAxis : uint8_t { None, Vertical, Horizontal };

    void build_ui();
    void destroy_ui();
    void release_preview();
    void show_zoom_pill(float z, uint32_t auto_hide_ms);
    void hide_zoom_pill();
    void reset_zoom_state();
    void set_voice_shutter_enabled(bool enable, bool user_initiated);
    void stop_voice_wave_anim();
    void cancel_voice_countdown(bool restore_voice);
    static void release_preview_lease(uint32_t generation, int delay_ms = 0);
    static void on_frame_timer(lv_timer_t *timer);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *image_ = nullptr;
    lv_obj_t *title_ = nullptr;
    lv_obj_t *status_pill_ = nullptr;
    lv_obj_t *rec_dot_ = nullptr;
    lv_obj_t *status_ = nullptr;
    lv_timer_t *rec_dot_timer_ = nullptr;
    bool rec_dot_lit_ = true;
    lv_obj_t *voice_btn_ = nullptr;
    lv_obj_t *voice_mic_wrap_ = nullptr;
    lv_obj_t *voice_mic_head_ = nullptr;
    lv_obj_t *voice_mic_arc_ = nullptr;
    lv_obj_t *voice_mic_stem_ = nullptr;
    lv_obj_t *voice_mic_base_ = nullptr;
    lv_obj_t *voice_bars_[3] = {};
    lv_timer_t *voice_anim_timer_ = nullptr;
    uint8_t voice_anim_phase_ = 0;
    lv_obj_t *countdown_shadow_ = nullptr;
    lv_obj_t *countdown_lbl_ = nullptr;
    lv_timer_t *led_settle_timer_ = nullptr;
    lv_obj_t *zoom_pill_ = nullptr;
    lv_timer_t *zoom_hide_timer_ = nullptr;
    lv_timer_t *countdown_timer_ = nullptr;
    lv_timer_t *voice_rearm_timer_ = nullptr;
    float zoom_ = 1.0f;
    float drag_start_zoom_ = 1.0f;
    int64_t press_us_ = 0;
    int64_t zoom_gesture_guard_until_us_ = 0;
    lv_point_t press_pt_{0, 0};
    DragAxis drag_axis_ = DragAxis::None;
    bool zoom_dragging_ = false;
    bool voice_listening_ = false;
    bool voice_restore_after_action_ = false;
    bool countdown_active_ = false;
    bool countdown_is_video_ = false;
    int countdown_remaining_ = 0;
    std::array<lv_obj_t *, 3> capture_controls_{};
};
