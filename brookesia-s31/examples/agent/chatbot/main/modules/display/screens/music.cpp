/*
 * Minimalist Smartwatch Music Suite (ScreenMusic):
 * - Ultra-clean Now Playing screen (only Song Title + Artist, sleek 3px white progress bar,
 *   white circular Play/Pause disc, popup volume overlay, dynamic Bluetooth tab hidden when
 *   disconnected, tapping Local opens playlist directly)
 * - 60 FPS Chinese/English Handwriting Search Pad (Google Input Tools HWR + offline stroke fallback)
 * - Persistent background SD download via media::MusicDownloader (Pause/Resume + survives page exit)
 */
#include "apps_extra.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <new>
#include <strings.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#if CONFIG_BT_AVRCP_ENABLED
#include "esp_avrc_api.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/display/display.hpp"
#include "modules/media/music_downloader.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/storage_manager.hpp"

using namespace esp_brookesia;
using AudioHelper = service::helper::Audio;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using BtSpeakerHelper = service::helper::BtSpeaker;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;
extern void ai_agents_set_local_music_status(bool playing, bool paused, const std::string &title, const std::string &url);

#if __has_include("music_api_key.local.hpp")
#include "music_api_key.local.hpp"
#endif
#ifndef WATCH_MUSIC_API_KEY
#define WATCH_MUSIC_API_KEY ""
#endif

namespace {

constexpr const char *TAG = "ScreenMusic";
constexpr const char *kJkApiKey = WATCH_MUSIC_API_KEY;

/* Minimalist Apple Watch / HarmonyOS Watch monochrome dark-glass palette */
constexpr uint32_t kBg       = 0x000000;
constexpr uint32_t kSurface  = 0x1A1A1E;
constexpr uint32_t kSurfHi   = 0x2A2A32;
constexpr uint32_t kBorder   = 0x2E2E36;
constexpr uint32_t kText     = 0xF5F5F7;
constexpr uint32_t kSub      = 0x8E8E93;
constexpr uint32_t kWhite    = 0xFFFFFF;
constexpr uint32_t kDarkInk  = 0x0A0A0D;
constexpr uint32_t kBlue     = 0x0A84FF;
constexpr uint32_t kGreen    = 0x30D158;

constexpr int kHwW = 244;
constexpr int kHwH = 136;

inline lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

bool has_audio_ext(const char *name)
{
    if (!name) return false;
    const size_t len = strlen(name);
    static const char *const kExts[] = {".mp3", ".wav", ".aac", ".flac", ".ogg", ".m4a"};
    for (const char *ext : kExts) {
        const size_t elen = strlen(ext);
        if (len > elen && strcasecmp(name + len - elen, ext) == 0) return true;
    }
    return false;
}

std::string strip_audio_ext(const std::string &name)
{
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0 && has_audio_ext(name.c_str())) {
        return name.substr(0, dot);
    }
    return name;
}

bool read_music_response(esp_http_client_handle_t client, std::string &body, size_t limit)
{
    char buffer[512];
    while (true) {
        const int bytes = esp_http_client_read(client, buffer, sizeof(buffer));
        if (bytes == 0) {
            return esp_http_client_is_complete_data_received(client);
        }
        if (bytes < 0 || static_cast<size_t>(bytes) > limit - body.size()) {
            return false;
        }
        body.append(buffer, static_cast<size_t>(bytes));
    }
}

lv_obj_t *make_btn(lv_obj_t *parent, int x, int y, int w, int h, const char *txt,
                   uint32_t bg, uint32_t fg, const lv_font_t *font,
                   lv_event_cb_t cb, void *ud, lv_obj_t **lbl_out = nullptr)
{
    lv_obj_t *b = lv_obj_create(parent);
    watch_ui::style_card(b, bg, h / 2, 0);
    watch_ui::attach_press_style(b, bg == kWhite ? 0xD8D8DC : kSurfHi);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, round_ui::fit_control_x(x, y, w, h), y);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (lbl_out) *lbl_out = l;
    return b;
}

/* Lightweight offline stroke geometry fallback when Google HWR is unreachable */
std::vector<std::string> offline_stroke_fallback(const std::vector< std::vector<std::pair<int16_t, int16_t>> > &strokes)
{
    const size_t n = strokes.size();
    if (n == 0) return {};
    if (n == 1) {
        const auto &s = strokes[0];
        if (s.size() >= 2) {
            const int dx = s.back().first - s.front().first;
            const int dy = s.back().second - s.front().second;
            if (std::abs(dx) > std::abs(dy) * 2) return {"一", "七", "晴", "天", "海"};
            if (std::abs(dy) > std::abs(dx) * 2) return {"1", "十", "日", "山", "月"};
        }
        return {"一", "人", "七", "夜", "晴"};
    }
    if (n == 2) return {"人", "七", "八", "十", "刀"};
    if (n == 3) return {"大", "山", "千", "小", "下"};
    if (n == 4) return {"天", "风", "云", "火", "水"};
    if (n == 5) return {"曲", "白", "生", "田", "立"};
    if (n == 6) return {"光", "年", "曲", "向", "后"};
    if (n == 7) return {"花", "我", "里", "来", "远"};
    if (n == 8) return {"夜", "青", "雨", "空", "明"};
    if (n == 9) return {"香", "风", "星", "春", "海"};
    if (n == 10) return {"海", "起", "爱", "笑", "家"};
    return {"晴", "稻", "花", "梦", "歌"};
}

}  // namespace

ScreenMusic::ScreenMusic()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Music))
{
    init_screen_ = lv_screen_active();
    build_ui();

    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
    });

    if (AudioPlaybackHelper::is_available()) {
        play_state_conn_ = AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::PlayStateChanged,
            [this](const std::string &, const std::string &) {
                if (playback_refresh_requested_.exchange(true)) return;
                if (!Display::get_instance().send_display_task([this] {
                        refresh_playback_status(true);
                    })) {
                    playback_refresh_requested_.store(false);
                }
            });

        vol_conn_ = AudioPlaybackHelper::subscribe_event(
            AudioPlaybackHelper::EventId::VolumeChanged,
            [this](const std::string &, double vol) {
                Display::get_instance().send_display_task([this, vol] {
                    volume_ = GeneralServices::get_instance().user_volume(static_cast<int>(vol));
                    if (is_active_.load(std::memory_order_acquire) && !vol_popup_open_) update_ui();
                });
            });
    }

    if (BtSpeakerHelper::is_available()) {
        auto sync_bt = [this](const std::string &, const boost::json::object &obj) {
            BtSpeakerHelper::State st{};
            if (!BROOKESIA_DESCRIBE_FROM_JSON(obj, st)) return;
            const bool connected = st.is_connected;
            const bool playing = st.is_music_active || (st.playback_status == BtSpeakerHelper::PlaybackStatus::Playing);
            std::string peer;
            if (st.connection.has_value()) {
                peer = !st.connection->name.empty() ? st.connection->name : st.connection->address;
            }
            const std::string title = st.metadata.title;
            const std::string artist = st.metadata.artist;
            const std::string album = st.metadata.album;
            const uint32_t duration_ms = st.metadata.duration_ms;
            const auto position_ms = st.metadata.position_ms;
            const auto time_us = st.metadata.position_time_us;
            media::MusicSession::get_instance().note_bt_state(
                connected, playing, peer, title, artist, album, duration_ms, position_ms);
            if (is_active_.load(std::memory_order_acquire)) {
                Display::get_instance().send_display_task([this, connected, playing, peer, title, artist, album, duration_ms, position_ms, time_us]() {
                    if (!is_active_.load(std::memory_order_acquire)) return;
                    const bool track_changed = (title != bt_title_) || (duration_ms != bt_duration_ms_);
                    if (connected && connected == bt_connected_ && playing == bt_playing_ && !track_changed &&
                            artist == bt_artist_ && album == bt_album_ && peer == bt_peer_) {
                        sync_bt_position(position_ms, time_us, false);
                        if (mode_ == Mode::Bluetooth && view_ == View::Player) update_playback_progress();
                        return;
                    }
                    const bool was_connected = bt_connected_;
                    if (mode_ == Mode::Bluetooth && playing != bt_playing_) toggle_guard_until_us_ = 0;
                    bt_connected_ = connected;
                    bt_playing_ = playing;
                    bt_peer_ = peer;
                    bt_title_ = title;
                    bt_artist_ = artist;
                    bt_album_ = album;
                    bt_duration_ms_ = duration_ms;
                    if (!connected && mode_ == Mode::Bluetooth) {
                        mode_ = Mode::Watch;
                    } else if (connected && !was_connected && playing) {
                        mode_ = Mode::Bluetooth;
                    }
                    sync_bt_position(position_ms, time_us, track_changed || !connected);
                    update_ui();
                });
            }
        };
        bt_state_conn_ = BtSpeakerHelper::subscribe_event(BtSpeakerHelper::EventId::StateChanged, sync_bt);
    }
}

ScreenMusic::~ScreenMusic()
{
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    ++*track_scan_request_;
    play_state_conn_.disconnect();
    vol_conn_.disconnect();
    bt_state_conn_.disconnect();
    if (anim_timer_) {
        lv_timer_delete(anim_timer_);
        anim_timer_ = nullptr;
    }
    if (hw_recog_timer_) {
        lv_timer_delete(hw_recog_timer_);
        hw_recog_timer_ = nullptr;
    }
    if (hw_buf_) {
        heap_caps_free(hw_buf_);
        hw_buf_ = nullptr;
    }
    destroy_ui();
}

void ScreenMusic::handle_back()
{
    if (vol_popup_open_) {
        set_vol_popup(false);
        return;
    }
    if (view_ == View::KeyboardFallback) {
        set_view(View::HandwritingSearch);
    } else if (view_ == View::HandwritingSearch || view_ == View::SearchResult) {
        set_view(View::Extension);
        set_ext_tab(ExtTab::Search);
    } else if (view_ != View::Player) {
        set_view(View::Player);
        if (player_view_) watch_ui::slide_in_x(player_view_, -24, 140);
    }
}

void ScreenMusic::handle_swipe_left()
{
    if (vol_popup_open_) {
        set_vol_popup(false);
        return;
    }
    if (view_ == View::Player) {
        scan_tracks();
        set_view(View::Extension);
        if (ext_view_) watch_ui::slide_in_x(ext_view_, 28, 140);
    }
}

void ScreenMusic::show_player(bool bluetooth)
{
    set_vol_popup(false);
    set_mode(bluetooth ? Mode::Bluetooth : Mode::Watch, false);
    set_view(View::Player);
}

void ScreenMusic::show_voice_search(const std::string &query, const media::TrackItem *track, const std::string &error)
{
    ++search_request_id_;
    searching_.store(false, std::memory_order_release);
    search_query_ = query;
    search_status_ = error;
    search_result_ = track ? OnlineResult{true, track->track_id, track->title, track->artist, track->album, track->url}
                           : OnlineResult{};
    set_vol_popup(false);
    set_mode(Mode::Watch, false);
    set_view(View::SearchResult);
}

void ScreenMusic::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    watch_ui::apply_screen_bg(root_);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);

    build_player_view();
    build_ext_view();
    build_handwriting_view();
    build_result_view();
    build_keyboard_view();
    build_local_list_view();

    /* Top-right persistent download progress badge */
    dl_badge_ = make_btn(panel_, 214, 54, 70, 24, "", watch_ui::theme().accent, watch_ui::theme().accent_fg, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        auto &dl = media::MusicDownloader::get_instance();
        const auto st = dl.status();
        if (st.state == media::DownloadState::Downloading || st.state == media::DownloadState::Paused) {
            dl.toggle_or_start(st.song_name, st.url);
            self->update_dl_badge();
            if (self->view_ == View::SearchResult) self->update_result_ui();
        } else if (st.state == media::DownloadState::Error && !st.url.empty()) {
            dl.toggle_or_start(st.song_name, st.url);
            self->update_dl_badge();
        }
    }, this, &dl_badge_label_);
    lv_obj_add_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);

    build_vol_overlay();
    apply_theme_styles();
    set_view(View::Player);
}

void ScreenMusic::build_player_view()
{
    const auto &t = watch_ui::theme();
    player_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(player_view_);
    lv_obj_set_size(player_view_, 360, 360);
    lv_obj_remove_flag(player_view_, LV_OBJ_FLAG_SCROLLABLE);

    /* Top minimalist pill (clean source or solid [本机 | 蓝牙] switcher when BT connected) */
    hdr_title_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(hdr_title_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hdr_title_, col(t.text_sub), 0);
    lv_label_set_text(hdr_title_, "音乐");
    lv_obj_align(hdr_title_, LV_ALIGN_TOP_MID, 0, 32);

    seg_wrap_ = lv_obj_create(player_view_);
    watch_ui::style_card(seg_wrap_, t.surface, 15, 0);
    lv_obj_set_size(seg_wrap_, LV_SIZE_CONTENT, 30);
    lv_obj_set_style_pad_hor(seg_wrap_, 3, 0);
    lv_obj_set_style_pad_ver(seg_wrap_, 3, 0);
    lv_obj_set_style_pad_column(seg_wrap_, 3, 0);
    lv_obj_set_flex_flow(seg_wrap_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(seg_wrap_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(seg_wrap_, LV_ALIGN_TOP_MID, 0, 26);

    auto make_tab = [&](const char *txt) -> lv_obj_t * {
        lv_obj_t *b = lv_obj_create(seg_wrap_);
        watch_ui::style_card(b, t.surface, 12, 0);
        lv_obj_set_size(b, 58, 24);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(t.text), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
            auto *obj = static_cast<lv_obj_t *>(lv_event_get_target(e));
            if (!self) return;
            if (obj == self->tab_bt_) self->set_mode(Mode::Bluetooth, true);
            else if (obj == self->tab_watch_) self->set_mode(Mode::Watch, true);
        }, LV_EVENT_SHORT_CLICKED, this);
        return b;
    };

    tab_watch_ = make_tab("本机");
    tab_bt_ = make_tab("蓝牙");
    lv_obj_add_flag(seg_wrap_, LV_OBJ_FLAG_HIDDEN);

    /* Song Title & Artist */
    title_label_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(title_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(title_label_, col(t.text), 0);
    lv_obj_set_width(title_label_, 236);
    lv_label_set_long_mode(title_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(title_label_, "音乐");
    lv_obj_align(title_label_, LV_ALIGN_TOP_MID, 0, 62);

    artist_label_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(artist_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(artist_label_, col(t.text_sub), 0);
    lv_obj_set_width(artist_label_, 226);
    lv_label_set_long_mode(artist_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(artist_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(artist_label_, "左滑调节音量 · 搜歌 · 歌单");
    lv_obj_align(artist_label_, LV_ALIGN_TOP_MID, 0, 90);

    /* Signature 5-Bar Solid Kinetic Equalizer */
    eq_.create(player_view_, 5, 12, 9, 52);
    if (eq_.wrap) {
        lv_obj_align(eq_.wrap, LV_ALIGN_TOP_MID, 0, 118);
    }

    /* Slim seekable capsule progress slider */
    progress_bar_ = lv_slider_create(player_view_);
    lv_obj_set_size(progress_bar_, 216, 7);
    lv_obj_align(progress_bar_, LV_ALIGN_TOP_MID, 0, 186);
    lv_slider_set_range(progress_bar_, 0, 1000);
    lv_slider_set_value(progress_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(progress_bar_, 16);
    watch_ui::style_seek_slider(progress_bar_, t.accent);

    lv_obj_add_event_cb(progress_bar_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        auto *sl = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (!self || !sl || self->mode_ != Mode::Watch || self->local_duration_ms_ == 0 || self->play_state_ == 0) {
            return;
        }
        const auto code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            self->progress_dragging_ = true;
            return;
        }
        if (code == LV_EVENT_VALUE_CHANGED && self->progress_dragging_) {
            const uint32_t preview_ms = static_cast<uint32_t>(
                (static_cast<uint64_t>(std::clamp<int>(lv_slider_get_value(sl), 0, 1000)) * self->local_duration_ms_) / 1000ULL);
            if (self->elapsed_label_) {
                char text[20];
                snprintf(text, sizeof(text), "%02lu:%02lu",
                         static_cast<unsigned long>(preview_ms / 60000),
                         static_cast<unsigned long>(preview_ms / 1000 % 60));
                lv_label_set_text(self->elapsed_label_, text);
            }
            return;
        }
        if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            if (!self->progress_dragging_) return;
            self->progress_dragging_ = false;
            const int v = std::clamp<int>(lv_slider_get_value(sl), 0, 1000);
            const uint32_t target_ms = static_cast<uint32_t>(
                (static_cast<uint64_t>(v) * self->local_duration_ms_) / 1000ULL);
            self->local_elapsed_ms_ = target_ms;
            self->seek_guard_until_us_ = esp_timer_get_time() + 700000;
            self->update_playback_progress();
            GeneralServices::seek_playback(target_ms, self->local_duration_ms_);
        }
    }, LV_EVENT_ALL, this);

    elapsed_label_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(elapsed_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(elapsed_label_, col(t.text_sub), 0);
    lv_label_set_text(elapsed_label_, "00:00");
    lv_obj_set_pos(elapsed_label_, 72, 198);

    duration_label_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(duration_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(duration_label_, col(t.text_sub), 0);
    lv_label_set_text(duration_label_, "--:--");
    lv_obj_align(duration_label_, LV_ALIGN_TOP_RIGHT, -72, 198);

    /* Clean Bottom Transport Row: Prev | Solid Accent Play/Pause | Next
     * Use LV_EVENT_CLICKED + 10px ext_click_area for crisp thumb response on 1.85" glass. */
    prev_btn_ = make_btn(player_view_, 78, 240, 48, 48, WI_PREV, t.surface, t.text, &font_icons, nullptr, this);
    lv_obj_set_ext_click_area(prev_btn_, 10);
    lv_obj_add_event_cb(prev_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->step_track(-1);
    }, LV_EVENT_CLICKED, this);

    play_btn_ = make_btn(player_view_, 150, 234, 60, 60, WI_PLAY, t.accent, t.accent_fg, &font_icons_28, nullptr, this, &play_btn_label_);
    lv_obj_set_ext_click_area(play_btn_, 12);
    lv_obj_add_event_cb(play_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->toggle_play_pause();
    }, LV_EVENT_CLICKED, this);

    next_btn_ = make_btn(player_view_, 234, 240, 48, 48, WI_NEXT, t.surface, t.text, &font_icons, nullptr, this);
    lv_obj_set_ext_click_area(next_btn_, 10);
    lv_obj_add_event_cb(next_btn_, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->step_track(1);
    }, LV_EVENT_CLICKED, this);

    /* Bottom 2-page indicator dots (active solid capsule + subtle dot) */
    player_dot0_ = lv_obj_create(player_view_);
    lv_obj_remove_style_all(player_dot0_);
    lv_obj_set_size(player_dot0_, 18, 6);
    lv_obj_set_style_radius(player_dot0_, 3, 0);
    lv_obj_set_style_bg_color(player_dot0_, col(t.accent), 0);
    lv_obj_set_style_bg_opa(player_dot0_, LV_OPA_COVER, 0);
    lv_obj_set_pos(player_dot0_, 165, 316);

    player_dot1_ = lv_obj_create(player_view_);
    lv_obj_remove_style_all(player_dot1_);
    lv_obj_set_size(player_dot1_, 6, 6);
    lv_obj_set_style_radius(player_dot1_, 3, 0);
    lv_obj_set_style_bg_color(player_dot1_, col(t.rim), 0);
    lv_obj_set_style_bg_opa(player_dot1_, LV_OPA_COVER, 0);
    lv_obj_set_pos(player_dot1_, 189, 316);
}

void ScreenMusic::build_ext_view()
{
    const auto &t = watch_ui::theme();
    ext_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(ext_view_);
    lv_obj_set_size(ext_view_, 360, 360);
    lv_obj_remove_flag(ext_view_, LV_OBJ_FLAG_SCROLLABLE);

    /* Top 3-Segment Solid Pill Switcher: 音量 | 搜歌 | 歌单 (ZERO border) */
    ext_seg_ = lv_obj_create(ext_view_);
    watch_ui::style_card(ext_seg_, t.surface, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(ext_seg_, 210, 34);
    lv_obj_align(ext_seg_, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_set_style_pad_all(ext_seg_, 3, 0);
    lv_obj_set_style_pad_column(ext_seg_, 3, 0);
    lv_obj_set_flex_flow(ext_seg_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ext_seg_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    static constexpr const char *kTabNames[3] = {"音量", "搜歌", "歌单"};
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *b = lv_obj_create(ext_seg_);
        watch_ui::style_card(b, t.surface, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(b, 66, 28);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_label_set_text(l, kTabNames[i]);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(btn)));
            self->set_ext_tab(static_cast<ExtTab>(std::clamp(idx, 0, 2)));
        }, LV_EVENT_SHORT_CLICKED, this);
        ext_tab_btns_[i] = b;
    }

    /* -------- Pane 0: Volume Control -------- */
    lv_obj_t *p_vol = lv_obj_create(ext_view_);
    lv_obj_remove_style_all(p_vol);
    lv_obj_set_size(p_vol, 250, 224);
    lv_obj_align(p_vol, LV_ALIGN_TOP_MID, 0, 78);
    lv_obj_remove_flag(p_vol, LV_OBJ_FLAG_SCROLLABLE);
    ext_panes_[0] = p_vol;

    ext_vol_pct_ = lv_label_create(p_vol);
    lv_obj_set_style_text_font(ext_vol_pct_, &font_ui_28, 0);
    lv_obj_set_style_text_color(ext_vol_pct_, col(t.accent), 0);
    lv_label_set_text(ext_vol_pct_, "60%");
    lv_obj_align(ext_vol_pct_, LV_ALIGN_TOP_MID, 0, 18);

    ext_vol_slider_ = lv_slider_create(p_vol);
    lv_obj_set_size(ext_vol_slider_, 224, 38);
    lv_obj_align(ext_vol_slider_, LV_ALIGN_TOP_MID, 0, 70);
    lv_slider_set_range(ext_vol_slider_, 0, 100);
    lv_slider_set_value(ext_vol_slider_, volume_, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(ext_vol_slider_, 12);
    watch_ui::style_capsule_slider(ext_vol_slider_, t.accent);
    lv_obj_add_event_cb(ext_vol_slider_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        const bool finished = code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST;
        if (code != LV_EVENT_VALUE_CHANGED && !finished) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        auto *sl = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (self && sl) {
            self->set_volume_direct(lv_slider_get_value(sl), finished);
        }
    }, LV_EVENT_ALL, this);

    ext_vol_minus_ = make_btn(p_vol, 16, 130, 102, 42, "音量 -", t.surface, t.text, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (self) {
            self->set_volume_direct(std::max(0, self->volume_ - 10), true);
            if (self->ext_vol_slider_) lv_slider_set_value(self->ext_vol_slider_, self->volume_, LV_ANIM_OFF);
        }
    }, this);

    ext_vol_plus_ = make_btn(p_vol, 132, 130, 102, 42, "音量 +", t.accent, t.accent_fg, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (self) {
            self->set_volume_direct(std::min(100, self->volume_ + 10), true);
            if (self->ext_vol_slider_) lv_slider_set_value(self->ext_vol_slider_, self->volume_, LV_ANIM_OFF);
        }
    }, this);

    lv_obj_t *vhint = lv_label_create(p_vol);
    lv_obj_set_style_text_font(vhint, &font_ui_14, 0);
    lv_obj_set_style_text_color(vhint, col(t.text_sub), 0);
    lv_label_set_text(vhint, "右滑返回音乐主屏");
    lv_obj_align(vhint, LV_ALIGN_TOP_MID, 0, 188);

    /* -------- Pane 1: Online Search (Handwriting + Keyboard + Hot Pills) -------- */
    lv_obj_t *p_sch = lv_obj_create(ext_view_);
    lv_obj_remove_style_all(p_sch);
    lv_obj_set_size(p_sch, 244, 224);
    lv_obj_align(p_sch, LV_ALIGN_TOP_MID, 0, 78);
    lv_obj_set_flex_flow(p_sch, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(p_sch, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(p_sch, 10, 0);
    lv_obj_remove_flag(p_sch, LV_OBJ_FLAG_SCROLLABLE);
    ext_panes_[1] = p_sch;

    /* Solid primary CTA row: 手写搜歌 + 键盘 */
    lv_obj_t *sch_row = lv_obj_create(p_sch);
    lv_obj_remove_style_all(sch_row);
    lv_obj_set_size(sch_row, 236, 46);
    lv_obj_set_flex_flow(sch_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sch_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(sch_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hw_go = make_btn(sch_row, 0, 0, 146, 44, "手写搜歌", t.accent, t.accent_fg, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) {
            self->set_view(View::HandwritingSearch);
        }
    }, this);
    lv_obj_set_style_radius(hw_go, 22, 0);

    lv_obj_t *kb_go = make_btn(sch_row, 0, 0, 80, 44, "键盘", t.surface, t.text, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) {
            self->set_view(View::KeyboardFallback);
        }
    }, this);
    lv_obj_set_style_radius(kb_go, 22, 0);

    /* Quick keyword solid pills (2x2 clean grid) */
    lv_obj_t *kw_grid = lv_obj_create(p_sch);
    lv_obj_remove_style_all(kw_grid);
    lv_obj_set_size(kw_grid, 236, 86);
    lv_obj_set_flex_flow(kw_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(kw_grid, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(kw_grid, 8, 0);
    lv_obj_set_style_pad_column(kw_grid, 8, 0);
    lv_obj_remove_flag(kw_grid, LV_OBJ_FLAG_SCROLLABLE);

    static constexpr const char *kQuickKws[4] = {"周杰伦", "晴天", "林俊杰", "轻音乐"};
    for (int i = 0; i < 4; ++i) {
        lv_obj_t *qb = make_btn(kw_grid, 0, 0, 110, 38, kQuickKws[i], t.surface, t.text, &font_ui_14, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const char *kw = static_cast<const char *>(lv_obj_get_user_data(btn));
            if (kw && kw[0]) {
                self->search_query_ = kw;
                self->start_online_search(kw);
            }
        }, this);
        lv_obj_set_style_radius(qb, 19, 0);
        lv_obj_set_user_data(qb, const_cast<char *>(kQuickKws[i]));
    }

    ext_search_res_btn_ = make_btn(p_sch, 0, 0, 236, 44, "查看上次搜索结果", t.surface_hi, t.text, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) {
            if (self->search_result_.valid) self->set_view(View::SearchResult);
            else self->set_view(View::HandwritingSearch);
        }
    }, this, &ext_search_res_lbl_);
    lv_obj_set_style_radius(ext_search_res_btn_, 16, 0);

    /* -------- Pane 2: Playlist (SOLID accent card for currently playing!) -------- */
    lv_obj_t *p_list = lv_obj_create(ext_view_);
    lv_obj_remove_style_all(p_list);
    lv_obj_set_size(p_list, 248, 224);
    lv_obj_align(p_list, LV_ALIGN_TOP_MID, 0, 76);
    lv_obj_remove_flag(p_list, LV_OBJ_FLAG_SCROLLABLE);
    ext_panes_[2] = p_list;

    local_count_label_ = lv_label_create(p_list);
    lv_obj_set_style_text_font(local_count_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(local_count_label_, col(t.text_sub), 0);
    lv_label_set_text(local_count_label_, "0 首曲目");
    lv_obj_align(local_count_label_, LV_ALIGN_TOP_MID, 0, 0);

    local_list_ = lv_obj_create(p_list);
    lv_obj_remove_style_all(local_list_);
    lv_obj_set_size(local_list_, 244, 200);
    lv_obj_align(local_list_, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_add_flag(local_list_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(local_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(local_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(local_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(local_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(local_list_, 8, 0);
    lv_obj_set_style_pad_bottom(local_list_, 28, 0);
    lv_obj_add_event_cb(local_list_, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    /* Bottom 2-page indicator dots (second dot active!) */
    ext_dot0_ = lv_obj_create(ext_view_);
    lv_obj_remove_style_all(ext_dot0_);
    lv_obj_set_size(ext_dot0_, 6, 6);
    lv_obj_set_style_radius(ext_dot0_, 3, 0);
    lv_obj_set_style_bg_color(ext_dot0_, col(t.rim), 0);
    lv_obj_set_style_bg_opa(ext_dot0_, LV_OPA_COVER, 0);
    lv_obj_set_pos(ext_dot0_, 165, 316);

    ext_dot1_ = lv_obj_create(ext_view_);
    lv_obj_remove_style_all(ext_dot1_);
    lv_obj_set_size(ext_dot1_, 18, 6);
    lv_obj_set_style_radius(ext_dot1_, 3, 0);
    lv_obj_set_style_bg_color(ext_dot1_, col(t.accent), 0);
    lv_obj_set_style_bg_opa(ext_dot1_, LV_OPA_COVER, 0);
    lv_obj_set_pos(ext_dot1_, 177, 316);

    lv_obj_add_flag(ext_view_, LV_OBJ_FLAG_HIDDEN);
    set_ext_tab(ExtTab::Playlist);
}

void ScreenMusic::set_ext_tab(ExtTab tab)
{
    ext_tab_ = tab;
    const auto &t = watch_ui::theme();
    for (int i = 0; i < 3; ++i) {
        const bool on = (static_cast<int>(tab) == i);
        if (ext_panes_[i]) {
            if (on) lv_obj_remove_flag(ext_panes_[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(ext_panes_[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (ext_tab_btns_[i]) {
            lv_obj_set_style_bg_color(ext_tab_btns_[i], col(on ? t.accent : t.surface), 0);
            if (lv_obj_t *l = lv_obj_get_child(ext_tab_btns_[i], 0); l != nullptr) {
                lv_obj_set_style_text_color(l, col(on ? t.accent_fg : t.text_sub), 0);
            }
        }
    }
    if (tab == ExtTab::Volume) {
        if (ext_vol_slider_) lv_slider_set_value(ext_vol_slider_, volume_, LV_ANIM_OFF);
        if (ext_vol_pct_) {
            char vbuf[16];
            snprintf(vbuf, sizeof(vbuf), "%d%%", volume_);
            lv_label_set_text(ext_vol_pct_, vbuf);
        }
    } else if (tab == ExtTab::Playlist) {
        rebuild_local_list();
    } else if (tab == ExtTab::Search && ext_search_res_lbl_) {
        if (search_result_.valid) {
            const std::string clean = watch_ui::sanitize_text(search_result_.name, &font_ui_14);
            std::string txt = "上次: " + (clean.empty() ? "结果" : clean);
            lv_label_set_text(ext_search_res_lbl_, txt.c_str());
        } else {
            lv_label_set_text(ext_search_res_lbl_, "在线曲库 · jkapi");
        }
    }
}

void ScreenMusic::apply_theme_styles()
{
    if (!root_) return;
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    eq_.restyle();
    if (hdr_title_) lv_obj_set_style_text_color(hdr_title_, col(t.text_sub), 0);
    if (seg_wrap_) watch_ui::apply_theme_card(seg_wrap_, false, 15);
    if (title_label_) lv_obj_set_style_text_color(title_label_, col(t.text), 0);
    if (artist_label_) lv_obj_set_style_text_color(artist_label_, col(t.text_sub), 0);
    if (progress_bar_) watch_ui::style_seek_slider(progress_bar_, t.accent);
    if (elapsed_label_) lv_obj_set_style_text_color(elapsed_label_, col(t.text_sub), 0);
    if (duration_label_) lv_obj_set_style_text_color(duration_label_, col(t.text_sub), 0);
    if (prev_btn_) watch_ui::apply_circle_button(prev_btn_, t.surface, t.surface_press);
    if (next_btn_) watch_ui::apply_circle_button(next_btn_, t.surface, t.surface_press);
    if (play_btn_) watch_ui::apply_circle_button(play_btn_, t.accent, t.surface_press);
    if (play_btn_label_) lv_obj_set_style_text_color(play_btn_label_, col(t.accent_fg), 0);
    if (player_dot0_) lv_obj_set_style_bg_color(player_dot0_, col(t.accent), 0);
    if (player_dot1_) lv_obj_set_style_bg_color(player_dot1_, col(t.rim), 0);
    if (ext_dot0_) lv_obj_set_style_bg_color(ext_dot0_, col(t.rim), 0);
    if (ext_dot1_) lv_obj_set_style_bg_color(ext_dot1_, col(t.accent), 0);
    if (ext_seg_) lv_obj_set_style_bg_color(ext_seg_, col(t.surface), 0);
    if (ext_vol_pct_) lv_obj_set_style_text_color(ext_vol_pct_, col(t.accent), 0);
    if (ext_vol_slider_) watch_ui::style_capsule_slider(ext_vol_slider_, t.accent);
    if (ext_vol_minus_) lv_obj_set_style_bg_color(ext_vol_minus_, col(t.surface), 0);
    if (ext_vol_plus_) {
        lv_obj_set_style_bg_color(ext_vol_plus_, col(t.accent), 0);
        if (lv_obj_t *l = lv_obj_get_child(ext_vol_plus_, 0)) lv_obj_set_style_text_color(l, col(t.accent_fg), 0);
    }
    if (hw_view_) watch_ui::apply_screen_bg(hw_view_);
    if (res_view_) watch_ui::apply_screen_bg(res_view_);
    if (kb_view_) watch_ui::apply_screen_bg(kb_view_);
    set_ext_tab(ext_tab_);
}

void ScreenMusic::build_vol_overlay()
{
    vol_overlay_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(vol_overlay_);
    lv_obj_set_size(vol_overlay_, 360, 360);
    lv_obj_set_style_bg_color(vol_overlay_, col(kBg), 0);
    lv_obj_set_style_bg_opa(vol_overlay_, 215, 0);
    lv_obj_add_flag(vol_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(vol_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(vol_overlay_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (self && lv_event_get_target(e) == self->vol_overlay_) {
            self->set_vol_popup(false);
        }
    }, LV_EVENT_CLICKED, this);

    lv_obj_t *card = lv_obj_create(vol_overlay_);
    watch_ui::style_card(card, 0x18181D, 26, kBorder);
    lv_obj_set_size(card, 264, 118);
    lv_obj_center(card);

    vol_popup_label_ = lv_label_create(card);
    lv_obj_set_style_text_font(vol_popup_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(vol_popup_label_, col(kWhite), 0);
    lv_label_set_text(vol_popup_label_, "音量 60%");
    lv_obj_align(vol_popup_label_, LV_ALIGN_TOP_MID, 0, 16);

    vol_slider_ = lv_slider_create(card);
    lv_obj_set_size(vol_slider_, 220, 36);
    lv_obj_align(vol_slider_, LV_ALIGN_TOP_MID, 0, 56);
    lv_slider_set_range(vol_slider_, 0, 100);
    lv_slider_set_value(vol_slider_, 60, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(vol_slider_, col(0x282830), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(vol_slider_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(vol_slider_, 18, LV_PART_MAIN);
    lv_obj_set_style_bg_color(vol_slider_, col(kWhite), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(vol_slider_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(vol_slider_, 18, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(vol_slider_, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(vol_slider_, 0, LV_PART_KNOB);

    lv_obj_add_event_cb(vol_slider_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        const bool finished = code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST;
        if (code != LV_EVENT_VALUE_CHANGED && !finished) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        auto *sl = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (self && sl) {
            self->set_volume_direct(lv_slider_get_value(sl), finished);
        }
    }, LV_EVENT_ALL, this);

    lv_obj_add_flag(vol_overlay_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenMusic::build_handwriting_view()
{
    hw_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(hw_view_);
    lv_obj_set_size(hw_view_, 360, 360);
    lv_obj_set_style_bg_color(hw_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(hw_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(hw_view_, LV_OBJ_FLAG_SCROLLABLE);

    /* Top query bar (x=66..242) + Blue Search Icon Button (x=250..284) safely inside top chord */
    lv_obj_t *qbox = lv_obj_create(hw_view_);
    watch_ui::style_card(qbox, kSurface, 17, kBorder);
    lv_obj_set_size(qbox, 174, 34);
    lv_obj_set_pos(qbox, 68, 28);

    hw_query_label_ = lv_label_create(qbox);
    lv_obj_set_style_text_font(hw_query_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hw_query_label_, col(kSub), 0);
    lv_obj_set_width(hw_query_label_, 154);
    lv_label_set_long_mode(hw_query_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(hw_query_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hw_query_label_, "手写输入歌名");
    lv_obj_center(hw_query_label_);

    make_btn(hw_view_, 250, 28, 38, 34, WI_SEARCH, kBlue, kWhite, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        /* If user wrote a char and immediately hit search before picking candidate, use top candidate */
        if (self->hw_auto_commit_pending_ && !self->hw_candidates_[0].empty()) {
            self->append_query_text(self->hw_candidates_[0]);
            self->clear_hw_pad();
        }
        if (!self->search_query_.empty()) {
            self->start_online_search(self->search_query_);
        }
    }, this);

    /* Candidate strip (y=68..98, 5 crisp dark pills) */
    for (int i = 0; i < 5; ++i) {
        hw_cand_btns_[i] = make_btn(
            hw_view_, 46 + i * 55, 68, 50, 28, "",
            kSurface, kWhite, &font_ui_14,
            [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
                auto *btn = static_cast<lv_obj_t *>(lv_event_get_target(e));
                if (!self || !btn) return;
                for (int k = 0; k < 5; ++k) {
                    if (self->hw_cand_btns_[k] == btn && !self->hw_candidates_[k].empty()) {
                        self->append_query_text(self->hw_candidates_[k]);
                        self->clear_hw_pad();
                        break;
                    }
                }
            },
            this, &hw_cand_labels_[i]);
        lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }

    hw_hint_label_ = lv_label_create(hw_view_);
    lv_obj_set_style_text_font(hw_hint_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hw_hint_label_, col(kSub), 0);
    lv_label_set_text(hw_hint_label_, "在下方手写区域写字");
    lv_obj_align(hw_hint_label_, LV_ALIGN_TOP_MID, 0, 73);

    /* Smooth 60 FPS Handwriting Pad (244x136 centered at x=58, y=104) */
    lv_obj_t *pad_frame = lv_obj_create(hw_view_);
    watch_ui::style_card(pad_frame, 0x131317, 18, kBorder);
    lv_obj_set_size(pad_frame, kHwW, kHwH);
    lv_obj_set_pos(pad_frame, (360 - kHwW) / 2, 104);

    hw_pad_img_ = lv_image_create(pad_frame);
    lv_obj_set_pos(hw_pad_img_, 0, 0);
    lv_obj_set_size(hw_pad_img_, kHwW, kHwH);
    lv_obj_add_flag(hw_pad_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(hw_pad_img_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_add_event_cb(hw_pad_img_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self || !self->hw_buf_) return;

        if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
            lv_indev_t *indev = lv_indev_active();
            if (!indev) return;
            lv_point_t pt{};
            lv_indev_get_point(indev, &pt);
            lv_area_t area{};
            lv_obj_get_coords(self->hw_pad_img_, &area);
            const int x = std::clamp<int>(pt.x - area.x1, 2, kHwW - 3);
            const int y = std::clamp<int>(pt.y - area.y1, 2, kHwH - 3);

            if (code == LV_EVENT_PRESSED) {
                /* If previous char already produced candidates and user starts a fresh char
                   after candidates arrived, auto-accept top candidate first! */
                if (self->hw_auto_commit_pending_ && !self->hw_candidates_[0].empty()) {
                    self->append_query_text(self->hw_candidates_[0]);
                    self->clear_hw_pad();
                }
                if (self->hw_recog_timer_) {
                    lv_timer_pause(self->hw_recog_timer_);
                }
                self->hw_pen_down_ = true;
                self->hw_last_x_ = static_cast<int16_t>(x);
                self->hw_last_y_ = static_cast<int16_t>(y);
                self->hw_strokes_.push_back({{static_cast<int16_t>(x), static_cast<int16_t>(y)}});
                self->draw_hw_line(x, y, x, y);
            } else if (self->hw_pen_down_) {
                self->draw_hw_line(self->hw_last_x_, self->hw_last_y_, x, y);
                if (!self->hw_strokes_.empty()) {
                    auto &cur = self->hw_strokes_.back();
                    if (cur.empty() ||
                        (std::abs(x - cur.back().first) + std::abs(y - cur.back().second)) >= 4) {
                        if (cur.size() < 64) {
                            cur.push_back({static_cast<int16_t>(x), static_cast<int16_t>(y)});
                        }
                    }
                }
                self->hw_last_x_ = static_cast<int16_t>(x);
                self->hw_last_y_ = static_cast<int16_t>(y);
            }
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            if (self->hw_pen_down_) {
                self->hw_pen_down_ = false;
                self->schedule_hw_recognize();
            }
        }
    }, LV_EVENT_ALL, this);

    /* Bottom minimalist toolbar (y=252..286): 返回 | 重写 | 退格 | 键盘 */
    make_btn(hw_view_, 56, 252, 56, 34, "返回", kSurface, kText, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->set_view(View::Player);
    }, this);

    make_btn(hw_view_, 118, 252, 56, 34, "重写", kSurface, kText, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->clear_hw_pad();
    }, this);

    make_btn(hw_view_, 180, 252, 56, 34, WI_BACKSP, kSurface, kText, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        if (!self->hw_strokes_.empty()) {
            self->clear_hw_pad();
        } else {
            self->pop_query_utf8();
        }
    }, this);

    make_btn(hw_view_, 242, 252, 62, 34, "键盘", kSurface, kSub, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->set_view(View::KeyboardFallback);
    }, this);

    lv_obj_add_flag(hw_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenMusic::build_result_view()
{
    res_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(res_view_);
    lv_obj_set_size(res_view_, 360, 360);
    lv_obj_set_style_bg_color(res_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(res_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(res_view_, LV_OBJ_FLAG_SCROLLABLE);

    /* Minimalist Search Result View */
    res_title_label_ = lv_label_create(res_view_);
    lv_obj_set_style_text_font(res_title_label_, &font_ui_20, 0);
    lv_obj_set_style_text_color(res_title_label_, col(kWhite), 0);
    lv_obj_set_width(res_title_label_, 268);
    lv_label_set_long_mode(res_title_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(res_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(res_title_label_, "搜索中...");
    lv_obj_align(res_title_label_, LV_ALIGN_TOP_MID, 0, 74);

    res_artist_label_ = lv_label_create(res_view_);
    lv_obj_set_style_text_font(res_artist_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(res_artist_label_, col(kSub), 0);
    lv_obj_set_width(res_artist_label_, 244);
    lv_label_set_long_mode(res_artist_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(res_artist_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(res_artist_label_, "--");
    lv_obj_align(res_artist_label_, LV_ALIGN_TOP_MID, 0, 108);

    res_status_label_ = lv_label_create(res_view_);
    lv_obj_set_style_text_font(res_status_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(res_status_label_, col(kBlue), 0);
    lv_obj_set_width(res_status_label_, 244);
    lv_obj_set_style_text_align(res_status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(res_status_label_, "");
    lv_obj_align(res_status_label_, LV_ALIGN_TOP_MID, 0, 138);

    res_play_btn_ = make_btn(res_view_, 64, 182, 110, 44, "播放", kWhite, kDarkInk, &font_ui_20, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->play_online_result();
    }, this);

    res_dl_btn_ = make_btn(res_view_, 186, 182, 110, 44, "下载", kSurface, kWhite, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->toggle_online_download();
    }, this, &res_dl_label_);

    make_btn(res_view_, 122, 254, 116, 36, "继续搜歌", kSurface, kSub, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->set_view(View::HandwritingSearch);
    }, this);

    lv_obj_add_flag(res_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenMusic::build_keyboard_view()
{
    kb_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(kb_view_);
    lv_obj_set_size(kb_view_, 360, 360);
    lv_obj_set_style_bg_color(kb_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(kb_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(kb_view_, LV_OBJ_FLAG_SCROLLABLE);

    make_btn(kb_view_, 74, 28, 54, 32, "手写", kSurface, kText, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->set_view(View::HandwritingSearch);
    }, this);

    kb_ta_ = lv_textarea_create(kb_view_);
    lv_obj_set_size(kb_ta_, 156, 34);
    lv_obj_set_pos(kb_ta_, 134, 27);
    lv_textarea_set_one_line(kb_ta_, true);
    lv_textarea_set_placeholder_text(kb_ta_, "输入歌名...");
    lv_obj_set_style_bg_color(kb_ta_, col(kSurface), 0);
    lv_obj_set_style_bg_opa(kb_ta_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(kb_ta_, 0, 0);
    lv_obj_set_style_radius(kb_ta_, 17, 0);
    lv_obj_set_style_text_color(kb_ta_, col(kText), 0);
    lv_obj_set_style_text_font(kb_ta_, &font_ui_14, 0);

    kb_widget_ = lv_keyboard_create(kb_view_);
    lv_obj_set_size(kb_widget_, 268, 174);
    lv_obj_align(kb_widget_, LV_ALIGN_TOP_MID, 0, 84);
    lv_keyboard_set_textarea(kb_widget_, kb_ta_);
    lv_obj_set_style_bg_color(kb_widget_, col(kBg), 0);
    lv_obj_set_style_bg_color(kb_widget_, col(kSurface), LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb_widget_, col(kText), LV_PART_ITEMS);
    lv_obj_set_style_radius(kb_widget_, 8, LV_PART_ITEMS);

    lv_obj_add_event_cb(kb_widget_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        if (code == LV_EVENT_READY) {
            const char *txt = self->kb_ta_ ? lv_textarea_get_text(self->kb_ta_) : "";
            std::string kw = txt ? std::string(txt) : std::string();
            if (!kw.empty()) {
                self->search_query_ = kw;
                self->start_online_search(kw);
            } else {
                self->set_view(View::HandwritingSearch);
            }
        } else if (code == LV_EVENT_CANCEL) {
            self->set_view(View::HandwritingSearch);
        }
    }, LV_EVENT_ALL, this);

    lv_obj_add_flag(kb_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenMusic::build_local_list_view()
{
    /* Local playlist is now integrated directly into the Left-Swipe Extension View's
     * Playlist tab (with solid accent fill for the currently playing track). */
    local_view_ = nullptr;
}

void ScreenMusic::destroy_ui()
{
    eq_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = player_view_ = ext_view_ = hw_view_ = res_view_ = kb_view_ = local_view_ = vol_overlay_ = nullptr;
    prev_btn_ = next_btn_ = player_dot0_ = player_dot1_ = nullptr;
    ext_seg_ = ext_vol_pct_ = ext_vol_slider_ = ext_vol_minus_ = ext_vol_plus_ = nullptr;
    ext_search_res_btn_ = ext_search_res_lbl_ = ext_dot0_ = ext_dot1_ = nullptr;
    for (int i = 0; i < 3; ++i) ext_tab_btns_[i] = ext_panes_[i] = nullptr;
    dl_badge_ = dl_badge_label_ = nullptr;
    hdr_title_ = seg_wrap_ = tab_watch_ = tab_bt_ = nullptr;
    title_label_ = artist_label_ = progress_bar_ = elapsed_label_ = duration_label_ = nullptr;
    play_btn_ = play_btn_label_ = vol_btn_label_ = act1_btn_ = act1_label_ = act2_btn_ = act2_label_ = nullptr;
    vol_slider_ = vol_popup_label_ = nullptr;
    hw_query_label_ = hw_hint_label_ = hw_pad_img_ = nullptr;
    for (int i = 0; i < 5; ++i) {
        hw_cand_btns_[i] = hw_cand_labels_[i] = nullptr;
    }
    res_title_label_ = res_artist_label_ = res_status_label_ = res_play_btn_ = res_dl_btn_ = res_dl_label_ = nullptr;
    kb_ta_ = kb_widget_ = local_list_ = local_count_label_ = nullptr;
}

void ScreenMusic::ensure_hw_canvas()
{
    if (hw_buf_ != nullptr) {
        return;
    }
    hw_buf_ = static_cast<uint16_t *>(
        heap_caps_malloc(kHwW * kHwH * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!hw_buf_) return;

    memset(&hw_dsc_, 0, sizeof(hw_dsc_));
    hw_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    hw_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    hw_dsc_.header.w = kHwW;
    hw_dsc_.header.h = kHwH;
    hw_dsc_.header.stride = kHwW * 2;
    hw_dsc_.data_size = kHwW * kHwH * 2;
    hw_dsc_.data = reinterpret_cast<const uint8_t *>(hw_buf_);
    if (hw_pad_img_) {
        lv_image_set_src(hw_pad_img_, &hw_dsc_);
    }
    clear_hw_pad();
}

void ScreenMusic::clear_hw_pad()
{
    hw_strokes_.clear();
    hw_pen_down_ = false;
    hw_auto_commit_pending_ = false;
    if (hw_recog_timer_) {
        lv_timer_pause(hw_recog_timer_);
    }
    if (!hw_buf_) return;

    /* Fill #131317 (RGB565 = 0x1082) + subtle cross-hair dashed guide (0x2124) */
    constexpr uint16_t kBg565 = 0x1082;
    constexpr uint16_t kGrid565 = 0x2124;
    for (int y = 0; y < kHwH; ++y) {
        uint16_t *row = hw_buf_ + y * kHwW;
        for (int x = 0; x < kHwW; ++x) {
            row[x] = kBg565;
        }
    }
    const int mid_y = kHwH / 2;
    const int mid_x = kHwW / 2;
    for (int x = 12; x < kHwW - 12; x += 6) {
        hw_buf_[mid_y * kHwW + x] = kGrid565;
        hw_buf_[mid_y * kHwW + x + 1] = kGrid565;
    }
    for (int y = 12; y < kHwH - 12; y += 6) {
        hw_buf_[y * kHwW + mid_x] = kGrid565;
        hw_buf_[(y + 1) * kHwW + mid_x] = kGrid565;
    }
    if (hw_pad_img_) {
        lv_obj_invalidate(hw_pad_img_);
    }
}

void ScreenMusic::draw_hw_line(int x0, int y0, int x1, int y1)
{
    if (!hw_buf_) return;
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (true) {
        /* 3x3 crisp white brush */
        for (int oy = -1; oy <= 1; ++oy) {
            const int py = y0 + oy;
            if (py < 0 || py >= kHwH) continue;
            for (int ox = -1; ox <= 1; ++ox) {
                const int px = x0 + ox;
                if (px < 0 || px >= kHwW) continue;
                hw_buf_[py * kHwW + px] = 0xFFFF;
            }
        }
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    if (hw_pad_img_) {
        lv_obj_invalidate(hw_pad_img_);
    }
}

void ScreenMusic::schedule_hw_recognize()
{
    if (hw_recog_timer_ == nullptr) {
        hw_recog_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenMusic *>(lv_timer_get_user_data(t));
            lv_timer_pause(t);
            if (self && self->is_active_.load(std::memory_order_acquire) &&
                !self->hw_pen_down_ && !self->hw_strokes_.empty()) {
                self->run_hw_recognize();
            }
        }, 550, this);
    }
    lv_timer_reset(hw_recog_timer_);
    lv_timer_resume(hw_recog_timer_);
}

void ScreenMusic::run_hw_recognize()
{
    if (hw_strokes_.empty() || hw_recognizing_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (hw_hint_label_) {
        lv_label_set_text(hw_hint_label_, "识别中...");
        lv_obj_remove_flag(hw_hint_label_, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 5; ++i) {
        if (hw_cand_btns_[i]) lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }

    struct HwArgs {
        ScreenMusic *self;
        std::vector<Stroke> strokes;
    };
    auto *args = new HwArgs{this, hw_strokes_};
    static const auto recognize = [](void *param) {
        std::unique_ptr<HwArgs> a(static_cast<HwArgs *>(param));
        /* Build Google Input Tools HWR JSON payload */
        std::string json = "{\"options\":\"enable_pre_space\",\"requests\":[{\"writing_guide\":{\"writing_area_width\":244,\"writing_area_height\":136},\"ink\":[";
        for (size_t si = 0; si < a->strokes.size(); ++si) {
            if (si > 0) json.push_back(',');
            std::string xs = "[", ys = "[";
            const auto &st = a->strokes[si];
            for (size_t pi = 0; pi < st.size(); ++pi) {
                if (pi > 0) { xs.push_back(','); ys.push_back(','); }
                char nb[16];
                snprintf(nb, sizeof(nb), "%d", static_cast<int>(st[pi].first));
                xs.append(nb);
                snprintf(nb, sizeof(nb), "%d", static_cast<int>(st[pi].second));
                ys.append(nb);
            }
            xs.push_back(']');
            ys.push_back(']');
            json += "[" + xs + "," + ys + ",[]]";
        }
        json += "],\"language\":\"zh_CN\"}]}";

        std::vector<std::string> cands;
        esp_http_client_config_t cfg = {};
        cfg.url = "https://inputtools.google.com/request?ime=handwriting&app=mobilesearch&cs=1&oe=UTF-8";
        cfg.method = HTTP_METHOD_POST;
        cfg.timeout_ms = 2800;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.buffer_size = 2048;
        cfg.buffer_size_tx = 2048;

        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client != nullptr) {
            esp_http_client_set_header(client, "Content-Type", "application/json");
            if (esp_http_client_open(client, static_cast<int>(json.size())) == ESP_OK) {
                esp_http_client_write(client, json.data(), static_cast<int>(json.size()));
                esp_http_client_fetch_headers(client);
                if (esp_http_client_get_status_code(client) == 200) {
                    std::string resp;
                    cJSON *root = read_music_response(client, resp, 4096)
                                  ? cJSON_ParseWithOpts(resp.c_str(), nullptr, true) : nullptr;
                    if (root) {
                        const cJSON *st = cJSON_GetArrayItem(root, 0);
                        const cJSON *arr1 = cJSON_GetArrayItem(root, 1);
                        const cJSON *item0 = arr1 ? cJSON_GetArrayItem(arr1, 0) : nullptr;
                        const cJSON *list = item0 ? cJSON_GetArrayItem(item0, 1) : nullptr;
                        if (cJSON_IsString(st) && strcmp(st->valuestring, "SUCCESS") == 0 && cJSON_IsArray(list)) {
                            const int cnt = cJSON_GetArraySize(list);
                            for (int i = 0; i < cnt && cands.size() < 5; ++i) {
                                const cJSON *ci = cJSON_GetArrayItem(list, i);
                                if (cJSON_IsString(ci) && ci->valuestring[0]) {
                                    const std::string clean = watch_ui::sanitize_text(ci->valuestring, &font_ui_14);
                                    if (!clean.empty()) {
                                        cands.push_back(clean);
                                    }
                                }
                            }
                        }
                        cJSON_Delete(root);
                    }
                }
                esp_http_client_close(client);
            }
            esp_http_client_cleanup(client);
        }

        if (cands.empty()) {
            cands = offline_stroke_fallback(a->strokes);
        }

        ScreenMusic *self = a->self;
        self->hw_recognizing_.store(false, std::memory_order_release);
        Display::get_instance().send_display_task([self, cands]() {
            self->apply_hw_candidates(cands);
        });
    };
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        [](void *param) {
            recognize(param);
            vTaskDeleteWithCaps(nullptr);
        },
        "hw_recog", 6144, args, 4, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        delete args;
        hw_recognizing_.store(false, std::memory_order_release);
        apply_hw_candidates(offline_stroke_fallback(hw_strokes_));
    }
}

void ScreenMusic::apply_hw_candidates(const std::vector<std::string> &cands)
{
    hw_auto_commit_pending_ = !cands.empty();
    if (hw_hint_label_) {
        if (cands.empty()) {
            lv_label_set_text(hw_hint_label_, "在下方手写区域写字");
            lv_obj_remove_flag(hw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(hw_hint_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    for (int i = 0; i < 5; ++i) {
        if (i < static_cast<int>(cands.size()) && !cands[i].empty()) {
            hw_candidates_[i] = cands[i];
            if (hw_cand_labels_[i]) lv_label_set_text(hw_cand_labels_[i], cands[i].c_str());
            if (hw_cand_btns_[i]) {
                lv_obj_set_style_bg_color(hw_cand_btns_[i], col(i == 0 ? kBlue : kSurface), 0);
                lv_obj_remove_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            hw_candidates_[i].clear();
            if (hw_cand_btns_[i]) lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenMusic::append_query_text(const std::string &utf8)
{
    search_query_ += utf8;
    update_search_ui();
}

void ScreenMusic::pop_query_utf8()
{
    while (!search_query_.empty()) {
        const uint8_t b = static_cast<uint8_t>(search_query_.back());
        search_query_.pop_back();
        if ((b & 0xC0) != 0x80) break;
    }
    update_search_ui();
}

void ScreenMusic::update_search_ui()
{
    if (!hw_query_label_) return;
    if (search_query_.empty()) {
        lv_label_set_text(hw_query_label_, "手写输入歌名");
        lv_obj_set_style_text_color(hw_query_label_, col(kSub), 0);
    } else {
        const std::string clean = watch_ui::sanitize_text(search_query_, &font_ui_14);
        lv_label_set_text(hw_query_label_, clean.c_str());
        lv_obj_set_style_text_color(hw_query_label_, col(kWhite), 0);
    }
}

void ScreenMusic::set_vol_popup(bool open)
{
    vol_popup_open_ = open;
    if (!vol_overlay_) return;
    if (open) {
        if (vol_slider_) lv_slider_set_value(vol_slider_, volume_, LV_ANIM_OFF);
        if (vol_popup_label_) {
            char buf[24];
            snprintf(buf, sizeof(buf), "音量 %d%%", volume_);
            lv_label_set_text(vol_popup_label_, buf);
        }
        lv_obj_remove_flag(vol_overlay_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(vol_overlay_);
    } else {
        lv_obj_add_flag(vol_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenMusic::set_mode(Mode m, bool user_initiated)
{
    (void)user_initiated;
    if (m == Mode::Bluetooth && !bt_connected_) {
        m = Mode::Watch;
    }
    mode_ = m;
    update_ui();
}

void ScreenMusic::set_view(View v)
{
    if (v == View::LocalList) {
        v = View::Extension;
        ext_tab_ = ExtTab::Playlist;
    }
    view_ = v;
    auto show = [](lv_obj_t *o, bool on) {
        if (!o) return;
        if (on) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    show(player_view_, v == View::Player);
    show(ext_view_, v == View::Extension);
    show(hw_view_, v == View::HandwritingSearch);
    show(res_view_, v == View::SearchResult);
    show(kb_view_, v == View::KeyboardFallback);

    if (v != View::Player) {
        eq_.stop();
    }
    if (v == View::HandwritingSearch) {
        ensure_hw_canvas();
        update_search_ui();
    } else if (v == View::SearchResult) {
        update_result_ui();
    } else if (v == View::KeyboardFallback) {
        if (kb_ta_) lv_textarea_set_text(kb_ta_, search_query_.c_str());
    } else if (v == View::Extension) {
        set_ext_tab(ext_tab_);
    } else if (v == View::Player) {
        update_ui();
    }
    update_dl_badge();
}

void ScreenMusic::scan_tracks()
{
    const auto generation = track_scan_request_;
    const uint32_t request = ++*generation;
    Display::get_instance().send_storage_task([this, generation, request]() {
        if (generation->load() != request) return;
        const auto scanned = media::MusicSession::get_instance().scan_local_tracks(48);
        if (generation->load() != request) return;
        std::vector<Track> tracks;
        tracks.reserve(scanned.size());
        for (const auto &item : scanned) {
            tracks.push_back({item.track_id, item.title, item.url, item.source_label});
        }

        Display::get_instance().send_display_task([this, generation, request, tracks = std::move(tracks)]() mutable {
            if (generation->load() != request) return;
            const std::string selected = current_idx_ >= 0 && current_idx_ < static_cast<int>(tracks_.size())
                                         ? tracks_[current_idx_].url : std::string{};
            tracks_ = std::move(tracks);
            const auto match = std::find_if(tracks_.begin(), tracks_.end(), [&](const Track &track) {
                return track.url == selected;
            });
            current_idx_ = match == tracks_.end() ? 0 : static_cast<int>(match - tracks_.begin());
            if (view_ == View::Extension && ext_tab_ == ExtTab::Playlist) {
                rebuild_local_list();
            }
            update_ui();
        });
    });
}

void ScreenMusic::rebuild_local_list()
{
    if (!local_list_) return;
    lv_obj_clean(local_list_);
    const auto &th = watch_ui::theme();
    if (local_count_label_) {
        char cbuf[32];
        snprintf(cbuf, sizeof(cbuf), "%d 首曲目", static_cast<int>(tracks_.size()));
        lv_label_set_text(local_count_label_, cbuf);
        lv_obj_set_style_text_color(local_count_label_, col(th.text_sub), 0);
    }

    for (int i = 0; i < static_cast<int>(tracks_.size()); ++i) {
        const auto &t = tracks_[i];
        const bool is_cur = (play_state_ != 0 && !playing_is_online_ && i == current_idx_);
        lv_obj_t *row = lv_obj_create(local_list_);
        lv_obj_remove_style_all(row);
        if (is_cur) {
            /* Per user request: currently playing item is a SOLID filled accent card, NOT hollow outline! */
            watch_ui::apply_solid_accent_card(row, false, 16);
        } else {
            watch_ui::apply_theme_card(row, false, 16);
            watch_ui::apply_theme_press(row);
        }
        lv_obj_set_size(row, 236, 52);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        const uint32_t fg_main = is_cur ? th.accent_fg : th.text;
        const uint32_t fg_sub  = is_cur ? th.accent_fg : th.text_sub;

        lv_obj_t *ttl = lv_label_create(row);
        lv_obj_set_style_text_font(ttl, &font_ui_14, 0);
        lv_obj_set_style_text_color(ttl, col(fg_main), 0);
        lv_obj_set_width(ttl, 174);
        lv_label_set_long_mode(ttl, LV_LABEL_LONG_DOT);
        const std::string clean = watch_ui::sanitize_text(t.title, &font_ui_14);
        lv_label_set_text(ttl, clean.empty() ? "歌曲" : clean.c_str());
        lv_obj_align(ttl, LV_ALIGN_LEFT_MID, 14, -8);

        lv_obj_t *src = lv_label_create(row);
        lv_obj_set_style_text_font(src, &font_ui_14, 0);
        lv_obj_set_style_text_color(src, col(fg_sub), 0);
        lv_obj_set_style_text_opa(src, is_cur ? LV_OPA_80 : LV_OPA_COVER, 0);
        lv_label_set_text(src, is_cur ? (play_state_ == 1 ? "正在播放" : "已暂停") : t.source.c_str());
        lv_obj_align(src, LV_ALIGN_LEFT_MID, 14, 10);

        lv_obj_t *ico = lv_label_create(row);
        lv_obj_set_style_text_font(ico, &font_icons, 0);
        lv_obj_set_style_text_color(ico, col(fg_main), 0);
        lv_label_set_text(ico, is_cur ? WI_SOUND : WI_PLAY);
        lv_obj_align(ico, LV_ALIGN_RIGHT_MID, -14, 0);

        lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(row, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
            auto *obj = static_cast<lv_obj_t *>(lv_event_get_target(e));
            if (!self || !obj) return;
            const int idx = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
            if (idx >= 0 && idx < static_cast<int>(self->tracks_.size())) {
                self->current_idx_ = idx;
                self->mode_ = Mode::Watch;
                self->set_view(View::Player);
                self->play_current_local();
            }
        }, LV_EVENT_SHORT_CLICKED, this);
    }
}

void ScreenMusic::refresh_bt_state()
{
    if (!BtSpeakerHelper::is_available()) {
        bt_connected_ = false;
        bt_playing_ = false;
        update_ui();
        return;
    }
    BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::GetState,
    [this](service::FunctionResult && res) {
        bool connected = false;
        bool playing = false;
        std::string peer, title, artist, album;
        uint32_t duration_ms = 0;
        uint32_t position_ms = 0;
        int64_t time_us = 0;
        if (res.success && res.has_data()) {
            BtSpeakerHelper::State st{};
            if (BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::object>(), st)) {
                connected = st.is_connected;
                playing = st.is_music_active || (st.playback_status == BtSpeakerHelper::PlaybackStatus::Playing);
                if (st.connection.has_value()) {
                    peer = !st.connection->name.empty() ? st.connection->name : st.connection->address;
                }
                title = st.metadata.title;
                artist = st.metadata.artist;
                album = st.metadata.album;
                duration_ms = st.metadata.duration_ms;
                position_ms = st.metadata.position_ms;
                time_us = st.metadata.position_time_us;
            }
        }
        Display::get_instance().send_display_task([this, connected, playing, peer, title, artist, album, duration_ms, position_ms, time_us]() {
            if (!is_active_.load(std::memory_order_acquire)) return;
            const bool track_changed = (title != bt_title_) || (duration_ms != bt_duration_ms_);
            if (mode_ == Mode::Bluetooth && playing != bt_playing_) toggle_guard_until_us_ = 0;
            bt_connected_ = connected;
            bt_playing_ = playing;
            bt_peer_ = peer;
            bt_title_ = title;
            bt_artist_ = artist;
            bt_album_ = album;
            bt_duration_ms_ = duration_ms;
            if (!connected && mode_ == Mode::Bluetooth) {
                mode_ = Mode::Watch;
            }
            sync_bt_position(position_ms, time_us, track_changed || !connected);
            update_ui();
        });
    });
}

void ScreenMusic::sync_bt_position(uint32_t position_ms, int64_t time_us, bool reset)
{
    if (time_us > 0 && time_us >= bt_position_time_us_) {
        if (time_us != bt_position_time_us_ || reset) {
            bt_elapsed_tick_us_ = esp_timer_get_time();
            const auto age_us = bt_elapsed_tick_us_ - time_us;
            const int64_t age_ms = bt_playing_ && age_us > 0 && age_us < 3000000 ? age_us / 1000 : 0;
            elapsed_ms_ = std::min<int64_t>(position_ms + age_ms, bt_duration_ms_ ? bt_duration_ms_ : UINT32_MAX);
            bt_position_time_us_ = time_us;
        }
    } else if (reset && time_us == 0) {
        bt_position_time_us_ = 0;
        elapsed_ms_ = 0;
    }
}

void ScreenMusic::play_current_local()
{
    if (tracks_.empty() || !AudioPlaybackHelper::is_running()) return;
    media::MusicSession::get_instance().note_user_action();
    if (bt_connected_ && bt_playing_ && BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
    }
    media::MusicDownloader::get_instance().set_stream_boost(false);
    const auto &t = tracks_[current_idx_];
    media::TrackItem item{};
    item.track_id = t.track_id;
    item.title = t.title;
    item.artist = t.source;
    item.source_label = t.source;
    item.source = media::MusicSource::Local;
    item.url = t.url;
    item.local_url = t.url;
    item.downloaded = true;
    media::MusicSession::get_instance().note_watch_track_selected(item, t.url);

    AudioHelper::PlayUrlConfig cfg{};
    cfg.interrupt = true;
    AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::Play, t.url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
    mode_ = Mode::Watch;
    playing_is_online_ = false;
    playback_uses_network_ = false;
    buffering_ = false;
    buffer_percent_ = 0;
    update_ui();
}

void ScreenMusic::play_online_result()
{
    if (!search_result_.valid || search_result_.url.empty() || !AudioPlaybackHelper::is_running()) {
        return;
    }
    media::MusicSession::get_instance().note_user_action();
    if (bt_connected_ && bt_playing_ && BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
    }
    online_playing_ = search_result_;
    mode_ = Mode::Watch;
    playing_is_online_ = true;

    /* If this song has already been downloaded to SD card, play the local SD file directly
       for 0ms startup and 0 network jitter; otherwise enable WIFI_PS_NONE stream boost! */
    std::string play_url = media::MusicDownloader::get_instance().find_downloaded_url(
                               online_playing_.name, online_playing_.url);
    playback_uses_network_ = play_url.empty();
    if (playback_uses_network_) {
        play_url = online_playing_.url;
    }
    requested_online_url_ = play_url;
    buffering_ = playback_uses_network_;
    buffer_percent_ = 0;
    media::MusicDownloader::get_instance().set_stream_boost(playback_uses_network_);

    media::TrackItem item{};
    item.track_id = online_playing_.track_id;
    item.title = online_playing_.name;
    item.artist = online_playing_.artist;
    item.album = online_playing_.album;
    item.source_label = "在线曲库";
    item.source = media::MusicSource::Online;
    item.url = online_playing_.url;
    item.local_url = playback_uses_network_ ? std::string{} : play_url;
    item.downloaded = !playback_uses_network_;
    media::MusicSession::get_instance().note_watch_track_selected(item, play_url);

    AudioHelper::PlayUrlConfig cfg{};
    cfg.interrupt = true;
    AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
    set_view(View::Player);
}

void ScreenMusic::start_online_search(const std::string &keyword)
{
    if (keyword.empty() || searching_.load(std::memory_order_acquire)) {
        return;
    }
    search_query_ = keyword;
    search_result_ = OnlineResult{};
    if (!media::MusicSession::get_instance().has_online_api_key()) {
        search_status_ = "未配置在线音乐";
        set_view(View::SearchResult);
        return;
    }
    const uint32_t request_id = ++search_request_id_;
    searching_.store(true, std::memory_order_release);
    search_status_ = "正在搜索...";
    set_view(View::SearchResult);

    struct SearchArgs {
        ScreenMusic *self;
        std::string kw;
        uint32_t request_id;
    };
    auto *args = new (std::nothrow) SearchArgs{this, keyword, request_id};
    if (args == nullptr) {
        searching_.store(false, std::memory_order_release);
        search_status_ = "搜索失败";
        update_result_ui();
        return;
    }
    static const auto search = [](void *param) {
        std::unique_ptr<SearchArgs> a(static_cast<SearchArgs *>(param));
        const auto sr = media::MusicSession::get_instance().search_sync(a->kw, "online");
        OnlineResult res{};
        std::string msg = sr.error;
        if (sr.ok && !sr.candidates.empty()) {
            const auto &c = sr.candidates.front();
            res.valid = true;
            res.track_id = c.track_id;
            res.name = c.title;
            res.artist = c.artist;
            res.album = c.album;
            res.url = c.url;
            msg.clear();
        } else if (msg.empty()) {
            msg = "未找到歌曲";
        }

        ScreenMusic *self = a->self;
        self->searching_.store(false, std::memory_order_release);
        Display::get_instance().send_display_task([self, id = a->request_id, res = std::move(res), msg = std::move(msg)]() mutable {
            if (self->search_request_id_ != id || self->view_ != View::SearchResult ||
                !self->is_active_.load(std::memory_order_acquire)) {
                return;
            }
            self->search_result_ = std::move(res);
            self->search_status_ = std::move(msg);
            self->update_result_ui();
            self->update_ui();
        });
    };
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        [](void *param) {
            search(param);
            vTaskDeleteWithCaps(nullptr);
        },
        "online_search", 6144, args, 4, nullptr, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        delete args;
        searching_.store(false, std::memory_order_release);
        search_status_ = "搜索失败";
        update_result_ui();
    }
}

void ScreenMusic::toggle_online_download()
{
    const OnlineResult &target = (view_ == View::SearchResult || !online_playing_.valid)
                                 ? search_result_
                                 : online_playing_;
    if (!target.valid || target.url.empty()) {
        set_view(View::HandwritingSearch);
        return;
    }
    last_dl_done_seen_ = false;
    media::MusicDownloader::get_instance().toggle_or_start(target.name, target.url);
    update_result_ui();
    update_ui();
}

void ScreenMusic::toggle_play_pause()
{
    const int64_t now_us = esp_timer_get_time();
    if ((mode_ == Mode::Watch && toggle_deadline_us_ != 0) || now_us < toggle_guard_until_us_) {
        return;
    }
    toggle_guard_until_us_ = now_us + 320000LL;
    media::MusicSession::get_instance().note_user_action();

    if (mode_ == Mode::Bluetooth) {
        if (!bt_connected_ || !BtSpeakerHelper::is_available()) return;
        const auto command = bt_playing_ ? BtSpeakerHelper::FunctionId::Pause : BtSpeakerHelper::FunctionId::Resume;
        if (BtSpeakerHelper::call_function_async(command)) {
            // Wait for remote playback state, with the same fallback interval as AVRCP status polling.
            toggle_guard_until_us_ = now_us + 3000000LL;
        }
        return;
    }

    if (play_state_ == 1 || play_state_ == 2) {
        const auto command = play_state_ == 1 ? AudioPlaybackHelper::FunctionId::Pause
                                             : AudioPlaybackHelper::FunctionId::Resume;
        // GMF allows five seconds for the command, plus time for the UI status poll.
        toggle_deadline_us_ = now_us + 6000000LL;
        const auto generation = ++playback_poll_generation_;
        toggle_pending_ack_.store(generation, std::memory_order_release);
        const bool ok = AudioPlaybackHelper::call_function_async(
            command, [this, generation](service::FunctionResult &&result) {
                auto pending = generation;
                if (!toggle_pending_ack_.compare_exchange_strong(pending, 0)) return;
                if (!result.success) ESP_LOGW(TAG, "Playback toggle failed");
                Display::get_instance().send_display_task([this, generation] {
                    if (generation == playback_poll_generation_) refresh_playback_status(true);
                });
            });
        if (!ok) {
            toggle_pending_ack_.store(0, std::memory_order_release);
            toggle_deadline_us_ = 0;
        }
        return;
    }

    /* Idle: start current track immediately without double-hop status query */
    if (playing_is_online_ && online_playing_.valid) {
        search_result_ = online_playing_;
        play_online_result();
    } else if (!tracks_.empty()) {
        play_current_local();
    } else {
        set_view(View::HandwritingSearch);
    }
}

void ScreenMusic::stop_playback()
{
    media::MusicSession::get_instance().note_user_action();
    if (mode_ == Mode::Bluetooth && bt_connected_ && BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
        bt_playing_ = false;
        update_ui();
        return;
    }
    media::MusicDownloader::get_instance().set_stream_boost(false);
    if (AudioPlaybackHelper::is_running()) {
        AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::Stop);
    }
    play_state_ = 0;
    elapsed_ms_ = 0;
    sync_emote_music_banner();
    update_ui();
}

void ScreenMusic::step_track(int delta)
{
    if (mode_ == Mode::Bluetooth) {
        if (bt_connected_ && BtSpeakerHelper::is_available()) {
            BtSpeakerHelper::call_function_async(
                (delta > 0) ? BtSpeakerHelper::FunctionId::Next : BtSpeakerHelper::FunctionId::Previous);
            refresh_bt_state();
        }
        return;
    }
    if (tracks_.empty()) {
        set_view(View::HandwritingSearch);
        return;
    }
    /* Online track: step through the local SD / built-in playlist seamlessly. */
    const int n = static_cast<int>(tracks_.size());
    current_idx_ = (current_idx_ + delta + n) % n;
    playing_is_online_ = false;
    if (play_state_ != 0) {
        play_current_local();
    } else {
        update_ui();
    }
}

void ScreenMusic::set_volume_direct(int val, bool finished)
{
    volume_ = std::clamp(val, 0, 100);
    if (vol_popup_label_) {
        char buf[24];
        snprintf(buf, sizeof(buf), "音量 %d%%", volume_);
        lv_label_set_text(vol_popup_label_, buf);
    }
    if (ext_vol_pct_) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d%%", volume_);
        lv_label_set_text(ext_vol_pct_, buf);
    }
    const int64_t now = esp_timer_get_time();
    if (finished || now - last_volume_update_us_ >= 45000) {
        last_volume_update_us_ = now;
        GeneralServices::get_instance().set_user_volume(volume_);
    }
}

void ScreenMusic::refresh_playback_status(bool state_changed)
{
    if (state_changed) playback_refresh_requested_.store(false);
    if (toggle_deadline_us_ != 0) {
        if (esp_timer_get_time() >= toggle_deadline_us_) {
            ESP_LOGW(TAG, "Playback toggle status timed out");
            toggle_deadline_us_ = 0;
            toggle_pending_ack_.store(0, std::memory_order_release);
            ++playback_poll_generation_;
        } else if (toggle_pending_ack_.load(std::memory_order_acquire) != 0) {
            return;
        }
    }
    const auto now = esp_timer_get_time();
    if (now < playback_poll_deadline_us_ && !state_changed) return;
    const auto generation = playback_poll_generation_;
    const auto poll_id = ++playback_poll_id_;
    playback_poll_deadline_us_ = now + 1000000LL;
    const bool queued = GeneralServices::get_playback_status(
        [this, state_changed, generation, poll_id](const GeneralServices::PlaybackStatus &status) {
        if (poll_id != playback_poll_id_ || generation != playback_poll_generation_) return;
        playback_poll_deadline_us_ = 0;
        toggle_deadline_us_ = 0;
        auto &session = media::MusicSession::get_instance();
        session.note_watch_playback(status.url, status.state, status.elapsed_ms,
                                    status.url == playback_url_ ? local_duration_ms_ : 0);
        const auto snap = session.snapshot(false);

        const bool track_changed = status.url != playback_url_;
        const int state = status.state == "Playing" ? 1 : status.state == "Paused" ? 2 : 0;
        const bool starting = status.state == "Starting";
        const bool buf_changed = (buffering_ != snap.buffering) || (snap.buffering && buffer_percent_ != snap.buffer_percent);
        buffering_ = snap.buffering;
        buffer_percent_ = snap.buffer_percent;
        const bool controls_changed = track_changed || play_state_ != state || state_changed || buf_changed;
        if (controls_changed) {
            if (!status.url.empty() && snap.source == media::MusicSource::Online && !snap.title.empty() &&
                    (snap.play_url == status.url || snap.url == status.url)) {
                online_playing_.valid = true;
                online_playing_.track_id = snap.track_id;
                online_playing_.name = snap.title;
                online_playing_.artist = snap.artist;
                online_playing_.album = snap.album;
                online_playing_.url = snap.url;
                requested_online_url_ = status.url;
                playing_is_online_ = true;
            } else {
                playing_is_online_ = !status.url.empty() && status.url == requested_online_url_;
            }
            if (!playing_is_online_) {
                const auto it = std::find_if(tracks_.begin(), tracks_.end(), [&](const auto &track) {
                    return track.url == status.url;
                });
                if (it != tracks_.end()) current_idx_ = static_cast<int>(it - tracks_.begin());
            }
        }
        if (track_changed) {
            playback_url_ = status.url;
            local_duration_ms_ = 0;
            GeneralServices::get_instance().read_track_duration(status.url, [this, url = status.url](uint32_t length) {
                if (playback_url_ == url) {
                    local_duration_ms_ = length;
                    if (is_active_.load(std::memory_order_acquire) && view_ == View::Player) update_playback_progress();
                }
            });
        }
        play_state_ = state;
        if (local_duration_ms_ == 0 && status.stream_bytes > 0 && state != 0) {
            /* Fallback duration estimate for HTTP MP3 streams (128 kbps ≈ 16 KB/s) so online tracks are seekable. */
            local_duration_ms_ = static_cast<uint32_t>(
                std::min<uint64_t>(3600000ULL, (status.stream_bytes * 8ULL) / 128ULL));
        }
        if (!progress_dragging_ && esp_timer_get_time() >= seek_guard_until_us_) {
            local_elapsed_ms_ = status.elapsed_ms;
        }
        if (controls_changed) {
            const bool network = status.url.starts_with("http://") || status.url.starts_with("https://");
            playback_uses_network_ = network && (state != 0 || starting);
            media::MusicDownloader::get_instance().set_stream_boost(network && (state == 1 || starting));
            sync_emote_music_banner();
        }
        if (is_active_.load(std::memory_order_acquire) && view_ == View::Player && mode_ == Mode::Watch) {
            if (controls_changed) update_ui();
            else update_playback_progress();
        }
    });
    if (!queued) playback_poll_deadline_us_ = 0;
}

void ScreenMusic::sync_emote_music_banner()
{
    std::string title;
    const bool playing = play_state_ == 1;
    if (playing || play_state_ == 2) {
        if (playing_is_online_ && online_playing_.valid && !online_playing_.name.empty()) {
            title = online_playing_.name;
        } else if (const auto snap = media::MusicSession::get_instance().snapshot(false); !snap.title.empty()) {
            title = snap.title;
        } else if (!playback_url_.empty() && playback_url_.starts_with("file://")) {
            title = strip_audio_ext(playback_url_.substr(playback_url_.find_last_of('/') + 1));
        } else if (!tracks_.empty() && current_idx_ < static_cast<int>(tracks_.size())) {
            title = tracks_[current_idx_].title;
        }
    }
    ai_agents_set_local_music_status(playing, play_state_ == 2, title, playback_url_);
}

void ScreenMusic::update_dl_badge()
{
    if (dl_badge_ == nullptr || dl_badge_label_ == nullptr) {
        return;
    }
    auto raise = [this]() {
        if (!vol_popup_open_) {
            lv_obj_move_foreground(dl_badge_);
        }
    };
    const auto dl = media::MusicDownloader::get_instance().status();
    switch (dl.state) {
    case media::DownloadState::Downloading: {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d%%", dl.percent);
        lv_label_set_text(dl_badge_label_, buf);
        lv_obj_set_style_bg_color(dl_badge_, col(kBlue), 0);
        lv_obj_remove_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);
        raise();
        break;
    }
    case media::DownloadState::Paused: {
        char buf[24];
        snprintf(buf, sizeof(buf), "II %d%%", dl.percent);
        lv_label_set_text(dl_badge_label_, buf);
        lv_obj_set_style_bg_color(dl_badge_, col(kSurfHi), 0);
        lv_obj_remove_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);
        raise();
        break;
    }
    case media::DownloadState::Done: {
        lv_label_set_text(dl_badge_label_, "OK");
        lv_obj_set_style_bg_color(dl_badge_, col(kGreen), 0);
        lv_obj_remove_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);
        raise();
        if (dl_done_ts_us_ == 0) {
            dl_done_ts_us_ = esp_timer_get_time();
            scan_tracks();
        } else if (esp_timer_get_time() - dl_done_ts_us_ > 4000000) {
            lv_obj_add_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);
        }
        break;
    }
    case media::DownloadState::Error: {
        lv_label_set_text(dl_badge_label_, "!");
        lv_obj_set_style_bg_color(dl_badge_, col(watch_ui::C_CORAL), 0);
        lv_obj_remove_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);
        raise();
        break;
    }
    default:
        dl_done_ts_us_ = 0;
        lv_obj_add_flag(dl_badge_, LV_OBJ_FLAG_HIDDEN);
        break;
    }
}

void ScreenMusic::update_result_ui()
{
    if (!res_title_label_ || !res_artist_label_ || !res_status_label_) return;
    const bool can_select = !searching_.load() && search_result_.valid;
    lv_obj_set_flag(res_play_btn_, LV_OBJ_FLAG_HIDDEN, !can_select);
    lv_obj_set_flag(res_dl_btn_, LV_OBJ_FLAG_HIDDEN, !can_select);
    if (searching_.load()) {
        lv_label_set_text(res_title_label_, "正在搜索...");
        const std::string q = watch_ui::sanitize_text(search_query_, &font_ui_14);
        lv_label_set_text(res_artist_label_, q.c_str());
        lv_label_set_text(res_status_label_, "");
        return;
    }
    if (!search_result_.valid) {
        lv_label_set_text(res_title_label_, search_status_.empty() ? "未找到歌曲" : search_status_.c_str());
        lv_label_set_text(res_artist_label_, kJkApiKey[0] ? "请重写或更换关键词" : "");
        lv_label_set_text(res_status_label_, "");
        return;
    }

    const std::string clean_t = watch_ui::sanitize_text(search_result_.name, &font_ui_20);
    lv_label_set_text(res_title_label_, !clean_t.empty() ? clean_t.c_str() : "未知歌曲");

    const std::string clean_a = watch_ui::sanitize_text(search_result_.artist, &font_ui_14);
    lv_label_set_text(res_artist_label_, !clean_a.empty() ? clean_a.c_str() : "在线曲库");

    const auto dl = media::MusicDownloader::get_instance().status();
    const bool match_dl = !dl.url.empty() && dl.url == search_result_.url;
    const bool already_on_sd = !media::MusicDownloader::get_instance().find_downloaded_url(
                                   search_result_.name, search_result_.url).empty();

    if (match_dl && dl.state == media::DownloadState::Downloading) {
        char sbuf[48];
        snprintf(sbuf, sizeof(sbuf), "下载中 %d%% (%dKB/s)", dl.percent, dl.speed_kbps);
        lv_label_set_text(res_status_label_, sbuf);
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "暂停");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kBlue), 0);
    } else if (match_dl && dl.state == media::DownloadState::Paused) {
        char sbuf[48];
        snprintf(sbuf, sizeof(sbuf), "已暂停 (%d%%)", dl.percent);
        lv_label_set_text(res_status_label_, sbuf);
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "继续下载");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kSurfHi), 0);
    } else if ((match_dl && dl.state == media::DownloadState::Done) || already_on_sd) {
        lv_label_set_text(res_status_label_, "已保存在SD卡");
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "已下载");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kGreen), 0);
    } else if (match_dl && dl.state == media::DownloadState::Error) {
        lv_label_set_text(res_status_label_, dl.message.c_str());
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "重试下载");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kSurface), 0);
    } else {
        lv_label_set_text(res_status_label_, "退出页面也可后台下载");
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "下载");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kSurface), 0);
    }
}

void ScreenMusic::update_ui()
{
    /* Show a compact [本机 | 蓝牙] switcher ONLY when Bluetooth is actually connected.
       When disconnected the header stays perfectly clean (no tabs at all!). */
    if (seg_wrap_ != nullptr && hdr_title_ != nullptr) {
        if (bt_connected_) {
            lv_obj_add_flag(hdr_title_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(seg_wrap_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(hdr_title_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(seg_wrap_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (tab_bt_ != nullptr) {
        if (bt_connected_) lv_obj_remove_flag(tab_bt_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(tab_bt_, LV_OBJ_FLAG_HIDDEN);
    }
    if (!bt_connected_ && mode_ == Mode::Bluetooth) {
        mode_ = Mode::Watch;
    }

    auto style_tab = [](lv_obj_t *btn, bool active) {
        if (!btn) return;
        lv_obj_set_style_bg_color(btn, col(active ? kSurfHi : kSurface), 0);
        if (lv_obj_t *lbl = lv_obj_get_child(btn, 0); lbl != nullptr) {
            lv_obj_set_style_text_color(lbl, col(active ? kWhite : kSub), 0);
        }
    };
    style_tab(tab_bt_, mode_ == Mode::Bluetooth);
    style_tab(tab_watch_, mode_ == Mode::Watch);

    const bool playing = (mode_ == Mode::Bluetooth) ? (bt_connected_ && bt_playing_) : (play_state_ == 1);

    if (title_label_) {
        std::string raw_title;
        if (mode_ == Mode::Bluetooth) {
            raw_title = !bt_title_.empty() ? bt_title_ : "蓝牙音乐";
        } else if (playing_is_online_ && online_playing_.valid) {
            raw_title = online_playing_.name;
        } else if (play_state_ != 0 && playback_url_.starts_with("file://")) {
            raw_title = strip_audio_ext(playback_url_.substr(playback_url_.find_last_of('/') + 1));
        } else if (!playing_is_online_ && !tracks_.empty() && current_idx_ < static_cast<int>(tracks_.size())) {
            raw_title = tracks_[current_idx_].title;
        } else if (search_result_.valid) {
            raw_title = search_result_.name;
        } else {
            raw_title = "音乐";
        }
        const std::string clean = watch_ui::sanitize_text(raw_title, &font_ui_20);
        const char *shown = clean.empty() ? "音乐" : clean.c_str();
        if (strcmp(lv_label_get_text(title_label_), shown) != 0) lv_label_set_text(title_label_, shown);
    }

    if (artist_label_) {
        std::string raw_artist;
        if (mode_ == Mode::Bluetooth) {
            raw_artist = !bt_artist_.empty() ? bt_artist_ : (!bt_peer_.empty() ? bt_peer_ : "蓝牙连接");
        } else if (buffering_) {
            char bbuf[32];
            if (buffer_percent_ > 0) {
                snprintf(bbuf, sizeof(bbuf), "缓冲中 %d%%", buffer_percent_);
            } else {
                snprintf(bbuf, sizeof(bbuf), "缓冲中...");
            }
            raw_artist = bbuf;
        } else if (playing_is_online_ && online_playing_.valid) {
            raw_artist = !online_playing_.artist.empty() ? online_playing_.artist : "在线曲库";
        } else if (!playing_is_online_ && !tracks_.empty() && current_idx_ < static_cast<int>(tracks_.size())) {
            raw_artist = tracks_[current_idx_].source;
        } else if (search_result_.valid && !search_result_.artist.empty()) {
            raw_artist = search_result_.artist;
        } else {
            raw_artist = "左滑调节音量 · 搜歌 · 歌单";
        }
        const std::string clean = watch_ui::sanitize_text(raw_artist, &font_ui_14);
        const char *shown = clean.empty() ? "--" : clean.c_str();
        if (strcmp(lv_label_get_text(artist_label_), shown) != 0) lv_label_set_text(artist_label_, shown);
    }

    update_playback_progress();

    const char *play_icon = playing ? WI_PAUSE : WI_PLAY;
    if (play_btn_label_ && std::strcmp(lv_label_get_text(play_btn_label_), play_icon) != 0) {
        lv_label_set_text(play_btn_label_, play_icon);
    }
    if (is_active_.load(std::memory_order_acquire)) {
        if (view_ != View::Player || (!playing && !buffering_ &&
                (mode_ == Mode::Bluetooth ? !bt_connected_ : play_state_ == 0))) {
            eq_.stop();
        } else {
            eq_.set_playing(playing);
        }
    }
    if (ext_vol_slider_ && view_ == View::Extension && ext_tab_ == ExtTab::Volume) {
        lv_slider_set_value(ext_vol_slider_, volume_, LV_ANIM_OFF);
        if (ext_vol_pct_) {
            char vbuf[16];
            snprintf(vbuf, sizeof(vbuf), "%d%%", volume_);
            lv_label_set_text(ext_vol_pct_, vbuf);
        }
    }
    update_dl_badge();
}

void ScreenMusic::update_playback_progress()
{
    const bool bluetooth = mode_ == Mode::Bluetooth;
    const uint32_t elapsed = bluetooth ? elapsed_ms_ : local_elapsed_ms_;
    const uint32_t duration = bluetooth ? bt_duration_ms_ : local_duration_ms_;
    const bool seekable = !bluetooth && duration > 0 && play_state_ != 0;
    if (progress_bar_) {
        if (seekable != lv_obj_has_flag(progress_bar_, LV_OBJ_FLAG_CLICKABLE)) {
            if (seekable) lv_obj_add_flag(progress_bar_, LV_OBJ_FLAG_CLICKABLE);
            else lv_obj_remove_flag(progress_bar_, LV_OBJ_FLAG_CLICKABLE);
        }
        const auto knob_opa = seekable ? LV_OPA_COVER : LV_OPA_TRANSP;
        if (lv_obj_get_style_bg_opa(progress_bar_, LV_PART_KNOB) != knob_opa) {
            lv_obj_set_style_bg_opa(progress_bar_, knob_opa, LV_PART_KNOB);
        }
        if (!progress_dragging_) {
            lv_slider_set_value(progress_bar_, duration == 0 ? 0 :
                                static_cast<int32_t>((static_cast<uint64_t>(std::min(elapsed, duration)) * 1000) / duration),
                                LV_ANIM_OFF);
        }
    }
    if (progress_dragging_) {
        return;
    }
    const auto set_time = [](lv_obj_t *label, uint32_t milliseconds, bool known) {
        if (!label) return;
        char text[20];
        snprintf(text, sizeof(text), "%02lu:%02lu", static_cast<unsigned long>(milliseconds / 60000),
                 static_cast<unsigned long>(milliseconds / 1000 % 60));
        const char *value = known ? text : "--:--";
        if (strcmp(lv_label_get_text(label), value) != 0) lv_label_set_text(label, value);
    };
    set_time(elapsed_label_, elapsed, true);
    set_time(duration_label_, duration, duration != 0);
}

bool ScreenMusic::owns_drag_at(const lv_point_t &point) const
{
    if (progress_dragging_) return true;
    if (view_ == View::Player && mode_ == Mode::Watch && local_duration_ms_ > 0 && play_state_ != 0 && progress_bar_) {
        lv_area_t area{};
        lv_obj_get_coords(progress_bar_, &area);
        if (point.x >= area.x1 - 16 && point.x <= area.x2 + 16 &&
            point.y >= area.y1 - 20 && point.y <= area.y2 + 20) {
            return true;
        }
    }
    if (view_ == View::Extension && ext_tab_ == ExtTab::Volume && ext_vol_slider_) {
        lv_area_t area{};
        lv_obj_get_coords(ext_vol_slider_, &area);
        if (point.x >= area.x1 - 14 && point.x <= area.x2 + 14 &&
            point.y >= area.y1 - 16 && point.y <= area.y2 + 16) {
            return true;
        }
    }
    return (view_ == View::HandwritingSearch && hw_pad_img_ && lv_obj_hit_test(hw_pad_img_, &point)) ||
           (vol_popup_open_ && vol_slider_ && lv_obj_hit_test(vol_slider_, &point));
}

bool ScreenMusic::on_enter(const std::string &from_state, const std::string &)
{
    is_active_.store(true, std::memory_order_release);
    toggle_guard_until_us_ = 0;
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    scan_tracks();
    if (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote) && play_state_ == 1) {
        mode_ = Mode::Watch;
    } else if (bt_connected_ && bt_playing_) {
        mode_ = Mode::Bluetooth;
    } else if (mode_ == Mode::Bluetooth && !bt_connected_) {
        mode_ = Mode::Watch;
    }
    volume_ = GeneralServices::get_instance().user_volume(volume_);
    set_vol_popup(false);
    set_view(View::Player);
    apply_theme_styles();
    watch_ui::slide_in_x(panel_, 24, 150);
    lv_screen_load(root_);
    bt_position_time_us_ = 0;
    bt_position_query_us_ = 0;
    bt_elapsed_tick_us_ = esp_timer_get_time();
    refresh_bt_state();
    refresh_playback_status(true);
    update_ui();

    if (anim_timer_ == nullptr) {
        anim_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenMusic *>(lv_timer_get_user_data(t));
            if (!self || !self->is_active_.load(std::memory_order_acquire)) return;
#if CONFIG_BT_AVRCP_ENABLED
            if (self->mode_ == Mode::Bluetooth && self->view_ == View::Player && self->bt_connected_) {
                const int64_t now = esp_timer_get_time();
                if ((self->bt_position_query_us_ == 0 || now - self->bt_position_time_us_ >= 3000000) &&
                        now - self->bt_position_query_us_ >= 3000000) {
                    self->bt_position_query_us_ = now;
                    // Label 15 is reserved by the AVRCP controller for GetPlayStatus.
                    (void)esp_avrc_ct_send_get_play_status_cmd(15);
                }
            }
#endif
            if (self->mode_ == Mode::Bluetooth && self->bt_connected_ && self->bt_playing_) {
                const int64_t delta_ms = (esp_timer_get_time() - self->bt_elapsed_tick_us_) / 1000;
                self->elapsed_ms_ = std::min<int64_t>(self->elapsed_ms_ + delta_ms,
                                                      self->bt_duration_ms_ ? self->bt_duration_ms_ : UINT32_MAX);
            }
            self->bt_elapsed_tick_us_ = esp_timer_get_time();
            if (self->view_ == View::Player) {
                if (self->mode_ == Mode::Watch) self->refresh_playback_status(
                    self->playback_refresh_requested_.exchange(false, std::memory_order_acq_rel));
                else self->update_playback_progress();
                self->update_dl_badge();
            } else if (self->view_ == View::SearchResult) {
                self->update_result_ui();
            } else {
                self->update_dl_badge();
            }
        }, 500, this);
    }

    BROOKESIA_CHECK_FALSE_RETURN(
        Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire)) return;
            lv_obj_invalidate(root_);
            if (auto *refresh = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(refresh);
        }), false,
        "Failed to activate LVGL display source"
    );
    return true;
}

bool ScreenMusic::on_exit(const std::string &, const std::string &)
{
    is_active_.store(false, std::memory_order_release);
    eq_.stop();
    progress_dragging_ = false;
    ++*track_scan_request_;
    set_vol_popup(false);
    if (anim_timer_) {
        lv_timer_delete(anim_timer_);
        anim_timer_ = nullptr;
    }
    if (hw_recog_timer_) {
        lv_timer_pause(hw_recog_timer_);
    }
    /* Free 66 KB handwriting canvas buffer when leaving ScreenMusic; reallocated lazily on search */
    if (hw_buf_) {
        if (hw_pad_img_) lv_image_set_src(hw_pad_img_, nullptr);
        heap_caps_free(hw_buf_);
        hw_buf_ = nullptr;
    }
    /* Music keeps playing in the background when leaving this page (local, online and
       Bluetooth). Background downloads also continue. The Emote banner tracks the state. */
    sync_emote_music_banner();
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}
