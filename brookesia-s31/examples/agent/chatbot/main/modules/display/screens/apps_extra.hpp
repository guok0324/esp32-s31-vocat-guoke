/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "brookesia/service_manager/event/registry.hpp"
#include "common.hpp"
#include "modules/display/ui/round_keyboard.hpp"
#include "modules/display/ui/ui_widgets.hpp"

namespace media { struct TrackItem; }

class ScreenMusic : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenMusic();
    ~ScreenMusic();

    bool owns_drag_at(const lv_point_t &point) const;

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;
    bool is_subview_open() const { return view_ != View::Player || vol_popup_open_ || bind_prompt_overlay_ != nullptr; }
    void handle_back();
    void handle_swipe_left();
    void show_player(bool bluetooth);
    void show_voice_search(const std::string &query, const media::TrackItem *track, const std::string &error);

private:
    enum class Mode : uint8_t {
        Watch = 0,     /* Unified Online + Local watch playback */
        Bluetooth = 1, /* Shown only when Bluetooth A2DP is connected */
    };

    enum class View : uint8_t {
        Player = 0,
        HandwritingSearch = 1,
        SearchResult = 2,
        KeyboardFallback = 3,
        LocalList = 4,
        Extension = 5,
    };

    enum class ExtTab : uint8_t {
        Volume = 0,
        Search = 1,
        Playlist = 2,
    };

    struct Track {
        std::string track_id;
        std::string title;
        std::string artist;
        std::string url;
        std::string source;
    };

    struct OnlineResult {
        bool valid = false;
        std::string track_id;
        std::string name;
        std::string artist;
        std::string album;
        std::string url;
        int64_t fetched_us = 0;
    };

    using Stroke = std::vector<std::pair<int16_t, int16_t>>;

    void build_ui();
    void build_player_view();
    void build_ext_view();
    void build_vol_overlay();
    void build_handwriting_view();
    void build_result_view();
    void build_keyboard_view();
    void build_local_list_view();
    void destroy_ui();
    void apply_theme_styles();

    void set_mode(Mode m, bool user_initiated = true);
    void set_view(View v);
    void set_ext_tab(ExtTab tab);
    void set_vol_popup(bool open);
    void scan_tracks();
    void rebuild_local_list();
    void update_playlist_active_rows();
    void refresh_bt_state();

    /* Handwriting canvas helpers */
    void ensure_hw_canvas();
    void clear_hw_pad();
    void draw_hw_line(int x0, int y0, int x1, int y1);
    void schedule_hw_recognize();
    void run_hw_recognize();
    void apply_hw_candidates(const std::vector<std::string> &cands);
    void append_query_text(const std::string &utf8);
    void pop_query_utf8();

    /* Inline voice search & Pinyin keyboard helpers */
    enum class VoiceUiState : uint8_t { Idle = 0, Listening = 1, Recognizing = 2, Notice = 3 };
    void start_voice_search_hold();
    void release_voice_search_hold();
    void reset_voice_ui(bool cancel_agent);
    void set_voice_ui_state(VoiceUiState st, const char *status_text = nullptr);
    void tick_voice_anim();
    void update_kb_display();
    void clear_pinyin_buffer();
    void schedule_pinyin_query();
    void run_pinyin_query();
    void apply_pinyin_candidates(const std::vector<std::string> &cands, const std::string &raw_pinyin);
    void commit_kb_search();

    void play_current_local();
    void play_online_result(bool skip_bind_prompt = false);
    enum class BindPromptAction : uint8_t { Play = 0, Download = 1 };
    void show_bind_prompt_overlay(BindPromptAction action = BindPromptAction::Play);
    void close_bind_prompt_overlay();
    void start_online_search(const std::string &keyword);
    void toggle_online_download(bool skip_bind_prompt = false);

    void toggle_play_pause();
    void stop_playback();
    void step_track(int delta);
    void set_volume_direct(int val, bool finished);
    void sync_emote_music_banner();
    void refresh_playback_status(bool state_changed = false);
    void update_playback_progress();
    void update_ui();
    void update_search_ui();
    void update_result_ui();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;

    /* Sub-views */
    lv_obj_t *player_view_ = nullptr;
    lv_obj_t *ext_view_ = nullptr;
    lv_obj_t *hw_view_ = nullptr;
    lv_obj_t *res_view_ = nullptr;
    lv_obj_t *kb_view_ = nullptr;
    lv_obj_t *local_view_ = nullptr;
    lv_obj_t *vol_overlay_ = nullptr;
    lv_obj_t *bind_prompt_overlay_ = nullptr;
    BindPromptAction bind_prompt_action_ = BindPromptAction::Play;

    watch_ui::KineticEq eq_{};
    lv_obj_t *prev_btn_ = nullptr;
    lv_obj_t *next_btn_ = nullptr;
    lv_obj_t *player_dot0_ = nullptr;
    lv_obj_t *player_dot1_ = nullptr;

    /* Left-swipe Extension view widgets (Volume | Search | Playlist) */
    ExtTab ext_tab_ = ExtTab::Playlist;
    lv_obj_t *ext_seg_ = nullptr;
    lv_obj_t *ext_tab_btns_[3]{};
    lv_obj_t *ext_panes_[3]{};
    lv_obj_t *ext_vol_pct_ = nullptr;
    lv_obj_t *ext_vol_slider_ = nullptr;
    lv_obj_t *ext_vol_minus_ = nullptr;
    lv_obj_t *ext_vol_plus_ = nullptr;
    lv_obj_t *ext_search_res_btn_ = nullptr;
    lv_obj_t *ext_search_res_lbl_ = nullptr;
    lv_obj_t *ext_hw_btn_ = nullptr;
    lv_obj_t *ext_py_btn_ = nullptr;
    lv_obj_t *voice_ring_ = nullptr;
    lv_obj_t *ext_voice_btn_ = nullptr;
    lv_obj_t *voice_bars_[5]{};
    lv_obj_t *voice_inline_lbl_ = nullptr;
    lv_timer_t *voice_anim_timer_ = nullptr;
    lv_timer_t *voice_reset_timer_ = nullptr;
    VoiceUiState voice_state_ = VoiceUiState::Idle;
    uint8_t voice_anim_tick_ = 0;
    bool voice_holding_ = false;
    lv_obj_t *ext_dot0_ = nullptr;
    lv_obj_t *ext_dot1_ = nullptr;
    uint32_t theme_listener_ = 0;

    /* Player view widgets (minimalist Apple/Huawei Watch unified layout) */
    lv_obj_t *hdr_title_ = nullptr;
    lv_obj_t *seg_wrap_ = nullptr;
    lv_obj_t *tab_watch_ = nullptr;
    lv_obj_t *tab_bt_ = nullptr;
    lv_obj_t *title_label_ = nullptr;
    lv_obj_t *artist_label_ = nullptr;
    lv_obj_t *progress_bar_ = nullptr;
    lv_obj_t *elapsed_label_ = nullptr;
    lv_obj_t *duration_label_ = nullptr;
    lv_obj_t *play_btn_ = nullptr;
    lv_obj_t *play_btn_label_ = nullptr;
    lv_obj_t *vol_btn_label_ = nullptr;
    lv_obj_t *act1_btn_ = nullptr;
    lv_obj_t *act1_label_ = nullptr;
    lv_obj_t *act2_btn_ = nullptr;
    lv_obj_t *act2_label_ = nullptr;

    /* Volume popup overlay widgets */
    lv_obj_t *vol_slider_ = nullptr;
    lv_obj_t *vol_popup_label_ = nullptr;
    bool vol_popup_open_ = false;
    int64_t last_volume_update_us_ = 0;

    /* Handwriting search view widgets */
    lv_obj_t *hw_query_label_ = nullptr;
    lv_obj_t *hw_cand_btns_[5]{};
    lv_obj_t *hw_cand_labels_[5]{};
    lv_obj_t *hw_hint_label_ = nullptr;
    lv_obj_t *hw_pad_img_ = nullptr;
    uint16_t *hw_buf_ = nullptr;
    lv_image_dsc_t hw_dsc_{};
    lv_timer_t *hw_recog_timer_ = nullptr;
    std::vector<Stroke> hw_strokes_;
    int16_t hw_last_x_ = -1;
    int16_t hw_last_y_ = -1;
    bool hw_pen_down_ = false;
    bool hw_auto_commit_pending_ = false;
    std::string hw_candidates_[5];
    std::atomic<bool> hw_recognizing_{false};
    uint32_t hw_revision_ = 0; // LVGL thread only

    /* Search result view widgets */
    lv_obj_t *res_title_label_ = nullptr;
    lv_obj_t *res_artist_label_ = nullptr;
    lv_obj_t *res_status_label_ = nullptr;
    lv_obj_t *res_play_btn_ = nullptr;
    lv_obj_t *res_dl_btn_ = nullptr;
    lv_obj_t *res_dl_label_ = nullptr;

    /* Keyboard + Pinyin search view widgets */
    lv_obj_t *kb_query_lbl_ = nullptr;
    lv_obj_t *kb_hint_lbl_ = nullptr;
    lv_obj_t *kb_cand_btns_[5]{};
    lv_obj_t *kb_cand_lbls_[5]{};
    std::string kb_candidates_[5];
    std::string kb_pinyin_;
    lv_timer_t *kb_pinyin_timer_ = nullptr;
    std::shared_ptr<std::atomic<uint32_t>> kb_pinyin_gen_ = std::make_shared<std::atomic<uint32_t>>(0);
    watch_ui::RoundKeyboard kb_widget_{};

    /* Local playlist view widgets */
    lv_obj_t *local_list_ = nullptr;
    lv_obj_t *local_count_label_ = nullptr;

    lv_timer_t *anim_timer_ = nullptr;

    Mode mode_ = Mode::Watch;
    View view_ = View::Player;
    View search_return_view_ = View::Extension;
    View kb_return_view_ = View::Extension;
    View resume_view_after_bind_ = View::Player;
    bool playing_is_online_ = false;
    bool playback_uses_network_ = false;
    bool buffering_ = false;
    int buffer_percent_ = 0;

    std::vector<Track> tracks_;
    int current_idx_ = 0;
    int play_state_ = 0; /* 0: Idle, 1: Playing, 2: Paused */
    bool playlist_dirty_ = true;
    bool tracks_scanned_ = false;
    int playlist_active_idx_ = -1;
    int playlist_active_state_ = -1;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    int volume_ = 60;
    uint32_t elapsed_ms_ = 0;
    int64_t bt_position_time_us_ = 0;
    int64_t bt_position_query_us_ = 0;
    int64_t bt_elapsed_tick_us_ = 0;
    void sync_bt_position(uint32_t position_ms, int64_t time_us, bool reset);
    uint32_t local_elapsed_ms_ = 0;
    uint32_t local_duration_ms_ = 0;
    bool progress_dragging_ = false;
    int64_t seek_guard_until_us_ = 0;
    int64_t toggle_guard_until_us_ = 0;
    int64_t toggle_deadline_us_ = 0;
    std::atomic<uint32_t> toggle_pending_ack_{0};
    std::atomic<bool> playback_refresh_requested_{false};
    int64_t playback_poll_deadline_us_ = 0;
    uint32_t playback_poll_id_ = 0;
    uint32_t playback_poll_generation_ = 0;
    std::string playback_url_;
    std::string requested_online_url_;
    uint32_t bt_duration_ms_ = 0;

    bool bt_connected_ = false;
    bool bt_playing_ = false;
    std::string bt_peer_;
    std::string bt_title_;
    std::string bt_artist_;
    std::string bt_album_;

    /* Online music state */
    std::string search_query_;
    std::string last_search_keyword_;
    std::string search_status_;
    OnlineResult search_result_{};
    OnlineResult online_playing_{};
    std::atomic<bool> searching_{false};
    std::atomic<uint32_t> search_request_id_{0};
    std::atomic<uint32_t> search_post_failed_{0};
    std::atomic<int> active_search_tasks_{0};
    std::shared_ptr<std::atomic<uint32_t>> track_scan_request_ = std::make_shared<std::atomic<uint32_t>>(0);
    bool last_dl_done_seen_ = false;

    std::atomic<bool> is_active_{false};

    esp_brookesia::service::EventRegistry::SignalConnection play_state_conn_;
    esp_brookesia::service::EventRegistry::SignalConnection vol_conn_;
    esp_brookesia::service::EventRegistry::SignalConnection bt_state_conn_;
};

class ScreenTimer : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenTimer();
    ~ScreenTimer();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    struct TimerSnapshot {
        bool is_countdown = false;
        bool is_pomodoro = false;
        bool is_break = false;
        uint8_t round = 1;
        bool running = false;
        bool finished = false;
        uint64_t remaining_ms = 0;
        uint64_t target_ms = 0;
    };
    TimerSnapshot snapshot() const;
    void control(const std::string &action, uint32_t seconds);

private:
    enum class Mode : uint8_t {
        Stopwatch = 0,
        Countdown = 1,
        Pomodoro = 2,
    };

    void build_ui();
    void destroy_ui();
    void tick();
    void toggle_running();
    void schedule_alarm();
    void cancel_alarm();
    void start_emote_sync_timer();
    void stop_emote_sync_timer();
    void update_ui(bool update_controls = true);
    void set_mode(Mode mode);
    void cycle_preset();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    watch_ui::OrbitalRing orbital_ring_{};
    lv_obj_t *arc_ = nullptr;
    lv_obj_t *tab_sw_ = nullptr;
    lv_obj_t *tab_cd_ = nullptr;
    lv_obj_t *tab_pomo_ = nullptr;
    lv_obj_t *time_label_ = nullptr;
    lv_obj_t *sub_label_ = nullptr;
    lv_obj_t *preset_btn_ = nullptr;
    lv_obj_t *preset_label_ = nullptr;
    lv_obj_t *start_btn_ = nullptr;
    lv_obj_t *start_label_ = nullptr;
    lv_obj_t *reset_btn_ = nullptr;
    lv_timer_t *timer_ = nullptr;
    esp_timer_handle_t emote_sync_timer_ = nullptr;

    Mode mode_ = Mode::Stopwatch;
    bool is_running_ = false;
    bool finished_ = false;
    bool pomo_is_break_ = false;
    uint8_t pomo_round_ = 1;
    int preset_idx_ = 1; /* 1: 3 min */
    int pomo_preset_idx_ = 0; /* 0: 25/5 min */
    uint64_t elapsed_ms_ = 0;
    uint64_t target_ms_ = 180000;
    int64_t last_tick_us_ = 0;
    uint64_t alarm_task_id_ = 0;
    std::shared_ptr<uint32_t> alarm_generation_ = std::make_shared<uint32_t>(0);
    std::atomic<bool> is_active_{false};
};

class ScreenGame : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenGame();
    ~ScreenGame();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    /* dir: 0=Left, 1=Right, 2=Up, 3=Down */
    void move_dir(int dir);

private:
    void build_ui();
    void destroy_ui();
    void reset_game();
    void spawn_tile();
    bool slide_board(int dir);
    bool can_move() const;
    void render_board();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *score_label_ = nullptr;
    lv_obj_t *status_label_ = nullptr;
    lv_obj_t *cells_[4][4]{};
    lv_obj_t *cell_labels_[4][4]{};

    int board_[4][4]{};
    int rendered_board_[4][4]{};
    int score_ = 0;
    int rendered_score_ = -1;
    bool game_over_ = false;
    int rendered_game_over_ = -1;
    std::atomic<bool> is_active_{false};
};

class ScreenAbout : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenAbout();
    ~ScreenAbout();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

private:
    void build_ui();
    void destroy_ui();
    void apply_theme_styles();
    void refresh_telemetry();

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *scroll_ = nullptr;
    lv_obj_t *title_label_ = nullptr;
    lv_obj_t *hero_card_ = nullptr;
    lv_obj_t *hero_title_ = nullptr;
    lv_obj_t *hero_sub_ = nullptr;
    lv_obj_t *mem_card_ = nullptr;
    lv_obj_t *psram_arc_ = nullptr;
    lv_obj_t *sram_arc_ = nullptr;
    lv_obj_t *psram_lbl_ = nullptr;
    lv_obj_t *sram_lbl_ = nullptr;
    lv_obj_t *uptime_lbl_ = nullptr;
    lv_obj_t *pwr_card_ = nullptr;
    lv_obj_t *batt_lbl_ = nullptr;
    lv_obj_t *sd_lbl_ = nullptr;
    lv_obj_t *net_card_ = nullptr;
    lv_obj_t *dev_id_lbl_ = nullptr;
    lv_obj_t *lan_lbl_ = nullptr;
    lv_obj_t *phy_lbl_ = nullptr;
    lv_timer_t *timer_ = nullptr;
    uint32_t theme_listener_ = 0;
    std::atomic<bool> is_active_{false};
};
