#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "lvgl.h"
#include "brookesia/lib_utils/state_base.hpp"
#include "modules/display/ui/ime_client.hpp"
#include "modules/display/ui/round_keyboard.hpp"
#include "modules/media/netease_cache.hpp"
#include "modules/media/netease_offline_state.hpp"
#include "common.hpp"

namespace media { struct DownloadStatus; struct TrackItem; }

class ScreenNetease : public esp_brookesia::lib_utils::StateBase {
public:
    ScreenNetease();
    ~ScreenNetease();

    bool is_subview_open() const;
    bool can_swipe_left() const;
    void handle_swipe_left();
    void handle_back();
    bool owns_drag_at(const lv_point_t &point) const;

    bool on_enter(const std::string &from_state, const std::string &action) override;
    bool on_exit(const std::string &to_state, const std::string &action) override;

    struct OnlineSong {
        int64_t id = 0;
        std::string title;
        std::string artist;
        std::string album;
        uint32_t duration_ms = 0;
        int fee = 0;
        bool liked = false;
    };

    static std::vector<OnlineSong> query_catalog(const std::string &query, std::string &error, int offset = 0,
                                                int64_t anchor = 0, int *page_offset = nullptr, int *total = nullptr);
    static std::vector<int64_t> order_local_favorites(const std::vector<int64_t> &ids, bool *verified = nullptr);
    void show_voice_search(std::string query, std::vector<OnlineSong> songs);
    void play_voice_online(OnlineSong song, std::vector<OnlineSong> queue, bool favorites,
                           std::string local_url = {}, int liked_offset = 0, int liked_total = 0);
    void play_voice_local(const media::TrackItem &item);
    void download_voice_song(const OnlineSong &song) { download_or_promote_song(song, false); }
    void resume_voice_player();
    void show_current_lyrics();
    bool like_current_from_mcp(std::string &title_out, bool &already_liked_out, std::string &error_out);
    lv_obj_t *root_obj() const { return root_; }

    struct LocalSong {
        std::string track_id;
        std::string title;
        std::string artist;
        std::string url;
    };

    struct PlaylistSummary {
        int64_t id = 0;
        std::string name;
        int track_count = 0;
        bool mine = false;
    };

    struct LyricLine {
        uint32_t time_ms = 0;
        std::string text;
    };

private:
    enum class View : uint8_t {
        Player = 0,
        Lyrics,
        Menu,
        SearchResults,
        HandwritingSearch,
        PinyinSearch,
        QrLogin,
    };
    enum class Tab : uint8_t { Playlist = 0, Search = 1, Offline = 2, Account = 3, Browse, Recent, Charts, Profile, Queue, Downloads, CacheQuality };
    enum class PlaylistSource : uint8_t { Liked = 0, Daily = 1, UserPlaylists = 2, PlaylistTracks = 3 };
    enum class PlayMode : uint8_t { ListLoop = 0, SingleLoop = 1, Shuffle = 2 };
    enum class ActiveList : uint8_t { Liked = 0, Playlist = 1, Daily = 2, Search = 3, Recent };

    void build_ui();
    void build_player_view();
    void build_lyrics_view();
    void build_menu_view();
    lv_obj_t *panel_for(View view) const;
    void build_search_results_view();
    void build_handwriting_view();
    void build_pinyin_view();
    void build_qr_view();
    void build_vol_overlay();
    void build_more_overlay();
    void build_toast_overlay();
    void show_toast(const char *msg, uint32_t duration_ms = 2200);
    void hide_toast();
    void destroy_ui();
    void apply_theme_styles();

    void set_view(View v, int slide_offset = 0);
    void set_tab(Tab tab);
    void set_vol_popup(bool open, bool animate = true);
    void set_more_popup(bool open, bool animate = false);
    lv_obj_t *make_panel_clip(uint32_t color);
    void animate_panel(lv_obj_t *clip, const lv_area_t &origin, uint32_t color, bool opening);
    void finish_panel_motion(bool commit);
    void show_song_actions(const OnlineSong &song);
    void close_song_actions();
    void rebuild_active_tab();
    bool rendered_tab_matches() const;
    void render_active_tab();
    static void on_render_tab(void *arg);
    void rebuild_search_results();
    void update_now_playing_pill();
    void update_downloads(const media::DownloadStatus &status);
    void update_player_ui();
    void update_player_lyric_only();
    void update_player_progress();
    bool can_seek_current_track() const;
    void update_heart_icon(bool liked);
    void refresh_current_favorite();
    void update_lyrics_ui(bool rebuild_labels);
    void sync_active_lyric_line();
    void set_elapsed_anchor(uint32_t elapsed_ms, bool running);
    uint32_t current_playback_elapsed_ms() const;
    uint32_t lyric_line_duration_ms(int idx) const;
    void update_lyric_tick_timer();
    void center_active_lyric();
    void update_visible_lyrics();

    void ensure_hw_canvas();
    void free_hw_canvas();
    void clear_hw_pad();
    void draw_hw_line(int x0, int y0, int x1, int y1);
    void schedule_hw_recognize();
    void run_hw_recognize();
    void apply_hw_candidates(const std::vector<std::string> &cands);

    void clear_pinyin_buffer();
    void schedule_pinyin_query();
    void run_pinyin_query();
    void apply_pinyin_candidates(const std::vector<std::string> &cands, const std::string &raw);
    void update_input_bars();
    void pop_query_utf8();

    void start_voice_search_hold();
    void release_voice_search_hold();
    void reset_voice_ui(bool cancel_agent);
    void set_voice_ui_state(int mode, const char *status = nullptr);

    void show_bind_prompt_overlay();
    void close_bind_prompt_overlay();
    void show_logout_modal(bool clear_cache = false);
    void close_logout_modal();
    void show_unlike_modal();
    void close_unlike_modal();

    media::netease_offline::CloudBindingState cloud_binding_state() const;
    bool is_network_available() const;
    bool is_song_cached(int64_t song_id) const;
    bool reconcile_cached_session_with_cloud();
    void purge_cached_session(bool delete_files);
    void load_local_caches();
    void refresh_cached_song_ids();
    void restore_player_selection();
    void sync_liked_queue();
    void refresh_cache_stats();
    void refresh_account_if_idle();
    void save_recent_plays();
    void save_playback_queue();
    void fetch_charts();
    void save_liked_cache_json(const std::string &etag, int total, const std::vector<OnlineSong> &songs);
    void add_recent_search(const std::string &q);
    void fetch_status_and_liked(bool force_liked = false);
    void load_liked_page(int offset, bool refresh, bool browse_next = false, int64_t play_after = 0);
    void load_queue_liked_window(int target_offset, int focus_global_idx = -1);
    void maybe_finish_pending_voice_resume();
    void fetch_daily_recommend(bool force = false);
    void fetch_user_playlists(bool force = false);
    enum class PlaylistFetch : uint8_t { Browse, Queue, Next, AutoNext, QueuePrevious, Previous };
    void load_playlist_tracks(int64_t pid, const std::string &name, int offset, bool refresh,
                              PlaylistFetch use = PlaylistFetch::Browse);
    void start_online_search(const std::string &query);
    bool scan_offline_songs();
    void scan_quality_upgrades();
    void start_quality_upgrade(int index);
    std::vector<media::netease_cache::QualityUpgrade> quality_upgrades_;
    size_t quality_page_ = 0;
    bool quality_loading_ = false;
    bool opened_upgrade_progress_ = false;
    bool is_song_downloaded(const std::string &title, const std::string &artist) const;
    bool is_song_liked(int64_t song_id) const;
    void set_song_liked_local(int64_t song_id, bool liked);
    void perform_like_toggle(bool next_like);
    void toggle_like_current();

    void fetch_song_lyric(int64_t song_id);
    void parse_and_set_lyrics(int64_t song_id, const std::string &json_body);

    void start_qr_login();
    void poll_qr_status();
    void stop_qr_timer();
    void destroy_qr_widget();
    void perform_logout();

    void play_online_from(ActiveList list_kind, int idx);
    void play_queued_song(size_t index);
    std::vector<int> playback_order(int size) const;
    void play_offline_index(int idx);
    void resolve_and_play(const OnlineSong &song, bool legacy_resolve = false, std::string local_url = {});
    void download_or_promote_song(const OnlineSong &song, bool toggle = true);
    void toggle_player_download();
    void toggle_play_pause();
    void step_track(int delta, bool natural_end = false);
    void set_volume_direct(int val, bool finished);
    void refresh_playback_status();
    bool handle_media_control(const std::string &action);

    static void on_ui_btn(lv_event_t *e);
    static void on_list_track_click(lv_event_t *e);
    static void on_liked_track_hold(lv_event_t *e);
    static void on_queue_track_click(lv_event_t *e);
    static void on_list_dl_click(lv_event_t *e);
    static void on_playlist_click(lv_event_t *e);
    static void on_search_track_click(lv_event_t *e);
    static void on_search_dl_click(lv_event_t *e);
    static void on_recent_click(lv_event_t *e);
    static void on_lyric_line_click(lv_event_t *e);

    lv_obj_t *init_screen_ = nullptr;
    lv_obj_t *root_ = nullptr;

    /* View::Player (Round-screen reference watch layout) */
    lv_obj_t *player_view_ = nullptr;
    // Music library, account, and the intermediate list on the current route.
    lv_obj_t *p_title_lbl_ = nullptr;
    lv_obj_t *p_artist_lbl_ = nullptr;
    lv_obj_t *p_badge_lbl_ = nullptr;
    lv_obj_t *play_btn_lbl_ = nullptr;
    lv_obj_t *playback_ring_ = nullptr;
    lv_obj_t *prev_btn_ = nullptr;
    lv_obj_t *next_btn_ = nullptr;
    lv_obj_t *progress_bar_ = nullptr;
    lv_obj_t *like_btn_ = nullptr;
    lv_obj_t *like_img_ = nullptr;
    lv_obj_t *vol_btn_ = nullptr;
    lv_obj_t *more_btn_ = nullptr;

    lv_color32_t *heart_buf_ = nullptr;
    lv_image_dsc_t heart_dsc_[2]{};
    bool heart_drawn_valid_ = false;
    bool heart_drawn_liked_ = false;

    /* View::Lyrics */
    lv_obj_t *lyrics_view_ = nullptr;
    lv_obj_t *lyrics_hdr_lbl_ = nullptr;
    lv_obj_t *lyric_play_lbl_ = nullptr;
    lv_obj_t *lyric_time_lbl_ = nullptr;
    lv_obj_t *lyrics_scroll_ = nullptr;
    lv_obj_t *lyrics_empty_lbl_ = nullptr;
    lv_obj_t *lyric_spacer_ = nullptr;
    lv_obj_t *lyric_rows_[7]{};
    lv_obj_t *lyric_labels_[7]{};
    int lyric_rendered_indices_[7]{};
    bool lyric_rendered_active_[7]{};
    int lyric_target_y_ = -1;
    int64_t lyric_song_id_ = 0;
    std::string lyric_local_url_;
    bool lyric_loading_ = false;
    bool lyric_request_failed_ = false;
    bool lyric_synced_ = false;
    bool lyric_instrumental_ = false;
    int active_lyric_idx_ = -1;
    int64_t lyrics_manual_scroll_until_us_ = 0;
    std::vector<LyricLine> lyrics_;

    /* View::Menu (4-tab hub) */
    lv_obj_t *menu_view_ = nullptr;
    lv_obj_t *list_container_ = nullptr;
    lv_obj_t *now_pill_ = nullptr;
    lv_obj_t *now_pill_dot_ = nullptr;
    lv_obj_t *now_pill_lbl_ = nullptr;
    lv_obj_t *voice_ring_ = nullptr;
    lv_obj_t *voice_btn_ = nullptr;
    lv_obj_t *voice_bars_[5]{};
    lv_obj_t *voice_status_lbl_ = nullptr;

    /* View::SearchResults */
    lv_obj_t *search_res_view_ = nullptr;
    lv_obj_t *search_res_hdr_lbl_ = nullptr;
    lv_obj_t *search_res_list_ = nullptr;

    /* View::HandwritingSearch */
    static constexpr int kHwW = 216;
    static constexpr int kHwH = 140;
    lv_obj_t *hw_view_ = nullptr;
    lv_obj_t *hw_query_lbl_ = nullptr;
    lv_obj_t *hw_hint_lbl_ = nullptr;
    lv_obj_t *hw_pad_img_ = nullptr;
    lv_obj_t *hw_cand_btns_[4]{};
    lv_obj_t *hw_cand_lbls_[4]{};
    std::string hw_candidates_[4];
    uint16_t *hw_buf_ = nullptr;
    lv_image_dsc_t hw_dsc_{};
    std::vector<ime::Stroke> hw_strokes_;
    bool hw_pen_down_ = false;
    bool hw_auto_commit_ = false;
    std::atomic<bool> hw_recognizing_{false};
    int16_t hw_last_x_ = 0;
    int16_t hw_last_y_ = 0;
    lv_timer_t *hw_recog_timer_ = nullptr;

    /* View::PinyinSearch */
    lv_obj_t *py_view_ = nullptr;
    lv_obj_t *py_query_lbl_ = nullptr;
    lv_obj_t *py_hint_lbl_ = nullptr;
    lv_obj_t *py_cand_btns_[5]{};
    lv_obj_t *py_cand_lbls_[5]{};
    std::string py_candidates_[5];
    watch_ui::RoundKeyboard py_kb_;
    std::string kb_pinyin_;
    lv_timer_t *kb_pinyin_timer_ = nullptr;
    std::shared_ptr<std::atomic<uint32_t>> kb_pinyin_gen_ = std::make_shared<std::atomic<uint32_t>>(0);

    /* View::QrLogin */
    lv_obj_t *qr_view_ = nullptr;
    lv_obj_t *qr_card_ = nullptr;
    lv_obj_t *qr_code_ = nullptr;
    lv_obj_t *qr_status_lbl_ = nullptr;
    lv_obj_t *qr_refresh_btn_ = nullptr;

    /* Overlays */
    lv_obj_t *vol_overlay_ = nullptr;
    lv_obj_t *vol_clip_ = nullptr;
    lv_obj_t *vol_popup_lbl_ = nullptr;
    lv_obj_t *vol_slider_ = nullptr;
    lv_obj_t *more_overlay_ = nullptr;
    lv_obj_t *more_clip_ = nullptr;
    lv_obj_t *lyrics_clip_ = nullptr;
    lv_obj_t *player_clip_ = nullptr;
    lv_obj_t *motion_clip_ = nullptr;
    lv_obj_t *motion_disc_ = nullptr;
    lv_area_t motion_origin_{};
    uint32_t motion_color_ = 0;
    bool motion_opening_ = false;
    lv_area_t volume_origin_{};
    lv_area_t more_origin_{};
    lv_area_t lyrics_origin_{};
    lv_area_t player_origin_{};
    bool lyrics_has_origin_ = false;
    bool player_from_pill_ = false;
    lv_obj_t *more_dl_lbl_ = nullptr;
    lv_obj_t *song_actions_ = nullptr;
    OnlineSong action_song_{};
    lv_obj_t *liked_meta_ = nullptr;
    lv_obj_t *liked_nav_ = nullptr;
    lv_obj_t *liked_prev_ = nullptr;
    lv_obj_t *liked_next_ = nullptr;
    lv_obj_t *liked_page_lbl_ = nullptr;
    lv_obj_t *more_mode_lbl_ = nullptr;
    lv_obj_t *bind_prompt_overlay_ = nullptr;
    lv_obj_t *logout_modal_ = nullptr;
    lv_obj_t *unlike_modal_ = nullptr;
    lv_obj_t *toast_box_ = nullptr;
    lv_obj_t *toast_lbl_ = nullptr;

    lv_timer_t *refresh_timer_ = nullptr;
    lv_timer_t *lyric_tick_timer_ = nullptr;
    lv_timer_t *qr_poll_timer_ = nullptr;
    lv_timer_t *voice_timer_ = nullptr;
    lv_timer_t *voice_reset_timer_ = nullptr;
    lv_timer_t *toast_timer_ = nullptr;
    bool qr_poll_in_flight_ = false;
    std::string qr_unikey_;
    std::string qr_url_;
    std::string qr_status_text_;

    View view_ = View::Menu;
    Tab tab_ = Tab::Browse;
    Tab rendered_tab_ = Tab::Browse;
    int daily_view_start_ = 0;
    int32_t browse_scroll_y_ = 0;
    bool has_rendered_tab_ = false;
    bool menu_returning_ = false;
    PlaylistSource rendered_source_ = PlaylistSource::Liked;
    int64_t rendered_playlist_ = 0;
    bool rebuild_queued_ = false;
    bool rebuild_after_scroll_ = false;
    bool playlist_from_charts_ = false;
    bool charts_loading_ = false;
    uint64_t cache_bytes_ = 0;
    lv_obj_t *menu_heading_ = nullptr;
    PlaylistSource pl_src_ = PlaylistSource::Liked;
    PlayMode play_mode_ = PlayMode::ListLoop;

    bool status_loading_ = false;
    bool status_received_ = false;
    bool profile_cached_ = false;
    bool profile_from_cache_ = false;
    std::string cached_profile_owner_;
    int32_t cached_profile_binding_ = -2;
    bool playback_history_loaded_ = false;
    bool offline_scanned_ = false;
    uint32_t media_sd_generation_ = 0;
    std::string last_offline_url_;
    bool liked_loading_ = false;
    bool daily_loading_ = false;
    bool playlists_loading_ = false;
    bool pl_tracks_loading_ = false;
    bool search_loading_ = false;
    bool local_caches_loaded_ = false;
    uint32_t loaded_sd_generation_ = 0;
    uint32_t loaded_cache_generation_ = 0;
    bool last_online_state_ = false;
    std::vector<int64_t> cached_song_ids_;
    std::shared_ptr<std::atomic<uint32_t>> queue_save_seq_ = std::make_shared<std::atomic<uint32_t>>(0);

    bool logged_in_ = false;
    int64_t ne_uid_ = 0;
    std::string nickname_;
    int vip_type_ = 0;
    int liked_total_ = 0;
    bool offline_external_ = false;
    int liked_next_offset_ = 0;
    int liked_view_start_ = 0;
    int rendered_liked_start_ = 0;
    int queue_view_start_ = 0;
    int rendered_queue_start_ = 0;
    int rendered_queue_base_ = 0;
    bool queue_focus_current_ = false;
    bool queue_auto_advance_ = false;
    bool queue_anchoring_ = false;
    bool queue_window_loading_ = false;
    bool pending_voice_resume_ = false;
    lv_obj_t *queue_current_row_ = nullptr;
    int64_t like_pending_id_ = 0;
    bool liked_has_more_ = false;
    std::string liked_etag_;
    std::string last_error_;

    int64_t selected_pl_id_ = 0;
    std::string selected_pl_name_;
    int pl_offset_ = 0;
    bool pl_has_more_ = false;
    int pl_total_ = 0;

    std::string input_query_;
    std::string active_search_query_;
    View search_return_view_ = View::Menu;
    View py_return_view_ = View::Menu;
    std::vector<std::string> recent_searches_;

    bool voice_holding_ = false;
    int voice_mode_ = 0; /* 0=Idle, 1=Listening, 2=Recognizing, 3=Notice */
    int voice_anim_tick_ = 0;
    std::string voice_status_text_;

    std::vector<OnlineSong> recent_plays_;
    std::vector<OnlineSong> active_songs_;
    std::vector<OnlineSong> next_songs_;
    uint32_t shuffle_seed_ = 0;
    OnlineSong pre_queue_song_{};
    bool playing_queued_song_ = false;
    bool pre_queue_online_ = false;
    bool using_liked_queue_ = true;
    bool using_playlist_queue_ = false;
    int64_t active_playlist_id_ = 0;
    std::string active_playlist_name_;
    int active_playlist_total_ = 0;
    bool active_playlist_has_more_ = false;
    int active_playlist_next_offset_ = 0;
    int active_playlist_base_ = 0;
    uint32_t playlist_page_seq_ = 0;
    int voice_liked_offset_ = 0;
    int voice_liked_total_ = 0;
    int current_liked_global_idx_ = -1;
    bool voice_liked_loading_ = false;
    std::string saved_queue_mode_;
    int64_t saved_playlist_id_ = 0;
    std::string saved_playlist_name_;
    int saved_playlist_total_ = 0;
    std::vector<PlaylistSummary> charts_;
    int64_t last_status_attempt_us_ = 0;
    int64_t recent_recorded_song_ = 0;
    std::vector<OnlineSong> liked_songs_;
    std::vector<int64_t> liked_ids_;
    int64_t liked_check_song_ = 0;
    int64_t liked_check_due_us_ = 0;
    uint32_t liked_check_generation_ = 0;
    std::vector<OnlineSong> daily_songs_;
    std::vector<PlaylistSummary> user_playlists_;
    std::vector<OnlineSong> pl_tracks_;
    std::vector<OnlineSong> search_songs_;
    std::vector<LocalSong> offline_songs_;

    /* Active track inside ScreenNetease player */
    bool active_is_online_ = false;
    int active_idx_ = -1;
    OnlineSong current_online_{};
    LocalSong current_local_{};
    std::string current_play_url_;
    std::string current_stream_direct_url_;
    bool current_use_proxy_ = false;
    std::string player_note_;
    uint32_t interruption_epoch_ = 0;
    bool interruption_seen_ = false;
    bool player_resolving_ = false;
    bool buffering_ = false;
    int buffer_percent_ = 0;
    std::atomic<uint32_t> play_request_{0};
    uint32_t auto_next_request_ = 0;
    uint32_t playback_poll_ = 0;
    int64_t poll_deadline_us_ = 0;
    int play_state_ = 0; /* 0=Idle, 1=Playing, 2=Paused */
    bool expect_auto_next_ = false;
    uint32_t local_elapsed_ms_ = 0;
    uint32_t local_duration_ms_ = 0;
    uint32_t elapsed_anchor_ms_ = 0;
    int64_t elapsed_anchor_us_ = 0;
    bool elapsed_anchor_running_ = false;
    bool progress_dragging_ = false;
    bool vol_popup_open_ = false;
    bool more_open_ = false;
    int volume_ = 65;
    int64_t toggle_guard_until_us_ = 0;
    int64_t seek_guard_until_us_ = 0;
    int64_t last_volume_update_us_ = 0;
    int64_t last_lyric_sync_us_ = 0;
    bool last_dl_done_seen_ = false;
    int64_t pending_download_song_id_ = 0;
    std::string pending_download_title_;
    lv_obj_t *download_title_ = nullptr;
    lv_obj_t *download_detail_ = nullptr;
    lv_obj_t *download_progress_ = nullptr;

    uint32_t theme_listener_ = 0;
    uint32_t applied_theme_ = 0xFFFFFFFFu;
    std::atomic<bool> is_active_{false};
    std::shared_ptr<std::atomic<uint32_t>> req_gen_ = std::make_shared<std::atomic<uint32_t>>(0);
};
