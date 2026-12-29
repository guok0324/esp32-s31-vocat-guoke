#include "modules/audio/media_focus.hpp"
/*
 * Minimalist Smartwatch Music Suite (ScreenMusic):
 * - Ultra-clean Now Playing screen (only Song Title + Artist, sleek 3px white progress bar,
 *   white circular Play/Pause disc, popup volume overlay, dynamic Bluetooth tab hidden when
 *   disconnected, tapping Local opens playlist directly)
 * - 60 FPS Chinese/English Handwriting Search Pad (Google Input Tools HWR + offline stroke fallback)
 * - Persistent background SD download via media::MusicDownloader (Pause/Resume + survives page exit)
 */
#include "apps_extra.hpp"
#include "private/detached_task.hpp"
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
#include "src/misc/cache/instance/lv_image_cache.h"
#if CONFIG_BT_AVRCP_ENABLED
#include "esp_avrc_api.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/ai_agents.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/config/watch_config.hpp"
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
/* Upstream CDN links (e.g. NetEase m8.music.126.net) include short-lived timestamps (~10 min). */
constexpr int64_t kOnlineUrlFreshUs = 5LL * 60LL * 1000000LL;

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

std::string trim_ws(std::string s)
{
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

void split_local_filename_meta(const std::string &url_or_name, std::string &out_title, std::string &out_artist)
{
    const size_t slash = url_or_name.find_last_of('/');
    std::string stem = strip_audio_ext(slash == std::string::npos ? url_or_name : url_or_name.substr(slash + 1));
    if (stem.size() > 17 && stem[stem.size() - 17] == '-') {
        bool all_hex = true;
        for (size_t i = stem.size() - 16; i < stem.size(); ++i) {
            const char ch = stem[i];
            const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
            if (!hex) { all_hex = false; break; }
        }
        if (all_hex) stem.resize(stem.size() - 17);
    }
    stem = trim_ws(std::move(stem));
    const size_t sep = stem.find(" - ");
    if (sep != std::string::npos) {
        std::string left = trim_ws(stem.substr(0, sep));
        std::string right = trim_ws(stem.substr(sep + 3));
        if (!left.empty() && !right.empty()) {
            out_title = std::move(left);
            out_artist = std::move(right);
            return;
        }
    }
    out_title = std::move(stem);
    out_artist.clear();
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
            const bool playing = connected && st.is_music_active;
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
                    const bool track_changed = !title.empty() && !bt_title_.empty() && (title != bt_title_);
                    if (connected && connected == bt_connected_ && playing == bt_playing_ && !track_changed &&
                            artist == bt_artist_ && album == bt_album_ && peer == bt_peer_ &&
                            duration_ms == bt_duration_ms_) {
                        sync_bt_position(position_ms, time_us, false);
                        if (mode_ == Mode::Bluetooth && view_ == View::Player) update_playback_progress();
                        return;
                    }
                    const bool was_connected = bt_connected_;
                    const bool was_playing = bt_playing_;
                    if (mode_ == Mode::Bluetooth && playing != bt_playing_) toggle_guard_until_us_ = 0;
                    bt_connected_ = connected;
                    bt_playing_ = playing;
                    if (playing != was_playing) bt_elapsed_tick_us_ = esp_timer_get_time();
                    bt_peer_ = peer;
                    if (!title.empty() || !connected) bt_title_ = title;
                    if (!artist.empty() || track_changed || !connected) bt_artist_ = artist;
                    if (!album.empty() || track_changed || !connected) bt_album_ = album;
                    if (duration_ms > 0 || track_changed || !connected) bt_duration_ms_ = duration_ms;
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
    if (kb_pinyin_timer_) {
        lv_timer_delete(kb_pinyin_timer_);
        kb_pinyin_timer_ = nullptr;
    }
    if (voice_anim_timer_) {
        lv_timer_delete(voice_anim_timer_);
        voice_anim_timer_ = nullptr;
    }
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    ++*kb_pinyin_gen_;
    if (hw_buf_) {
        heap_caps_free(hw_buf_);
        hw_buf_ = nullptr;
    }
    destroy_ui();
}

void ScreenMusic::handle_back()
{
    if (bind_prompt_overlay_ != nullptr) {
        close_bind_prompt_overlay();
        return;
    }
    if (voice_state_ == VoiceUiState::Listening || voice_state_ == VoiceUiState::Recognizing) {
        reset_voice_ui(true);
        return;
    }
    if (vol_popup_open_) {
        set_vol_popup(false);
        return;
    }
    if (view_ == View::KeyboardFallback) {
        clear_pinyin_buffer();
        if (kb_return_view_ == View::HandwritingSearch) {
            set_view(View::HandwritingSearch);
        } else {
            set_view(View::Extension);
            set_ext_tab(ExtTab::Search);
        }
    } else if (view_ == View::SearchResult) {
        if (searching_.load(std::memory_order_acquire)) {
            ++search_request_id_;
            searching_.store(false, std::memory_order_release);
        }
        if (search_return_view_ == View::HandwritingSearch) {
            set_view(View::HandwritingSearch);
        } else if (search_return_view_ == View::KeyboardFallback) {
            set_view(View::KeyboardFallback);
        } else if (search_return_view_ == View::Player) {
            set_view(View::Player);
        } else {
            set_view(View::Extension);
            set_ext_tab(ExtTab::Search);
        }
    } else if (view_ == View::HandwritingSearch) {
        set_view(View::Extension);
        set_ext_tab(ExtTab::Search);
    } else if (view_ != View::Player) {
        set_view(View::Player);
    }
}

void ScreenMusic::handle_swipe_left()
{
    if (vol_popup_open_) {
        set_vol_popup(false);
        return;
    }
    if (view_ == View::Player) {
        if (!tracks_scanned_) {
            scan_tracks();
        }
        set_view(View::Extension);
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
    if (track && !track->title.empty()) {
        last_search_keyword_ = track->title;
    } else if (!query.empty()) {
        last_search_keyword_ = query;
    }
    search_status_ = error;
    search_result_ = track ? OnlineResult{true, track->track_id, track->title, track->artist, track->album, track->url, esp_timer_get_time()}
                           : OnlineResult{};
    search_return_view_ = View::Extension;
    reset_voice_ui(false);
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
    lv_obj_set_style_bg_color(player_view_, col(t.bg), 0);
    lv_obj_set_style_bg_opa(player_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(player_view_, LV_OBJ_FLAG_SCROLLABLE);

    /* Top minimalist pill (clean source or solid [本机 | 蓝牙] switcher when BT connected) */
    hdr_title_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(hdr_title_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hdr_title_, col(t.text_sub), 0);
    lv_label_set_text(hdr_title_, "SD卡音乐");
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
        if (!self || !sl || self->mode_ != Mode::Watch || !self->playback_url_.starts_with("file://") ||
                self->local_duration_ms_ == 0 || self->play_state_ == 0) {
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
            if (code == LV_EVENT_PRESS_LOST) {
                self->update_playback_progress();
                return;
            }
            const int v = std::clamp<int>(lv_slider_get_value(sl), 0, 1000);
            const uint32_t target_ms = static_cast<uint32_t>(
                (static_cast<uint64_t>(v) * self->local_duration_ms_) / 1000ULL);
            const bool queued = GeneralServices::seek_playback(
                target_ms, self->local_duration_ms_, [self, url = self->playback_url_, target_ms](bool ok) {
                    if (self->playback_url_ != url) return;
                    if (ok) self->local_elapsed_ms_ = target_ms;
                    self->seek_guard_until_us_ = 0;
                    if (self->is_active_.load(std::memory_order_acquire)) self->update_playback_progress();
                });
            if (queued) self->seek_guard_until_us_ = esp_timer_get_time() + 700000;
            else self->update_playback_progress();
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
    lv_obj_set_style_bg_color(ext_view_, col(t.bg), 0);
    lv_obj_set_style_bg_opa(ext_view_, LV_OPA_COVER, 0);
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

    /* -------- Pane 1: Online Search (Top: Handwriting + Pinyin | Center: Inline Hold Voice | Bottom: Last Search) -------- */
    lv_obj_t *p_sch = lv_obj_create(ext_view_);
    lv_obj_remove_style_all(p_sch);
    lv_obj_set_size(p_sch, 244, 224);
    lv_obj_align(p_sch, LV_ALIGN_TOP_MID, 0, 78);
    lv_obj_remove_flag(p_sch, LV_OBJ_FLAG_SCROLLABLE);
    ext_panes_[1] = p_sch;

    auto make_sch_btn = [&](int x, int y, int w, int h, int radius, const char *txt,
                            uint32_t bg, uint32_t fg, lv_event_cb_t cb, lv_obj_t **lbl_out = nullptr) {
        lv_obj_t *b = lv_obj_create(p_sch);
        watch_ui::style_card(b, bg, radius, 0);
        watch_ui::attach_press_style(b, t.surface_press);
        lv_obj_set_size(b, w, h);
        lv_obj_set_pos(b, x, y);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(fg), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        if (lbl_out) *lbl_out = l;
        return b;
    };

    /* Top Row (y=2..40): 手写搜歌 | 拼音搜歌 */
    ext_hw_btn_ = make_sch_btn(4, 2, 114, 38, 19, "手写搜歌", t.surface_hi, t.text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) {
            self->reset_voice_ui(true);
            self->set_view(View::HandwritingSearch);
        }
    });

    ext_py_btn_ = make_sch_btn(126, 2, 114, 38, 19, "拼音搜歌", t.surface_hi, t.text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) {
            self->reset_voice_ui(true);
            self->kb_return_view_ = View::Extension;
            self->set_view(View::KeyboardFallback);
        }
    });

    /* Center Hero (y=46..176): Inline Animated Circular Voice Hold Button (NO popup modal!) */
    voice_ring_ = lv_obj_create(p_sch);
    lv_obj_remove_style_all(voice_ring_);
    lv_obj_set_size(voice_ring_, 96, 96);
    lv_obj_set_pos(voice_ring_, (244 - 96) / 2, 48);
    lv_obj_set_style_radius(voice_ring_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(voice_ring_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(voice_ring_, 3, 0);
    lv_obj_set_style_border_color(voice_ring_, col(t.accent), 0);
    lv_obj_set_style_border_opa(voice_ring_, LV_OPA_40, 0);
    lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(voice_ring_, LV_OBJ_FLAG_HIDDEN);

    ext_voice_btn_ = lv_obj_create(p_sch);
    lv_obj_remove_style_all(ext_voice_btn_);
    lv_obj_set_size(ext_voice_btn_, 76, 76);
    lv_obj_set_pos(ext_voice_btn_, (244 - 76) / 2, 58);
    lv_obj_set_style_radius(ext_voice_btn_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ext_voice_btn_, col(t.accent), 0);
    lv_obj_set_style_bg_opa(ext_voice_btn_, LV_OPA_COVER, 0);
    lv_obj_add_flag(ext_voice_btn_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ext_voice_btn_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_ext_click_area(ext_voice_btn_, 10);

    /* 5 crisp vertical sound-wave bars inside circular button (idle icon -> lively listening wave!) */
    static constexpr int kIdleBarH[5] = {10, 20, 32, 20, 10};
    for (int i = 0; i < 5; ++i) {
        lv_obj_t *bar = lv_obj_create(ext_voice_btn_);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, 5, kIdleBarH[i]);
        lv_obj_set_style_radius(bar, 3, 0);
        lv_obj_set_style_bg_color(bar, col(t.accent_fg), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
        lv_obj_align(bar, LV_ALIGN_CENTER, (i - 2) * 9, 0);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
        voice_bars_[i] = bar;
    }

    lv_obj_add_event_cb(ext_voice_btn_, [](lv_event_t *e) {
        const auto code = lv_event_get_code(e);
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        if (code == LV_EVENT_PRESSED) {
            self->start_voice_search_hold();
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            self->release_voice_search_hold();
        }
    }, LV_EVENT_ALL, this);

    voice_inline_lbl_ = lv_label_create(p_sch);
    lv_obj_set_style_text_font(voice_inline_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(voice_inline_lbl_, col(t.text_sub), 0);
    lv_obj_set_width(voice_inline_lbl_, 236);
    lv_label_set_long_mode(voice_inline_lbl_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(voice_inline_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(voice_inline_lbl_, "长按说话搜歌");
    lv_obj_align(voice_inline_lbl_, LV_ALIGN_TOP_MID, 0, 146);

    /* Bottom (y=180..214): Centered Last Search Result pill (auto-refreshes stale CDN URLs) */
    ext_search_res_btn_ = make_sch_btn(34, 180, 176, 34, 17, "暂无上次搜索", t.surface, t.text, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        const std::string kw = !self->search_query_.empty()
                                   ? self->search_query_
                                   : (self->search_result_.valid ? self->search_result_.name : self->last_search_keyword_);
        if (kw.empty() && !self->search_result_.valid) return;
        const bool on_sd = self->search_result_.valid && !self->search_result_.url.empty() &&
                           !media::MusicDownloader::get_instance().find_downloaded_url(
                               self->search_result_.name, self->search_result_.url, self->search_result_.artist).empty();
        const bool fresh = self->search_result_.valid && self->search_result_.fetched_us > 0 &&
                           (esp_timer_get_time() - self->search_result_.fetched_us) < kOnlineUrlFreshUs;
        if (on_sd || fresh) {
            self->search_return_view_ = View::Extension;
            self->set_view(View::SearchResult);
        } else if (!kw.empty()) {
            self->search_return_view_ = View::Extension;
            self->start_online_search(kw);
        }
    }, &ext_search_res_lbl_);
    lv_obj_set_width(ext_search_res_lbl_, 152);
    lv_label_set_long_mode(ext_search_res_lbl_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(ext_search_res_lbl_, LV_TEXT_ALIGN_CENTER, 0);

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
    lv_label_set_text(local_count_label_, storage::sd_ready() ? "0 首曲目" : storage::sd_unavailable_message());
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
        if (playlist_dirty_) {
            rebuild_local_list();
        } else {
            update_playlist_active_rows();
        }
    } else if (tab == ExtTab::Search && ext_search_res_lbl_) {
        const std::string last_lbl = search_result_.valid ? search_result_.name : last_search_keyword_;
        if (!last_lbl.empty()) {
            const std::string clean = watch_ui::sanitize_text(last_lbl, &font_ui_14);
            std::string txt = "上次: " + (clean.empty() ? "结果" : clean);
            lv_label_set_text(ext_search_res_lbl_, txt.c_str());
        } else {
            lv_label_set_text(ext_search_res_lbl_, "暂无上次搜索");
        }
    }
}

void ScreenMusic::apply_theme_styles()
{
    if (!root_) return;
    const uint32_t cur_theme = static_cast<uint32_t>(watch_ui::current_theme_id());
    applied_theme_ = cur_theme;
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(root_);
    if (player_view_) watch_ui::apply_screen_bg(player_view_);
    if (ext_view_) watch_ui::apply_screen_bg(ext_view_);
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
    if (ext_hw_btn_) lv_obj_set_style_bg_color(ext_hw_btn_, col(t.surface_hi), 0);
    if (ext_py_btn_) lv_obj_set_style_bg_color(ext_py_btn_, col(t.surface_hi), 0);
    if (ext_search_res_btn_) lv_obj_set_style_bg_color(ext_search_res_btn_, col(t.surface), 0);
    set_voice_ui_state(voice_state_, nullptr);
    if (hw_view_) watch_ui::apply_screen_bg(hw_view_);
    if (res_view_) watch_ui::apply_screen_bg(res_view_);
    if (kb_view_) watch_ui::apply_screen_bg(kb_view_);
    kb_widget_.restyle();
    playlist_dirty_ = true;
    if (view_ == View::Extension) {
        set_ext_tab(ext_tab_);
    }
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

void ScreenMusic::close_bind_prompt_overlay()
{
    if (!bind_prompt_overlay_) return;
    lv_obj_delete(bind_prompt_overlay_);
    bind_prompt_overlay_ = nullptr;
}

void ScreenMusic::show_bind_prompt_overlay(BindPromptAction action)
{
    if (bind_prompt_overlay_ || !root_) return;
    bind_prompt_action_ = action;
    const auto &t = watch_ui::theme();

    auto *overlay = bind_prompt_overlay_ = lv_obj_create(root_);
    lv_obj_remove_style_all(overlay);
    lv_obj_set_size(overlay, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_center(overlay);
    lv_obj_set_style_bg_color(overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_70, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(overlay, [](lv_event_t *e) {
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (self && lv_event_get_target(e) == self->bind_prompt_overlay_) {
            self->close_bind_prompt_overlay();
        }
    }, LV_EVENT_CLICKED, this);

    auto *card = lv_obj_create(overlay);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 248, 172);
    watch_ui::apply_solid_accent_card(card, false, 22);
    lv_obj_set_style_bg_color(card, col(t.surface), 0);
    lv_obj_center(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    auto *title = lv_label_create(card);
    lv_label_set_text(title, "未绑定云端");
    lv_obj_set_style_text_font(title, &font_ui_20, 0);
    lv_obj_set_style_text_color(title, col(t.text), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 18);

    const bool is_dl = (action == BindPromptAction::Download);
    auto *detail = lv_label_create(card);
    lv_label_set_text(detail, is_dl ? "绑定云端后，下载走云端代理\n体积更小，下载更稳定"
                                    : "绑定云端后，在线听歌走代理\n起播更快，播放更稳定");
    lv_obj_set_style_text_font(detail, &font_ui_14, 0);
    lv_obj_set_style_text_color(detail, col(t.text_sub), 0);
    lv_obj_set_style_text_align(detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(detail, LV_ALIGN_TOP_MID, 0, 56);

    auto *cont_btn = watch_ui::create_solid_pill(card, is_dl ? "继续直连" : "继续播放", t.surface_hi, t.text, 102, 42);
    lv_obj_align(cont_btn, LV_ALIGN_BOTTOM_MID, -55, -12);
    lv_obj_add_event_cb(cont_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        const auto act = self->bind_prompt_action_;
        self->close_bind_prompt_overlay();
        if (act == BindPromptAction::Download) {
            self->toggle_online_download(true);
        } else {
            self->play_online_result(true);
        }
    }, LV_EVENT_SHORT_CLICKED, this);

    auto *bind_btn = watch_ui::create_solid_pill(card, "去绑定", t.accent, 0xFFFFFF, 102, 42);
    lv_obj_align(bind_btn, LV_ALIGN_BOTTOM_MID, 55, -12);
    lv_obj_add_event_cb(bind_btn, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        self->resume_view_after_bind_ = self->view_;
        self->close_bind_prompt_overlay();
        Display::get_instance().open_cloud_bind_direct();
    }, LV_EVENT_SHORT_CLICKED, this);
}

void ScreenMusic::set_voice_ui_state(VoiceUiState st, const char *status_text)
{
    voice_state_ = st;
    const auto &t = watch_ui::theme();
    static constexpr int kIdleH[5] = {10, 20, 32, 20, 10};

    if (ext_voice_btn_) {
        const uint32_t disc_col = (st == VoiceUiState::Listening) ? t.danger : t.accent;
        const uint32_t bar_col = (st == VoiceUiState::Listening) ? 0xFFFFFF : t.accent_fg;
        lv_obj_set_style_bg_color(ext_voice_btn_, col(disc_col), 0);
        for (int i = 0; i < 5; ++i) {
            if (voice_bars_[i]) {
                lv_obj_set_style_bg_color(voice_bars_[i], col(bar_col), 0);
                if (st == VoiceUiState::Idle || st == VoiceUiState::Notice) {
                    lv_obj_set_height(voice_bars_[i], kIdleH[i]);
                }
            }
        }
    }
    if (voice_ring_) {
        if (st == VoiceUiState::Listening || st == VoiceUiState::Recognizing) {
            lv_obj_set_style_border_color(voice_ring_, col(st == VoiceUiState::Listening ? t.danger : t.accent), 0);
            lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(voice_ring_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (voice_inline_lbl_) {
        const char *txt = status_text;
        uint32_t txt_col = t.text_sub;
        if (st == VoiceUiState::Idle) {
            if (!txt) txt = "长按说话搜歌";
            txt_col = t.text_sub;
        } else if (st == VoiceUiState::Listening) {
            if (!txt) txt = "正在收音，松开搜歌";
            txt_col = t.danger;
        } else if (st == VoiceUiState::Recognizing) {
            if (!txt) txt = "正在识别歌名...";
            txt_col = t.accent;
        } else {
            if (!txt) txt = "请先绑定小智后使用";
            txt_col = t.warn;
        }
        const std::string clean = watch_ui::sanitize_text(txt, &font_ui_14);
        lv_label_set_text(voice_inline_lbl_, clean.empty() ? txt : clean.c_str());
        lv_obj_set_style_text_color(voice_inline_lbl_, col(txt_col), 0);
    }

    if (st == VoiceUiState::Listening || st == VoiceUiState::Recognizing) {
        if (!voice_anim_timer_) {
            voice_anim_timer_ = lv_timer_create([](lv_timer_t *tm) {
                if (auto *self = static_cast<ScreenMusic *>(lv_timer_get_user_data(tm))) {
                    self->tick_voice_anim();
                }
            }, 85, this);
        }
        lv_timer_resume(voice_anim_timer_);
    } else if (voice_anim_timer_) {
        lv_timer_pause(voice_anim_timer_);
    }
}

void ScreenMusic::tick_voice_anim()
{
    if (!is_active_.load(std::memory_order_acquire) || view_ != View::Extension || ext_tab_ != ExtTab::Search) {
        if (voice_anim_timer_) lv_timer_pause(voice_anim_timer_);
        return;
    }
    ++voice_anim_tick_;
    if (voice_state_ == VoiceUiState::Listening) {
        /* Lively staggered voice-capture equalizer wave inside the disc + breathing outer ring */
        static constexpr int kWave[8] = {10, 18, 28, 36, 30, 22, 14, 24};
        for (int i = 0; i < 5; ++i) {
            if (voice_bars_[i]) {
                const int h = kWave[(voice_anim_tick_ + i * 2) & 7];
                lv_obj_set_height(voice_bars_[i], h);
            }
        }
        if (voice_ring_) {
            const uint8_t ph = voice_anim_tick_ & 7;
            const lv_opa_t opa = (ph < 4) ? static_cast<lv_opa_t>(70 + ph * 45)
                                          : static_cast<lv_opa_t>(205 - (ph - 4) * 45);
            const int bw = (ph == 2 || ph == 3) ? 4 : 2;
            lv_obj_set_style_border_opa(voice_ring_, opa, 0);
            lv_obj_set_style_border_width(voice_ring_, bw, 0);
        }
    } else if (voice_state_ == VoiceUiState::Recognizing) {
        static constexpr int kCalm[4] = {12, 18, 24, 18};
        for (int i = 0; i < 5; ++i) {
            if (voice_bars_[i]) {
                lv_obj_set_height(voice_bars_[i], kCalm[(voice_anim_tick_ + i) & 3]);
            }
        }
        if (voice_ring_) {
            lv_obj_set_style_border_opa(voice_ring_, (voice_anim_tick_ & 2) ? LV_OPA_60 : LV_OPA_30, 0);
            lv_obj_set_style_border_width(voice_ring_, 2, 0);
        }
    }
}

void ScreenMusic::start_voice_search_hold()
{
    if (voice_holding_) return;
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    voice_holding_ = true;
    voice_anim_tick_ = 0;
    set_voice_ui_state(VoiceUiState::Listening, "正在收音，松开搜歌");

    const bool started = ai_agents_start_voice_music_search(
        [this](const std::string &status, bool finished) {
            if (!is_active_.load(std::memory_order_acquire)) return;
            if (finished) {
                voice_holding_ = false;
                set_voice_ui_state(VoiceUiState::Notice, status.empty() ? "语音搜歌失败" : status.c_str());
                if (voice_reset_timer_) lv_timer_delete(voice_reset_timer_);
                voice_reset_timer_ = lv_timer_create([](lv_timer_t *tm) {
                    auto *self = static_cast<ScreenMusic *>(lv_timer_get_user_data(tm));
                    if (!self) return;
                    self->voice_reset_timer_ = nullptr;
                    if (self->voice_state_ == VoiceUiState::Notice) {
                        self->set_voice_ui_state(VoiceUiState::Idle);
                    }
                }, 2200, this);
                lv_timer_set_repeat_count(voice_reset_timer_, 1);
            } else {
                set_voice_ui_state(VoiceUiState::Recognizing, status.empty() ? "正在识别歌名..." : status.c_str());
            }
        },
        [this](const std::string &query) {
            if (!is_active_.load(std::memory_order_acquire)) return;
            voice_holding_ = false;
            reset_voice_ui(false);
            if (!query.empty()) {
                search_return_view_ = View::Extension;
                search_query_ = query;
                start_online_search(query);
            }
        });
    if (!started) {
        voice_holding_ = false;
    }
}

void ScreenMusic::release_voice_search_hold()
{
    if (!voice_holding_) return;
    voice_holding_ = false;
    if (voice_state_ != VoiceUiState::Recognizing) {
        set_voice_ui_state(VoiceUiState::Recognizing, "正在识别歌名...");
    }
    ai_agents_release_voice_music_search();
}

void ScreenMusic::reset_voice_ui(bool cancel_agent)
{
    voice_holding_ = false;
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    set_voice_ui_state(VoiceUiState::Idle);
    if (cancel_agent) {
        ai_agents_cancel_voice_music_search();
    }
}

void ScreenMusic::build_handwriting_view()
{
    const auto &t = watch_ui::theme();
    hw_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(hw_view_);
    lv_obj_set_size(hw_view_, 360, 360);
    lv_obj_set_style_bg_color(hw_view_, col(t.bg), 0);
    lv_obj_set_style_bg_opa(hw_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(hw_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hw_ttl = lv_label_create(hw_view_);
    lv_obj_set_style_text_font(hw_ttl, &font_ui_14, 0);
    lv_obj_set_style_text_color(hw_ttl, col(t.text_sub), 0);
    lv_label_set_text(hw_ttl, "手写搜歌 · 点返回退出");
    lv_obj_align(hw_ttl, LV_ALIGN_TOP_MID, 0, 20);

    /* Top query bar (x=68..244) + Search Button (x=250..292) inside safe chord (y=42..72) */
    lv_obj_t *qbox = lv_obj_create(hw_view_);
    watch_ui::style_card(qbox, t.surface, 15, t.rim);
    lv_obj_set_size(qbox, 176, 30);
    lv_obj_set_pos(qbox, 68, 42);

    hw_query_label_ = lv_label_create(qbox);
    lv_obj_set_style_text_font(hw_query_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hw_query_label_, col(t.text_sub), 0);
    lv_obj_set_width(hw_query_label_, 156);
    lv_label_set_long_mode(hw_query_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(hw_query_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hw_query_label_, "手写输入歌名");
    lv_obj_center(hw_query_label_);

    make_btn(hw_view_, 250, 42, 42, 30, WI_SEARCH, t.accent, t.accent_fg, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->hw_auto_commit_pending_ && !self->hw_candidates_[0].empty()) {
            self->append_query_text(self->hw_candidates_[0]);
            self->clear_hw_pad();
        }
        if (!self->search_query_.empty()) {
            self->search_return_view_ = View::HandwritingSearch;
            self->start_online_search(self->search_query_);
        }
    }, this);

    /* Candidate strip (y=76..104, 5 crisp dark pills) */
    for (int i = 0; i < 5; ++i) {
        hw_cand_btns_[i] = make_btn(
            hw_view_, 45 + i * 55, 76, 50, 28, "",
            t.surface, t.text, &font_ui_14,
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
    lv_obj_set_style_text_color(hw_hint_label_, col(t.text_sub), 0);
    lv_label_set_text(hw_hint_label_, "在下方手写区域写字");
    lv_obj_align(hw_hint_label_, LV_ALIGN_TOP_MID, 0, 81);

    /* Smooth 60 FPS Handwriting Pad (244x136 centered at x=58, y=108) */
    lv_obj_t *pad_frame = lv_obj_create(hw_view_);
    watch_ui::style_card(pad_frame, 0x131317, 18, t.rim);
    lv_obj_set_size(pad_frame, kHwW, kHwH);
    lv_obj_set_pos(pad_frame, (360 - kHwW) / 2, 108);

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
                if (self->hw_auto_commit_pending_ && !self->hw_candidates_[0].empty()) {
                    self->append_query_text(self->hw_candidates_[0]);
                    self->clear_hw_pad();
                }
                if (self->hw_recog_timer_) {
                    lv_timer_pause(self->hw_recog_timer_);
                }
                ++self->hw_revision_;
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

    /* Bottom toolbar (y=252..288): 返回 | 重写 | 退格 | 拼音 */
    make_btn(hw_view_, 56, 252, 56, 36, "返回", t.surface_hi, t.text, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);

    make_btn(hw_view_, 118, 252, 56, 36, "重写", t.surface, t.text, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->clear_hw_pad();
    }, this);

    make_btn(hw_view_, 180, 252, 56, 36, WI_BACKSP, t.surface, t.text, &font_icons, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
        if (!self) return;
        if (!self->hw_strokes_.empty()) {
            self->clear_hw_pad();
        } else {
            self->pop_query_utf8();
        }
    }, this);

    make_btn(hw_view_, 242, 252, 62, 36, "拼音", t.surface, t.accent, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) {
            self->kb_return_view_ = View::HandwritingSearch;
            self->set_view(View::KeyboardFallback);
        }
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
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);

    lv_obj_add_flag(res_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenMusic::build_keyboard_view()
{
    const auto &t = watch_ui::theme();
    kb_view_ = lv_obj_create(panel_);
    lv_obj_remove_style_all(kb_view_);
    lv_obj_set_size(kb_view_, 360, 360);
    lv_obj_set_style_bg_color(kb_view_, col(t.bg), 0);
    lv_obj_set_style_bg_opa(kb_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(kb_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ttl = lv_label_create(kb_view_);
    lv_obj_set_style_text_font(ttl, &font_ui_14, 0);
    lv_obj_set_style_text_color(ttl, col(t.text_sub), 0);
    lv_label_set_text(ttl, "拼音 / 英文搜歌");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 20);

    /* Input bar (y=44..76, x=70..290, r <= 171.8 <= 172) */
    make_btn(kb_view_, 70, 44, 48, 32, "返回", t.surface_hi, t.text, &font_ui_14, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e))) self->handle_back();
    }, this);

    lv_obj_t *qbox = lv_obj_create(kb_view_);
    watch_ui::style_card(qbox, t.surface, 16, t.accent);
    lv_obj_set_size(qbox, 166, 32);
    lv_obj_set_pos(qbox, 124, 44);
    lv_obj_set_style_border_width(qbox, 1, 0);

    kb_query_lbl_ = lv_label_create(qbox);
    lv_obj_set_style_text_font(kb_query_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(kb_query_lbl_, col(t.text_sub), 0);
    lv_obj_set_width(kb_query_lbl_, 148);
    lv_label_set_long_mode(kb_query_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(kb_query_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(kb_query_lbl_, "输入拼音或歌名");
    lv_obj_center(kb_query_lbl_);

    /* Pinyin Candidate Strip (y=80..108, 5 pills, x=45..315, r <= 169) */
    for (int i = 0; i < 5; ++i) {
        kb_cand_btns_[i] = make_btn(
            kb_view_, 45 + i * 55, 80, 50, 28, "",
            t.surface, t.text, &font_ui_14,
            [](lv_event_t *e) {
                if (!Display::get_instance().is_click_allowed()) return;
                auto *self = static_cast<ScreenMusic *>(lv_event_get_user_data(e));
                auto *btn = lv_event_get_current_target_obj(e);
                if (!self || !btn) return;
                for (int k = 0; k < 5; ++k) {
                    if (self->kb_cand_btns_[k] == btn && !self->kb_candidates_[k].empty()) {
                        self->search_query_ += self->kb_candidates_[k];
                        self->clear_pinyin_buffer();
                        self->update_kb_display();
                        self->update_search_ui();
                        break;
                    }
                }
            },
            this, &kb_cand_lbls_[i]);
        lv_obj_add_flag(kb_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }

    kb_hint_lbl_ = lv_label_create(kb_view_);
    lv_obj_set_style_text_font(kb_hint_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(kb_hint_lbl_, col(t.text_sub), 0);
    lv_label_set_text(kb_hint_lbl_, "输入拼音选汉字，或直接搜英文");
    lv_obj_align(kb_hint_lbl_, LV_ALIGN_TOP_MID, 0, 85);

    /* Shared big-key circular keyboard (y=114..310) */
    kb_widget_.create(kb_view_, 114, "搜索", {
        .on_char = [this](char c) {
            if (kb_widget_.mode() == watch_ui::RoundKeyboard::Mode::Lower && c >= 'a' && c <= 'z') {
                if (kb_pinyin_.size() < 24) {
                    kb_pinyin_.push_back(c);
                    update_kb_display();
                    schedule_pinyin_query();
                }
            } else if (c == ' ' && !kb_pinyin_.empty()) {
                /* Space commits top Pinyin candidate just like standard Chinese IME */
                search_query_ += !kb_candidates_[0].empty() ? kb_candidates_[0] : kb_pinyin_;
                clear_pinyin_buffer();
                update_kb_display();
                update_search_ui();
            } else {
                if (!kb_pinyin_.empty()) {
                    search_query_ += kb_pinyin_;
                    clear_pinyin_buffer();
                }
                if (search_query_.size() < 60) {
                    search_query_.push_back(c);
                }
                update_kb_display();
                update_search_ui();
            }
        },
        .on_backspace = [this]() {
            if (!kb_pinyin_.empty()) {
                kb_pinyin_.pop_back();
                if (kb_pinyin_.empty()) {
                    clear_pinyin_buffer();
                } else {
                    schedule_pinyin_query();
                }
                update_kb_display();
            } else {
                pop_query_utf8();
                update_kb_display();
            }
        },
        .on_confirm = [this]() { commit_kb_search(); },
        .on_mode_changed = [this](watch_ui::RoundKeyboard::Mode m) {
            if (m != watch_ui::RoundKeyboard::Mode::Lower && !kb_pinyin_.empty()) {
                search_query_ += kb_pinyin_;
                clear_pinyin_buffer();
                update_kb_display();
                update_search_ui();
            }
        },
    });

    lv_obj_add_flag(kb_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenMusic::update_kb_display()
{
    if (!kb_query_lbl_) return;
    const auto &t = watch_ui::theme();
    std::string shown = search_query_;
    if (!kb_pinyin_.empty()) {
        if (!shown.empty()) shown.push_back(' ');
        shown += kb_pinyin_;
    }
    if (shown.empty()) {
        lv_label_set_text(kb_query_lbl_, "输入拼音或歌名");
        lv_obj_set_style_text_color(kb_query_lbl_, col(t.text_sub), 0);
    } else {
        const std::string clean = watch_ui::sanitize_text(shown, &font_ui_14);
        lv_label_set_text(kb_query_lbl_, clean.c_str());
        lv_obj_set_style_text_color(kb_query_lbl_, col(kb_pinyin_.empty() ? t.text : t.accent), 0);
    }
}

void ScreenMusic::clear_pinyin_buffer()
{
    kb_pinyin_.clear();
    ++*kb_pinyin_gen_;
    if (kb_pinyin_timer_) lv_timer_pause(kb_pinyin_timer_);
    for (int i = 0; i < 5; ++i) {
        kb_candidates_[i].clear();
        if (kb_cand_btns_[i]) lv_obj_add_flag(kb_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (kb_hint_lbl_) {
        lv_label_set_text(kb_hint_lbl_, "输入拼音选汉字，或直接搜英文");
        lv_obj_remove_flag(kb_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenMusic::schedule_pinyin_query()
{
    if (kb_hint_lbl_) {
        lv_label_set_text(kb_hint_lbl_, "联想中...");
        lv_obj_remove_flag(kb_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    if (!kb_pinyin_timer_) {
        kb_pinyin_timer_ = lv_timer_create([](lv_timer_t *tm) {
            auto *self = static_cast<ScreenMusic *>(lv_timer_get_user_data(tm));
            lv_timer_pause(tm);
            if (self && self->is_active_.load(std::memory_order_acquire) &&
                self->view_ == View::KeyboardFallback && !self->kb_pinyin_.empty()) {
                self->run_pinyin_query();
            }
        }, 220, this);
    }
    lv_timer_reset(kb_pinyin_timer_);
    lv_timer_resume(kb_pinyin_timer_);
}

void ScreenMusic::run_pinyin_query()
{
    if (kb_pinyin_.empty()) return;
    const auto gen_ptr = kb_pinyin_gen_;
    const uint32_t gen = ++*gen_ptr;
    const std::string py = kb_pinyin_;

    Display::get_instance().post_backend_task([this, gen_ptr, gen, py]() {
        if (gen_ptr->load() != gen) return;
        std::vector<std::string> cands;
        const std::string url = "https://inputtools.google.com/request?text=" + py +
                                "&itc=zh-t-i0-pinyin&num=4&cp=0&cs=1&ie=utf-8&oe=utf-8";
        esp_http_client_config_t cfg = {};
        cfg.url = url.c_str();
        cfg.method = HTTP_METHOD_GET;
        cfg.timeout_ms = 2400;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.buffer_size = 2048;
        cfg.buffer_size_tx = 512;

        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            if (esp_http_client_open(client, 0) == ESP_OK) {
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
                            for (int i = 0; i < cnt && cands.size() < 4; ++i) {
                                const cJSON *ci = cJSON_GetArrayItem(list, i);
                                if (cJSON_IsString(ci) && ci->valuestring[0]) {
                                    const std::string clean = watch_ui::sanitize_text(ci->valuestring, &font_ui_14);
                                    if (!clean.empty()) cands.push_back(clean);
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

        if (gen_ptr->load() != gen) return;
        Display::get_instance().send_display_task([this, gen_ptr, gen, cands = std::move(cands), py]() {
            if (gen_ptr->load() != gen || !is_active_.load(std::memory_order_acquire) ||
                view_ != View::KeyboardFallback) return;
            apply_pinyin_candidates(cands, py);
        });
    });
}

void ScreenMusic::apply_pinyin_candidates(const std::vector<std::string> &cands, const std::string &raw_pinyin)
{
    const auto &t = watch_ui::theme();
    std::vector<std::string> list = cands;
    if (list.size() < 5 && !raw_pinyin.empty()) {
        list.push_back(raw_pinyin);
    }
    if (kb_hint_lbl_) {
        if (list.empty()) lv_obj_remove_flag(kb_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(kb_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 5; ++i) {
        if (i < static_cast<int>(list.size()) && !list[i].empty()) {
            kb_candidates_[i] = list[i];
            if (kb_cand_lbls_[i]) lv_label_set_text(kb_cand_lbls_[i], list[i].c_str());
            if (kb_cand_btns_[i]) {
                const bool primary = (i == 0 && !cands.empty());
                lv_obj_set_style_bg_color(kb_cand_btns_[i], col(primary ? t.accent : t.surface), 0);
                if (kb_cand_lbls_[i]) {
                    lv_obj_set_style_text_color(kb_cand_lbls_[i], col(primary ? t.accent_fg : t.text), 0);
                }
                lv_obj_remove_flag(kb_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            kb_candidates_[i].clear();
            if (kb_cand_btns_[i]) lv_obj_add_flag(kb_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenMusic::commit_kb_search()
{
    if (!kb_pinyin_.empty()) {
        search_query_ += !kb_candidates_[0].empty() ? kb_candidates_[0] : kb_pinyin_;
        clear_pinyin_buffer();
        update_kb_display();
        update_search_ui();
    }
    if (!search_query_.empty()) {
        search_return_view_ = View::KeyboardFallback;
        start_online_search(search_query_);
    } else {
        handle_back();
    }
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
    kb_widget_.destroy();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    panel_ = player_view_ = ext_view_ = hw_view_ = res_view_ = kb_view_ = local_view_ = vol_overlay_ = bind_prompt_overlay_ = nullptr;
    ext_hw_btn_ = ext_py_btn_ = voice_ring_ = ext_voice_btn_ = voice_inline_lbl_ = nullptr;
    for (int i = 0; i < 5; ++i) voice_bars_[i] = nullptr;
    prev_btn_ = next_btn_ = player_dot0_ = player_dot1_ = nullptr;
    ext_seg_ = ext_vol_pct_ = ext_vol_slider_ = ext_vol_minus_ = ext_vol_plus_ = nullptr;
    ext_search_res_btn_ = ext_search_res_lbl_ = ext_dot0_ = ext_dot1_ = nullptr;
    for (int i = 0; i < 3; ++i) ext_tab_btns_[i] = ext_panes_[i] = nullptr;
    hdr_title_ = seg_wrap_ = tab_watch_ = tab_bt_ = nullptr;
    title_label_ = artist_label_ = progress_bar_ = elapsed_label_ = duration_label_ = nullptr;
    play_btn_ = play_btn_label_ = vol_btn_label_ = act1_btn_ = act1_label_ = act2_btn_ = act2_label_ = nullptr;
    vol_slider_ = vol_popup_label_ = nullptr;
    hw_query_label_ = hw_hint_label_ = hw_pad_img_ = nullptr;
    for (int i = 0; i < 5; ++i) {
        hw_cand_btns_[i] = hw_cand_labels_[i] = nullptr;
        kb_cand_btns_[i] = kb_cand_lbls_[i] = nullptr;
    }
    res_title_label_ = res_artist_label_ = res_status_label_ = res_play_btn_ = res_dl_btn_ = res_dl_label_ = nullptr;
    kb_query_lbl_ = kb_hint_lbl_ = local_list_ = local_count_label_ = nullptr;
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
    ++hw_revision_;
    hw_strokes_.clear();
    hw_pen_down_ = false;
    apply_hw_candidates({});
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
            if (self && self->is_active_.load(std::memory_order_acquire) && self->view_ == View::HandwritingSearch &&
                !self->hw_pen_down_ && !self->hw_strokes_.empty()) {
                self->run_hw_recognize();
            }
        }, 550, this);
        if (!hw_recog_timer_) {
            apply_hw_candidates(offline_stroke_fallback(hw_strokes_));
            return;
        }
    }
    lv_timer_reset(hw_recog_timer_);
    lv_timer_resume(hw_recog_timer_);
}

void ScreenMusic::run_hw_recognize()
{
    if (hw_strokes_.empty()) return;
    if (hw_recognizing_.exchange(true, std::memory_order_acq_rel)) {
        // A new stroke finished while the previous network request was running.
        schedule_hw_recognize();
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
        uint32_t revision;
    };
    auto *args = new (std::nothrow) HwArgs{this, hw_strokes_, hw_revision_};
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
        Display::get_instance().send_display_task([self, revision = a->revision, cands = std::move(cands)]() {
            if (self->hw_revision_ == revision && self->is_active_.load() &&
                self->view_ == View::HandwritingSearch && !self->hw_pen_down_) {
                self->apply_hw_candidates(cands);
            }
        });
    };
    if (!args || watch_tasks::start_detached(recognize, "hw_recog", 6144, args, 4, 1) != pdPASS) {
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
    const auto previous = view_;
    if (previous == View::HandwritingSearch && previous != v) {
        ++hw_revision_;
        hw_pen_down_ = false;
        if (hw_recog_timer_) lv_timer_pause(hw_recog_timer_);
    }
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

    if (previous != v && lv_screen_active() == root_) {
        lv_obj_t *target = v == View::Player ? player_view_ : v == View::Extension ? ext_view_ :
                           v == View::HandwritingSearch ? hw_view_ : v == View::SearchResult ? res_view_ : kb_view_;
        const bool returning = v == View::Player || (v == View::Extension && previous != View::Player);
        watch_ui::slide_in_x(target, returning ? -16 : 16, 130);
    }

    if (v != View::Player) {
        eq_.stop();
    }
    if (v == View::HandwritingSearch) {
        ensure_hw_canvas();
        if (previous != v && !hw_strokes_.empty() && !hw_auto_commit_pending_) schedule_hw_recognize();
        update_search_ui();
    } else if (v == View::SearchResult) {
        update_result_ui();
    } else if (v == View::KeyboardFallback) {
        clear_pinyin_buffer();
        kb_widget_.restyle();
        kb_widget_.set_mode(watch_ui::RoundKeyboard::Mode::Lower, true);
        update_kb_display();
    } else if (v == View::Extension) {
        set_ext_tab(ext_tab_);
    } else if (v == View::Player) {
        update_ui();
    }
}

void ScreenMusic::scan_tracks()
{
    tracks_sd_generation_ = storage::sd_generation();
    const auto generation = track_scan_request_;
    const uint32_t request = ++*generation;
    Display::get_instance().send_storage_task([this, generation, request]() {
        if (generation->load() != request) return;
        const auto scanned = media::MusicSession::get_instance().scan_local_tracks(48);
        if (generation->load() != request) return;
        std::vector<Track> tracks;
        tracks.reserve(scanned.size());
        for (const auto &item : scanned) {
            tracks.push_back({item.track_id, item.title, item.artist, item.url, item.source_label});
        }

        Display::get_instance().send_display_task([this, generation, request, tracks = std::move(tracks)]() mutable {
            if (generation->load() != request) return;
            std::string selected;
            const auto snap = media::MusicSession::get_instance().snapshot(false);
            if (snap.source == media::MusicSource::Local && !snap.url.empty()) {
                selected = snap.url;
            } else if (current_idx_ >= 0 && current_idx_ < static_cast<int>(tracks_.size())) {
                selected = tracks_[current_idx_].url;
            } else {
                selected = watch_config::get().last_music_url;
            }
            const bool list_changed = (tracks_.size() != tracks.size()) ||
                !std::equal(tracks_.begin(), tracks_.end(), tracks.begin(),
                            [](const Track &a, const Track &b) { return a.url == b.url && a.title == b.title; });
            tracks_ = std::move(tracks);
            tracks_scanned_ = true;
            const auto match = std::find_if(tracks_.begin(), tracks_.end(), [&](const Track &track) {
                return !selected.empty() && track.url == selected;
            });
            current_idx_ = match == tracks_.end() ? 0 : static_cast<int>(match - tracks_.begin());
            if (list_changed || tracks_.empty()) {
                playlist_dirty_ = true;
            }
            if (view_ == View::Extension && ext_tab_ == ExtTab::Playlist) {
                if (playlist_dirty_) rebuild_local_list();
                else update_playlist_active_rows();
            }
            update_ui();
        });
    });
}

void ScreenMusic::update_playlist_active_rows()
{
    if (!local_list_) return;
    const int new_idx = (play_state_ != 0 && !playing_is_online_) ? current_idx_ : -1;
    if (new_idx == playlist_active_idx_ && play_state_ == playlist_active_state_) return;

    const auto &th = watch_ui::theme();
    auto style_row = [&](int idx, bool active) {
        if (idx < 0 || idx >= static_cast<int>(lv_obj_get_child_count(local_list_)) ||
            idx >= static_cast<int>(tracks_.size())) return;
        lv_obj_t *row = lv_obj_get_child(local_list_, idx);
        if (!row) return;
        if (active) {
            watch_ui::apply_solid_accent_card(row, false, 16);
        } else {
            watch_ui::apply_theme_card(row, false, 16);
            watch_ui::apply_theme_press(row);
        }
        const uint32_t fg_main = active ? th.accent_fg : th.text;
        const uint32_t fg_sub  = active ? th.accent_fg : th.text_sub;
        if (lv_obj_t *ttl = lv_obj_get_child(row, 0)) lv_obj_set_style_text_color(ttl, col(fg_main), 0);
        if (lv_obj_t *src = lv_obj_get_child(row, 1)) {
            lv_obj_set_style_text_color(src, col(fg_sub), 0);
            lv_obj_set_style_text_opa(src, active ? LV_OPA_80 : LV_OPA_COVER, 0);
            const char *idle_sub = !tracks_[idx].artist.empty() ? tracks_[idx].artist.c_str() : "SD卡音乐";
            lv_label_set_text(src, active ? (play_state_ == 1 ? "正在播放" : "已暂停") : idle_sub);
        }
        if (lv_obj_t *ico = lv_obj_get_child(row, 2)) {
            lv_obj_set_style_text_color(ico, col(fg_main), 0);
            lv_label_set_text(ico, active ? WI_SOUND : WI_PLAY);
        }
    };
    if (playlist_active_idx_ >= 0 && playlist_active_idx_ != new_idx) {
        style_row(playlist_active_idx_, false);
    }
    if (new_idx >= 0) {
        style_row(new_idx, true);
    }
    playlist_active_idx_ = new_idx;
    playlist_active_state_ = play_state_;
}

void ScreenMusic::rebuild_local_list()
{
    if (!local_list_) return;
    playlist_dirty_ = false;
    playlist_active_idx_ = (play_state_ != 0 && !playing_is_online_) ? current_idx_ : -1;
    playlist_active_state_ = play_state_;
    lv_obj_clean(local_list_);
    const auto &th = watch_ui::theme();
    if (local_count_label_) {
        char cbuf[32];
        snprintf(cbuf, sizeof(cbuf), "%d 首曲目", static_cast<int>(tracks_.size()));
        lv_label_set_text(local_count_label_, storage::sd_ready() ? cbuf : storage::sd_unavailable_message());
        lv_obj_set_style_text_color(local_count_label_, col(th.text_sub), 0);
    }
    if (!storage::sd_ready()) return;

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
        const char *idle_sub = !t.artist.empty() ? t.artist.c_str() : "SD卡音乐";
        lv_label_set_text(src, is_cur ? (play_state_ == 1 ? "正在播放" : "已暂停") : idle_sub);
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
                playing = connected && st.is_music_active;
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
            const bool track_changed = !title.empty() && !bt_title_.empty() && (title != bt_title_);
            const bool was_playing = bt_playing_;
            if (mode_ == Mode::Bluetooth && playing != bt_playing_) toggle_guard_until_us_ = 0;
            bt_connected_ = connected;
            bt_playing_ = playing;
            if (playing != was_playing) bt_elapsed_tick_us_ = esp_timer_get_time();
            bt_peer_ = peer;
            if (!title.empty() || !connected) bt_title_ = title;
            if (!artist.empty() || track_changed || !connected) bt_artist_ = artist;
            if (!album.empty() || track_changed || !connected) bt_album_ = album;
            if (duration_ms > 0 || track_changed || !connected) bt_duration_ms_ = duration_ms;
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
    if (!watch_audio::can_start_music()) return;
    if (tracks_.empty() || !AudioPlaybackHelper::is_running()) return;
    if (!storage::sd_ready()) {
        update_ui();
        return;
    }
    media::MusicSession::get_instance().note_user_action();
    media::MusicSession::get_instance().clear_proxy_fallback();
    if (bt_connected_ && bt_playing_ && BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
    }
    media::MusicDownloader::get_instance().set_stream_boost(false);
    const auto &t = tracks_[current_idx_];
    media::TrackItem item{};
    item.track_id = t.track_id;
    item.title = t.title;
    item.artist = t.artist;
    item.source_label = "SD卡音乐";
    item.source = media::MusicSource::Local;
    item.url = t.url;
    item.local_url = t.url;
    item.downloaded = true;
    media::MusicSession::get_instance().note_watch_track_selected(item, t.url);

    AudioHelper::PlayUrlConfig cfg{};
    cfg.interrupt = true;
    AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::Play, t.url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
    // Let the status for the requested file trigger its own duration lookup.
    playback_url_.clear();
    local_duration_ms_ = 0;
    local_elapsed_ms_ = 0;
    progress_dragging_ = false;
    seek_guard_until_us_ = 0;
    requested_online_url_.clear();
    mode_ = Mode::Watch;
    playing_is_online_ = false;
    playback_uses_network_ = false;
    buffering_ = false;
    buffer_percent_ = 0;
    update_ui();
}

void ScreenMusic::play_online_result(bool skip_bind_prompt)
{
    if (!watch_audio::can_start_music()) return;
    if (!search_result_.valid || search_result_.url.empty() || !AudioPlaybackHelper::is_running()) {
        return;
    }

    /* Downloaded SD songs play locally without network or cloud binding prompts. */
    std::string local_url = media::MusicDownloader::get_instance().find_downloaded_url(
                                search_result_.name, search_result_.url, search_result_.artist);
    const bool needs_network = local_url.empty();
    if (needs_network && search_result_.fetched_us > 0 &&
        (esp_timer_get_time() - search_result_.fetched_us) >= kOnlineUrlFreshUs) {
        const std::string kw = !search_query_.empty() ? search_query_ : search_result_.name;
        if (!kw.empty()) {
            start_online_search(kw);
            return;
        }
    }
    if (needs_network && !skip_bind_prompt && !watch_cloud::CloudClient::get_instance().snapshot().bound) {
        show_bind_prompt_overlay();
        return;
    }

    media::MusicSession::get_instance().note_user_action();
    media::MusicSession::get_instance().clear_proxy_fallback();
    if (bt_connected_ && bt_playing_ && BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
    }
    online_playing_ = search_result_;
    mode_ = Mode::Watch;
    playing_is_online_ = true;

    std::string play_url = std::move(local_url);
    bool proxied = false;
    playback_uses_network_ = needs_network;
    if (playback_uses_network_) {
        play_url = media::MusicSession::get_instance().resolve_online_stream_url(online_playing_.url, &proxied);
        if (proxied) {
            media::MusicSession::get_instance().arm_proxy_fallback(play_url, online_playing_.url);
        }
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
    if (proxied) {
        const bool submitted = AudioPlaybackHelper::call_function_async(
            AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object(),
            [proxy_u = play_url](service::FunctionResult &&result) {
                if (!result.success) {
                    media::MusicSession::get_instance().note_watch_playback(proxy_u, "Idle", 0, 0);
                }
            });
        if (!submitted) {
            media::MusicSession::get_instance().clear_proxy_fallback();
            play_url = online_playing_.url;
            requested_online_url_ = play_url;
            media::MusicSession::get_instance().note_watch_track_selected(item, play_url);
            AudioPlaybackHelper::call_function_async(
                AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
        }
    } else {
        AudioPlaybackHelper::call_function_async(
            AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());
    }
    set_view(View::Player);
}

void ScreenMusic::start_online_search(const std::string &keyword)
{
    if (keyword.empty()) {
        return;
    }
    search_query_ = keyword;
    last_search_keyword_ = keyword;
    search_result_ = OnlineResult{};
    if (!media::MusicSession::get_instance().has_online_api_key()) {
        ++search_request_id_;
        searching_.store(false, std::memory_order_release);
        search_status_ = "未配置在线音乐";
        set_view(View::SearchResult);
        return;
    }
    if (active_search_tasks_.load(std::memory_order_acquire) >= 2) {
        ++search_request_id_;
        searching_.store(false, std::memory_order_release);
        search_status_ = "搜索繁忙，请稍候";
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
        if (search_request_id_.load(std::memory_order_acquire) == request_id) {
            searching_.store(false, std::memory_order_release);
            search_status_ = "搜索失败";
            update_result_ui();
        }
        return;
    }
    active_search_tasks_.fetch_add(1, std::memory_order_acq_rel);
    static const auto search = [](void *param) {
        std::unique_ptr<SearchArgs> a(static_cast<SearchArgs *>(param));
        ScreenMusic *self = a->self;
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
            res.fetched_us = esp_timer_get_time();
            msg.clear();
        } else if (msg.empty()) {
            msg = "未找到歌曲";
        }

        self->active_search_tasks_.fetch_sub(1, std::memory_order_acq_rel);
        const bool queued = Display::get_instance().send_display_task([self, id = a->request_id, res = std::move(res), msg = std::move(msg)]() mutable {
            if (self->search_request_id_.load(std::memory_order_acquire) != id) {
                return;
            }
            self->searching_.store(false, std::memory_order_release);
            self->search_result_ = std::move(res);
            if (self->search_result_.valid && !self->search_result_.name.empty()) {
                self->last_search_keyword_ = self->search_result_.name;
            }
            self->search_status_ = std::move(msg);
            if (self->is_active_.load(std::memory_order_acquire) && self->view_ == View::SearchResult) {
                self->update_result_ui();
                self->update_ui();
            }
        });
        if (!queued && self->search_request_id_.load() == a->request_id) {
            self->search_post_failed_.store(a->request_id);
        }
    };
    BaseType_t ok = watch_tasks::start_detached(search, "online_search", 6144, args, 4, 0);
    if (ok != pdPASS) {
        active_search_tasks_.fetch_sub(1, std::memory_order_acq_rel);
        delete args;
        if (search_request_id_.load(std::memory_order_acquire) == request_id) {
            searching_.store(false, std::memory_order_release);
            search_status_ = "搜索失败";
            update_result_ui();
        }
    }
}

void ScreenMusic::toggle_online_download(bool skip_bind_prompt)
{
    const OnlineResult &target = (view_ == View::SearchResult || !online_playing_.valid)
                                 ? search_result_
                                 : online_playing_;
    if (!target.valid || target.url.empty()) {
        set_view(View::HandwritingSearch);
        return;
    }
    if (!storage::sd_ready()) {
        update_result_ui();
        return;
    }
    const auto dl = media::MusicDownloader::get_instance().status();
    const bool same_active = (!dl.url.empty() && dl.url == target.url &&
                              (dl.state == media::DownloadState::Downloading || dl.state == media::DownloadState::Paused));
    const bool link_expired_err = (!dl.url.empty() && dl.url == target.url &&
                                   dl.state == media::DownloadState::Error && dl.message == "链接失效");
    const bool already_on_sd = !media::MusicDownloader::get_instance().find_downloaded_url(
                                   target.name, target.url, target.artist).empty();
    const bool url_stale = !already_on_sd && !same_active &&
                           (link_expired_err ||
                            (target.fetched_us > 0 && (esp_timer_get_time() - target.fetched_us) >= kOnlineUrlFreshUs));
    if (url_stale) {
        const std::string kw = !search_query_.empty() ? search_query_ : target.name;
        if (!kw.empty()) {
            if (view_ != View::SearchResult) {
                search_return_view_ = view_;
            }
            start_online_search(kw);
            return;
        }
    }
    if (!skip_bind_prompt && !same_active && !already_on_sd &&
        !watch_cloud::CloudClient::get_instance().snapshot().bound) {
        show_bind_prompt_overlay(BindPromptAction::Download);
        return;
    }
    last_dl_done_seen_ = false;
    media::MusicDownloader::get_instance().toggle_or_start(target.name, target.url, target.artist);
    update_result_ui();
    update_ui();
}

void ScreenMusic::toggle_play_pause()
{
    if (!watch_audio::can_start_music()) return;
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

    if (media::MusicSession::get_instance().snapshot(false).source == media::MusicSource::Netease) {
        if (!tracks_.empty()) play_current_local();
        else set_view(View::HandwritingSearch);
        return;
    }

    if (play_state_ == 1 || play_state_ == 2) {
        if (play_state_ == 2 && playback_url_.starts_with("file://sdcard/") && !storage::sd_ready()) {
            update_ui();
            return;
        }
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
    if (media::MusicSession::get_instance().snapshot(false).source == media::MusicSource::Netease) return;
    media::MusicDownloader::get_instance().set_stream_boost(false);
    media::MusicSession::get_instance().clear_proxy_fallback();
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
    if (!watch_audio::can_start_music()) return;
    if (mode_ == Mode::Bluetooth) {
        if (bt_connected_ && BtSpeakerHelper::is_available()) {
            BtSpeakerHelper::call_function_async(
                (delta > 0) ? BtSpeakerHelper::FunctionId::Next : BtSpeakerHelper::FunctionId::Previous);
            refresh_bt_state();
        }
        return;
    }
    if (media::MusicSession::get_instance().has_local_queue()) {
        Display::get_instance().post_backend_task([delta]() {
            media::MusicSession::get_instance().control(delta > 0 ? "next" : "previous");
        });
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
    if (play_state_ != 0 &&
            media::MusicSession::get_instance().snapshot(false).source != media::MusicSource::Netease) {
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

        if (snap.source == media::MusicSource::Netease) {
            const bool changed = play_state_ != 0 || buffering_ || !playback_url_.empty();
            play_state_ = 0;
            buffering_ = false;
            playing_is_online_ = false;
            playback_uses_network_ = false;
            playback_url_.clear();
            local_elapsed_ms_ = 0;
            local_duration_ms_ = 0;
            if (changed && is_active_.load(std::memory_order_acquire)) update_ui();
            return;
        }
        if (snap.state == media::PlayStatus::Buffering && status.state != "Idle" &&
                !snap.play_url.empty() && status.url != snap.play_url) return;

        const bool track_changed = status.url != playback_url_;
        const int state = status.state == "Playing" ? 1 : status.state == "Paused" ? 2 : 0;
        const bool starting = status.state == "Starting";
        const bool buf_changed = (buffering_ != snap.buffering) || (snap.buffering && buffer_percent_ != snap.buffer_percent);
        buffering_ = snap.buffering;
        buffer_percent_ = snap.buffer_percent;
        const bool is_local_file = status.url.starts_with("file://");
        const bool controls_changed = track_changed || play_state_ != state || state_changed || buf_changed;
        if (controls_changed) {
            if (!is_local_file && !status.url.empty() && snap.source == media::MusicSource::Online && !snap.title.empty() &&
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
                playing_is_online_ = !is_local_file && !status.url.empty() && status.url == requested_online_url_;
            }
            if (!playing_is_online_) {
                const auto it = std::find_if(tracks_.begin(), tracks_.end(), [&](const auto &track) {
                    return track.url == status.url;
                });
                if (it != tracks_.end()) {
                    current_idx_ = static_cast<int>(it - tracks_.begin());
                } else if (is_local_file && !tracks_scanned_) {
                    scan_tracks();
                }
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
        if (local_duration_ms_ == 0 && !is_local_file && status.stream_bytes > 0 && state != 0) {
            // SD tracks use the file extractor's duration for display and seeking.
            const uint64_t est_kbps =
                (status.url.find("/api/device/music/stream.mp3") != std::string::npos) ? 96ULL : 128ULL;
            local_duration_ms_ = static_cast<uint32_t>(
                std::min<uint64_t>(3600000ULL, (status.stream_bytes * 8ULL) / est_kbps));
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
    const auto session = media::MusicSession::get_instance().snapshot(false);
    if (session.source == media::MusicSource::Netease) return;
    const bool playing = play_state_ == 1 || (play_state_ != 2 && !session.explicitly_stopped &&
        session.state == media::PlayStatus::Buffering && !session.play_url.empty() && session.play_url == playback_url_);
    if (playing || play_state_ == 2) {
        if (playing_is_online_ && online_playing_.valid && !online_playing_.name.empty()) {
            title = online_playing_.name;
        } else if (!playback_url_.empty() && playback_url_.starts_with("file://")) {
            for (const auto &tr : tracks_) {
                if (tr.url == playback_url_) {
                    title = tr.title;
                    break;
                }
            }
            if (title.empty()) {
                std::string dummy_artist;
                split_local_filename_meta(playback_url_, title, dummy_artist);
            }
        } else if (!session.title.empty()) {
            title = session.title;
        } else if (!tracks_.empty() && current_idx_ < static_cast<int>(tracks_.size())) {
            title = tracks_[current_idx_].title;
        }
    }
    ai_agents_set_local_music_status(playing, play_state_ == 2, title, playback_url_);
}

void ScreenMusic::update_result_ui()
{
    if (const auto failed = search_post_failed_.exchange(0); failed && failed == search_request_id_.load()) {
        searching_.store(false);
        search_status_ = "搜索失败，请重试";
    }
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
        const std::string raw_err = search_status_.empty() ? "未找到歌曲" : search_status_;
        const std::string clean_err = watch_ui::sanitize_text(raw_err, &font_ui_20);
        lv_label_set_text(res_title_label_, clean_err.empty() ? raw_err.c_str() : clean_err.c_str());
        const bool service_err = (raw_err.find("曲库") != std::string::npos ||
                                  raw_err.find("网络") != std::string::npos ||
                                  raw_err.find("频繁") != std::string::npos);
        const char *sub_hint = "";
        if (service_err) {
            sub_hint = "在线曲库暂不可用，请稍后重试";
        } else if (media::MusicSession::get_instance().has_online_api_key()) {
            sub_hint = "请重写或更换关键词";
        }
        lv_label_set_text(res_artist_label_, sub_hint);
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
                                   search_result_.name, search_result_.url, search_result_.artist).empty();

    if (!storage::sd_ready()) {
        lv_label_set_text(res_status_label_, storage::sd_unavailable_message());
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "下载");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kSurface), 0);
    } else if (match_dl && dl.state == media::DownloadState::Downloading) {
        char sbuf[56];
        if (dl.percent >= 0) {
            snprintf(sbuf, sizeof(sbuf), "下载中 %d%% (%dKB/s)", dl.percent, dl.speed_kbps);
        } else if (dl.downloaded_bytes >= 1024 * 1024) {
            snprintf(sbuf, sizeof(sbuf), "下载中 %.1fMB (%dKB/s)",
                     static_cast<double>(dl.downloaded_bytes) / (1024.0 * 1024.0), dl.speed_kbps);
        } else {
            snprintf(sbuf, sizeof(sbuf), "下载中 %lldKB (%dKB/s)",
                     static_cast<long long>(dl.downloaded_bytes / 1024), dl.speed_kbps);
        }
        lv_label_set_text(res_status_label_, sbuf);
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "暂停");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kBlue), 0);
    } else if (match_dl && dl.state == media::DownloadState::Paused) {
        char sbuf[48];
        if (dl.percent >= 0) {
            snprintf(sbuf, sizeof(sbuf), "已暂停 (%d%%)", dl.percent);
        } else {
            snprintf(sbuf, sizeof(sbuf), "已暂停 (%lldKB)", static_cast<long long>(dl.downloaded_bytes / 1024));
        }
        lv_label_set_text(res_status_label_, sbuf);
        if (res_dl_label_) lv_label_set_text(res_dl_label_, "继续下载");
        if (res_dl_btn_) lv_obj_set_style_bg_color(res_dl_btn_, col(kSurfHi), 0);
    } else if (already_on_sd) {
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

    if (hdr_title_) {
        const char *hdr_txt = (playing_is_online_ && online_playing_.valid && playback_uses_network_)
                                  ? "在线音乐"
                                  : "SD卡音乐";
        if (std::strcmp(lv_label_get_text(hdr_title_), hdr_txt) != 0) {
            lv_label_set_text(hdr_title_, hdr_txt);
        }
    }

    const Track *active_local = nullptr;
    std::string fb_title, fb_artist;
    if (mode_ == Mode::Watch && !playing_is_online_) {
        if (play_state_ != 0 && !playback_url_.empty()) {
            for (const auto &tr : tracks_) {
                if (tr.url == playback_url_) {
                    active_local = &tr;
                    break;
                }
            }
        }
        if (!active_local && !tracks_.empty() &&
            current_idx_ >= 0 && current_idx_ < static_cast<int>(tracks_.size())) {
            active_local = &tracks_[current_idx_];
        }
        if (!active_local && play_state_ != 0 && playback_url_.starts_with("file://")) {
            split_local_filename_meta(playback_url_, fb_title, fb_artist);
        }
    }

    if (title_label_) {
        std::string raw_title;
        if (mode_ == Mode::Bluetooth) {
            raw_title = !bt_title_.empty() ? bt_title_ : "蓝牙音乐";
        } else if (playing_is_online_ && online_playing_.valid) {
            raw_title = online_playing_.name;
        } else if (active_local) {
            raw_title = active_local->title;
        } else if (!fb_title.empty()) {
            raw_title = fb_title;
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
            raw_artist = !online_playing_.artist.empty() ? online_playing_.artist : "在线音乐";
        } else if (!storage::sd_ready() && (active_local || !fb_title.empty() || !search_result_.valid)) {
            raw_artist = storage::sd_unavailable_message();
        } else if (active_local) {
            raw_artist = !active_local->artist.empty() ? active_local->artist : "SD卡音乐";
        } else if (!fb_title.empty()) {
            raw_artist = !fb_artist.empty() ? fb_artist : "SD卡音乐";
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
}

void ScreenMusic::update_playback_progress()
{
    const bool bluetooth = mode_ == Mode::Bluetooth;
    const uint32_t elapsed = bluetooth ? elapsed_ms_ : local_elapsed_ms_;
    const uint32_t duration = bluetooth ? bt_duration_ms_ : local_duration_ms_;
    const bool seekable = !bluetooth && playback_url_.starts_with("file://") && duration > 0 && play_state_ != 0;
    if (!seekable) progress_dragging_ = false;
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
    if (progress_dragging_ || voice_holding_ ||
        view_ == View::HandwritingSearch || view_ == View::KeyboardFallback) {
        return true;
    }
    if (view_ == View::Extension && ext_tab_ == ExtTab::Search && ext_voice_btn_) {
        lv_area_t area{};
        lv_obj_get_coords(ext_voice_btn_, &area);
        if (point.x >= area.x1 - 14 && point.x <= area.x2 + 14 &&
            point.y >= area.y1 - 14 && point.y <= area.y2 + 14) {
            return true;
        }
    }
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
    return (vol_popup_open_ && vol_slider_ && lv_obj_hit_test(vol_slider_, &point));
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
    close_bind_prompt_overlay();
    reset_voice_ui(false);
    const bool from_settings = (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Settings));
    const View target_view = from_settings ? resume_view_after_bind_ : View::Player;
    resume_view_after_bind_ = View::Player;
    set_view(target_view);
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }
    if (target_view == View::SearchResult) {
        update_result_ui();
    }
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
            if (self->view_ == View::LocalList && Display::get_instance().is_scroll_or_drag_active()) return;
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
            if (self->tracks_sd_generation_ != storage::sd_generation()) self->scan_tracks();
            if (self->view_ == View::Player) {
                if (self->mode_ == Mode::Watch) self->refresh_playback_status(
                    self->playback_refresh_requested_.exchange(false, std::memory_order_acq_rel));
                else self->update_playback_progress();
            } else if (self->view_ == View::SearchResult) {
                self->update_result_ui();
            }
            const auto dl = media::MusicDownloader::get_instance().status();
            if (dl.state == media::DownloadState::Downloading) {
                self->last_dl_done_seen_ = false;
            } else if (dl.state == media::DownloadState::Done && !self->last_dl_done_seen_) {
                self->last_dl_done_seen_ = true;
                self->scan_tracks();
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
    ++hw_revision_;
    reset_voice_ui(true);
    clear_pinyin_buffer();
    tracks_scanned_ = false;
    eq_.stop();
    progress_dragging_ = false;
    ++*track_scan_request_;
    set_vol_popup(false);
    close_bind_prompt_overlay();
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
        lv_image_cache_drop(&hw_dsc_);
        heap_caps_free(hw_buf_);
        hw_buf_ = nullptr;
        hw_dsc_ = {};
    }
    /* Music keeps playing in the background when leaving this page (local, online and
       Bluetooth). Background downloads also continue. The Emote banner tracks the state. */
    sync_emote_music_banner();
    if (init_screen_ != nullptr) {
        lv_screen_load(init_screen_);
    }
    return true;
}
