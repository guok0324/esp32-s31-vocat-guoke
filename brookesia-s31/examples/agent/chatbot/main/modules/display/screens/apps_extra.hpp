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
    lv_obj_t *root_obj() const { return root_; }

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
    uint32_t tracks_sd_generation_ = 0;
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

class ScreenStopwatch : public esp_brookesia::lib_utils::StateBase {
public:
    struct Snapshot {
        bool running = false;
        uint64_t elapsed_ms = 0;
        uint32_t lap_count = 0;
    };

    ScreenStopwatch();
    ~ScreenStopwatch();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;
    bool control(const std::string &action);
    Snapshot snapshot() const;
    lv_obj_t *root_obj() const { return root_; }

private:
    struct LapEntry {
        uint32_t idx = 0;
        uint64_t split_ms = 0;
        uint64_t total_ms = 0;
    };

    void build_ui();
    void destroy_ui();
    void tick();
    void toggle_running();
    void lap_or_reset();
    void rebuild_laps();
    void update_ui(bool update_controls = true);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    watch_ui::OrbitalRing orbital_ring_{};
    lv_obj_t *min_label_ = nullptr;
    lv_obj_t *sec_label_ = nullptr;
    lv_obj_t *cs_label_ = nullptr;
    lv_obj_t *sub_label_ = nullptr;
    lv_obj_t *lap_list_ = nullptr;
    lv_obj_t *start_btn_ = nullptr;
    lv_obj_t *start_label_ = nullptr;
    lv_obj_t *aux_btn_ = nullptr;
    lv_obj_t *aux_label_ = nullptr;
    lv_timer_t *timer_ = nullptr;
    uint32_t theme_listener_ = 0;

    bool is_running_ = false;
    uint64_t elapsed_ms_ = 0;
    uint64_t last_lap_ms_ = 0;
    uint32_t lap_count_ = 0;
    std::vector<LapEntry> laps_;
    int64_t last_tick_us_ = 0;
    std::atomic<bool> is_active_{false};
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
    // Background readers must not wait on the LVGL render lock.
    static TimerSnapshot snapshot();
    void control(const std::string &action, uint32_t seconds);
    bool is_subview_open() const { return picker_open_; }
    void handle_back();
    lv_obj_t *root_obj() const { return root_; }

private:
    void publish_snapshot() const;
    enum class Mode : uint8_t {
        Countdown = 0,
        Pomodoro = 1,
    };

    void build_ui();
    void destroy_ui();
    void tick();
    void toggle_running();
    void skip_pomo_phase();
    void schedule_alarm();
    void cancel_alarm();
    void start_emote_sync_timer();
    void stop_emote_sync_timer();
    void rebuild_presets();
    void open_picker(bool open);
    void apply_picker();
    void update_ui(bool update_controls = true);
    void set_mode(Mode mode);
    void select_countdown_sec(uint32_t sec, int preset_idx);
    void select_pomodoro_cfg(uint32_t focus_sec, uint32_t break_sec, uint8_t rounds, int preset_idx);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *main_view_ = nullptr;
    watch_ui::OrbitalRing orbital_ring_{};
    lv_obj_t *tab_cd_ = nullptr;
    lv_obj_t *tab_pomo_ = nullptr;
    lv_obj_t *mm_ss_row_ = nullptr;
    lv_obj_t *min_label_ = nullptr;
    lv_obj_t *colon_dot1_ = nullptr;
    lv_obj_t *colon_dot2_ = nullptr;
    lv_obj_t *sec_label_ = nullptr;
    lv_obj_t *hms_label_ = nullptr;
    lv_obj_t *sub_label_ = nullptr;
    lv_obj_t *pomo_dots_row_ = nullptr;
    lv_obj_t *pomo_dots_[8]{};
    lv_obj_t *preset_strip_ = nullptr;
    lv_obj_t *skip_btn_ = nullptr;
    lv_obj_t *start_btn_ = nullptr;
    lv_obj_t *start_label_ = nullptr;
    lv_obj_t *reset_btn_ = nullptr;

    /* Compact Custom Picker Sub-View (3-column lv_roller) */
    lv_obj_t *picker_view_ = nullptr;
    lv_obj_t *picker_title_ = nullptr;
    lv_obj_t *picker_col_lbls_[3]{};
    lv_obj_t *picker_rollers_[3]{};
    lv_obj_t *picker_ok_btn_ = nullptr;
    lv_obj_t *picker_ok_lbl_ = nullptr;

    lv_timer_t *timer_ = nullptr;
    esp_timer_handle_t emote_sync_timer_ = nullptr;
    uint32_t theme_listener_ = 0;

    Mode mode_ = Mode::Countdown;
    bool picker_open_ = false;
    bool is_running_ = false;
    bool finished_ = false;
    bool pomo_is_break_ = false;
    uint8_t pomo_round_ = 1;
    uint8_t pomo_total_rounds_ = 4;
    uint32_t pomo_focus_sec_ = 25 * 60;
    uint32_t pomo_break_sec_ = 5 * 60;
    int preset_idx_ = 2;      /* 2: 3 min */
    int pomo_preset_idx_ = 0; /* 0: 25/5 min, -1: custom */
    uint64_t elapsed_ms_ = 0;
    uint64_t target_ms_ = 180000;
    int64_t last_tick_us_ = 0;
    uint64_t alarm_task_id_ = 0;
    std::shared_ptr<uint32_t> alarm_generation_ = std::make_shared<uint32_t>(0);
    std::atomic<bool> is_active_{false};
};

class ScreenGame : public esp_brookesia::lib_utils::StateBase {
public:
    enum class GameEntry : uint8_t {
        Hub = 0,
        G2048,
        Pin,
        Snake,
        Reflex,
        Schulte,
        Wheel,
        Dice,
        Coin,
        Records,
    };

    ScreenGame();
    ~ScreenGame();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    bool is_subview_open() const { return active_view_ != View::Hub; }
    bool wants_4way_swipe() const { return active_view_ == View::G2048 || active_view_ == View::Snake; }
    bool wants_h_swipe() const { return active_view_ == View::Hub || active_view_ == View::Wheel; }
    bool can_handle_h_swipe(int delta) const;
    bool can_handle_back_internally() const;
    bool handle_h_swipe(int delta);
    bool handle_back();

    /* dir: 0=Left, 1=Right, 2=Up, 3=Down */
    void move_dir(int dir);
    static const char *entry_name(GameEntry entry);
    void open_game_direct(GameEntry entry, bool auto_spin = false);
    void open_wheel_direct(bool auto_spin = false);
    void reload_wheel_config();
    lv_obj_t *root_obj() const { return root_; }

private:
    enum class View : uint8_t {
        Hub = 0,
        G2048 = 1,
        Pin = 2,
        Snake = 3,
        Reflex = 4,
        Schulte = 5,
        Wheel = 6,
        RecordMenu = 7,
        RecordDetail = 8,
    };

    void build_ui();
    void destroy_ui();
    void open_view(View v, lv_obj_t *reveal_anchor = nullptr);
    void request_exit_to_caller();
    void stop_active_timers();
    bool make_canvas(lv_obj_t *parent, int size, int y, lv_obj_t *&image, uint16_t *&pixels, int height = 0);
    void free_game_canvases();
    void free_hub_icon();

    /* Hub (Plan B Cover-Card Carousel) & Records */
    void build_hub_view();
    void render_hub_card(int anim_dir = 0);
    void refresh_hub_badges();
    void build_record_menu_view();
    void build_record_detail_view(uint8_t game_idx);
    void refresh_record_best(bool initial);

    /* 0. 2048 */
    void add_back_button();
    void save_2048();
    void build_2048_view();
    void reset_2048();
    void spawn_2048_tile();
    bool slide_2048(int dir);
    bool can_move_2048() const;
    void render_2048();

    /* 1. Orbit Pin (见缝插针) */
    void build_pin_view();
    void start_pin_level(int lv);
    void fire_pin();
    void tick_pin();
    void advance_pin(int64_t now);
    void render_pin();
    void open_pin_picker();
    void close_pin_picker();

    /* 2. Snake (贪吃蛇) */
    void build_snake_view();
    void reset_snake();
    bool place_snake_item(bool bonus);
    void tick_snake();
    void render_snake();

    /* 3. Reflex Ring (极速反应) */
    void build_reflex_view();
    void reset_reflex();
    void start_reflex_round();
    void tap_reflex_pad(int idx);
    void tick_reflex();

    /* 4. Schulte Grid (舒尔特方格) */
    void build_schulte_view();
    void reset_schulte();
    void tap_schulte_cell(int cell_idx);
    void tick_schulte();

    /* 5. Spin Wheel + 3D Dice + 3D Coin (幸运转盘) */
    void build_wheel_view();
    void load_wheel_items();
    void set_wheel_mode(int mode, int anim_dir = 0);
    void trigger_wheel_spin();
    void tick_wheel();
    void draw_wheel_canvas();
    void draw_dice_canvas(float t, bool rolling);
    void draw_coin_canvas(float t, bool flipping);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *hub_view_ = nullptr;
    lv_obj_t *hub_arc_ = nullptr;
    lv_obj_t *hub_card_ = nullptr;
    lv_obj_t *hub_stage_top_ = nullptr;
    lv_obj_t *hub_icon_img_ = nullptr;
    uint16_t *hub_icon_buf_ = nullptr;
    lv_image_dsc_t hub_icon_dsc_{};
    lv_obj_t *hub_name_lbl_ = nullptr;
    lv_obj_t *hub_best_lbl_ = nullptr;
    lv_obj_t *hub_rec_sub_ = nullptr;
    lv_obj_t *hub_peek_l_ = nullptr;
    lv_obj_t *hub_peek_r_ = nullptr;
    lv_obj_t *hub_dots_[6]{};
    int hub_idx_ = 0;

    lv_obj_t *sub_view_ = nullptr;
    lv_timer_t *game_timer_ = nullptr;
    lv_image_dsc_t canvas_dsc_{};
    uint32_t theme_listener_ = 0;

    View active_view_ = View::Hub;
    uint8_t record_detail_idx_ = 0;
    struct RecordLabels {
        lv_obj_t *score = nullptr;
        lv_obj_t *holder = nullptr;
    };
    RecordLabels record_labels_[6]{}; // Four games, then Schulte 3x3 and 4x4.
    uint32_t record_revision_ = 0;
    int32_t record_scroll_ = 0;
    bool direct_entry_ = false;

    /* 2048 state */
    lv_obj_t *g2048_score_lbl_ = nullptr;
    lv_obj_t *g2048_over_pill_ = nullptr;
    lv_obj_t *g2048_cells_[4][4]{};
    lv_obj_t *g2048_lbls_[4][4]{};
    int g2048_board_[4][4]{};
    bool g2048_merged_[4][4]{};
    int g2048_score_ = 0;
    bool g2048_over_ = false;
    bool g2048_recorded_ = false;

    /* Orbit Pin state */
    lv_obj_t *pin_result_ = nullptr;
    lv_obj_t *pin_lv_lbl_ = nullptr;
    lv_obj_t *pin_core_lbl_ = nullptr;
    lv_obj_t *pin_canvas_ = nullptr;
    lv_obj_t *pin_picker_modal_ = nullptr;
    uint16_t *pin_buf_ = nullptr;
    int pin_level_ = 1;
    int pin_remaining_ = 6;
    float pin_angle_ = 0.0f;
    float pin_speed_ = 0.045f;
    int64_t pin_update_us_ = 0;
    int pin_flight_us_ = 0;
    int pin_effect_us_ = 0;
    std::vector<float> pin_stuck_;
    int pin_state_ = 0; /* 0=playing, 1=passed, 2=crashed */
    int pin_flash_ = 0;
    bool pin_flying_ = false;
    float pin_fly_y_ = 0.0f;
    int pin_shake_ = 0;
    int pin_hit_ring_ = 0;

    /* Snake state */
    lv_obj_t *snake_pill_lbl_ = nullptr;
    lv_obj_t *snake_hint_lbl_ = nullptr;
    lv_obj_t *snake_canvas_ = nullptr;
    uint16_t *snake_buf_ = nullptr;
    static constexpr int kSnakeGrid = 14;
    std::vector<std::pair<int8_t, int8_t>> snake_body_;
    int8_t snake_dir_ = 1;      /* 0=L,1=R,2=U,3=D */
    int8_t snake_next_dir_ = 1;
    int8_t snake_queued_ = -1;
    int8_t snake_food_x_ = 9;
    int8_t snake_food_y_ = 7;
    int8_t snake_bonus_x_ = -1;
    int8_t snake_bonus_y_ = -1;
    int snake_bonus_ttl_ = 0;
    int8_t snake_fx_x_ = -1;
    int8_t snake_fx_y_ = -1;
    int snake_fx_ticks_ = 0;
    uint8_t snake_pulse_ = 0;
    lv_area_t piece_bounds_{}; // Shared by mutually exclusive snake and wheel canvases.
    int snake_score_ = 0;
    bool snake_started_ = false;
    bool snake_over_ = false;
    int64_t snake_last_step_us_ = 0;

    /* Reflex Ring state */
    lv_obj_t *rfx_pill_lbl_ = nullptr;
    lv_obj_t *rfx_arc_ = nullptr;
    lv_obj_t *rfx_center_lbl_ = nullptr;
    lv_obj_t *rfx_sub_lbl_ = nullptr;
    lv_obj_t *rfx_pads_[8]{};
    int rfx_lit_ = -1;
    int rfx_hits_ = 0;
    int rfx_total_rounds_ = 10;
    int rfx_best_single_ms_ = 0;
    int64_t rfx_sum_ms_ = 0;
    int64_t rfx_lit_us_ = 0;
    int64_t rfx_next_us_ = 0;
    int rfx_state_ = 0; /* 0=idle, 1=waiting, 2=lit, 3=done */

    /* Schulte Grid state */
    lv_obj_t *sch_pill_lbl_ = nullptr;
    lv_obj_t *sch_mode_lbl_ = nullptr;
    lv_obj_t *sch_grid_box_ = nullptr;
    lv_obj_t *sch_cells_[16]{};
    uint8_t sch_nums_[16]{};
    uint8_t sch_n_ = 3;
    uint8_t sch_next_ = 1;
    bool sch_running_ = false;
    bool sch_done_ = false;
    int64_t sch_start_us_ = 0;
    int sch_err_idx_ = -1;
    int sch_err_ticks_ = 0;

    /* Spin Wheel + 3D Dice + 3D Coin state */
    lv_obj_t *whl_title_lbl_ = nullptr;
    lv_obj_t *whl_stage_ = nullptr;
    void clear_wheel_piece(int x, int y, int rx, int ry, bool sparks);
    lv_obj_t *whl_canvas_ = nullptr;
    uint16_t *whl_buf_ = nullptr;
    lv_obj_t *whl_slice_lbls_[8]{};
    lv_obj_t *whl_center_btn_ = nullptr;
    lv_obj_t *whl_result_pill_ = nullptr;
    lv_obj_t *whl_result_lbl_ = nullptr;
    lv_obj_t *whl_dots_[4]{};
    std::string whl_custom_title_;
    std::vector<std::string> whl_items_;
    int whl_mode_ = 0; /* 0=Custom, 1=YesNo, 2=Dice, 3=Coin */
    float whl_angle_ = 0.0f;
    float whl_start_angle_ = 0.0f;
    float whl_travel_ = 0.0f;
    int64_t whl_start_us_ = 0;
    bool whl_reload_ = false;
    bool whl_spinning_ = false;
    int whl_alt_ticks_ = 0;
    int whl_alt_total_ = 28;
    int whl_dice_face_ = 6;
    int whl_coin_face_ = 0;
    int whl_alt_final_ = 0;
    int whl_sparkle_ = 0;

    std::atomic<bool> is_active_{false};
};

class ScreenAbout : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenAbout();
    ~ScreenAbout();

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;
    lv_obj_t *root_obj() const { return root_; }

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
