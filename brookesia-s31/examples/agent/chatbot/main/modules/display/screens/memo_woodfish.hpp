/*
 * Watch Voice Memo (语音便签) and Electronic Wooden Fish (电子木鱼) screens.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "common.hpp"

class ScreenMemo : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenMemo();
    ~ScreenMemo();

    bool owns_drag_at(const lv_point_t &point) const;

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;
    lv_obj_t *root_obj() const { return root_; }

private:
    enum class VoiceUiState { Idle, Listening, Recognizing, Notice };

    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void rebuild_list();
    void set_voice_ui_state(VoiceUiState st, const char *status_text = nullptr, uint32_t custom_col = 0);
    void tick_voice_anim();
    void start_voice_memo_hold();
    void release_voice_memo_hold();
    void reset_voice_ui(bool cancel_agent);
    void schedule_voice_reset(uint32_t delay_ms);
    void clear_voice_timers();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *top_pill_ = nullptr;
    lv_obj_t *top_lbl_ = nullptr;
    lv_obj_t *list_ = nullptr;
    lv_obj_t *empty_lbl_ = nullptr;
    lv_obj_t *voice_status_lbl_ = nullptr;
    lv_obj_t *voice_ring_ = nullptr;
    lv_obj_t *voice_btn_ = nullptr;
    lv_obj_t *voice_mic_wrap_ = nullptr;
    lv_obj_t *voice_mic_head_ = nullptr;
    lv_obj_t *voice_mic_arc_ = nullptr;
    lv_obj_t *voice_mic_stem_ = nullptr;
    lv_obj_t *voice_mic_base_ = nullptr;
    lv_obj_t *voice_bars_[5]{};
    lv_timer_t *voice_anim_timer_ = nullptr;
    lv_timer_t *voice_reset_timer_ = nullptr;

    uint32_t rendered_rev_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    uint32_t theme_listener_ = 0;
    VoiceUiState voice_state_ = VoiceUiState::Idle;
    uint8_t voice_anim_tick_ = 0;
    bool voice_holding_ = false;
    std::atomic<bool> is_active_{false};
};

class ScreenWoodfish : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenWoodfish();
    ~ScreenWoodfish();

    bool is_subview_open() const { return clear_modal_ != nullptr; }
    void handle_back();
    void voice_strike() { strike(); persist_count_if_dirty(); }

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;
    lv_obj_t *root_obj() const { return root_; }

private:
    static constexpr int kFloatSlots = 4;

    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void strike();
    void spawn_float_text();
    void update_count_label();
    void update_sound_btn();
    void open_clear_modal();
    void close_clear_modal();
    void persist_count_if_dirty();
    void play_knock_sound();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *count_pill_ = nullptr;
    lv_obj_t *count_lbl_ = nullptr;
    lv_obj_t *fish_hit_ = nullptr;
    lv_obj_t *fish_body_ = nullptr;
    lv_obj_t *mallet_wrap_ = nullptr;
    lv_obj_t *float_lbls_[kFloatSlots]{};
    lv_obj_t *sound_btn_ = nullptr;
    lv_obj_t *sound_lbl_ = nullptr;
    lv_obj_t *reset_btn_ = nullptr;
    lv_obj_t *reset_lbl_ = nullptr;
    lv_obj_t *clear_modal_ = nullptr;

    uint32_t count_ = 0;
    uint32_t unsaved_taps_ = 0;
    bool muted_ = false;
    int float_cursor_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    uint32_t theme_listener_ = 0;
    std::atomic<bool> is_active_{false};
};
